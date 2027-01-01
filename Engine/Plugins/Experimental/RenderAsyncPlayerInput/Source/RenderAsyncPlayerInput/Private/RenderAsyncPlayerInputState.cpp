// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderAsyncPlayerInputState.h"

#include "HAL/UnrealMemory.h"
#include "Templates/AlignmentTemplates.h"

namespace UE::RenderAsyncPlayerInput::Private
{
	static constexpr uint8 TripleBufferIndexMask = 0x3u;
	static constexpr uint8 TripleBufferNewFlag = 0x4u;

	FPredictedStateStorage::FPredictedStateStorage(const int32 InNumBytes, const int32 InAlignment)
		: NumBytes(InNumBytes)
		, Alignment(InAlignment)
		, Stride(Align(InNumBytes, 16))
	{
		// 1 contiguous allocation for Game (1) + Published (3) + Presented (3).
		Backing.SetNumZeroed(Stride * 7);
	}

	void FPredictedStateStorage::Release()
	{
		bReleased.store(true, std::memory_order_release);
		InvalidatePresented();
	}

	void FPredictedStateStorage::Publish(const uint64 CutCycles, const uint64 Generation)
	{
		if (bReleased.load(std::memory_order_acquire))
		{
			return;
		}

		const uint8 WriteIdx = PublishedWriteIdx;
		if (WriteIdx >= UE_ARRAY_COUNT(PublishedCutCycles))
		{
			return;
		}

		FMemory::Memcpy(PublishedSlotData(WriteIdx), GetGameStateBytes(), NumBytes);
		PublishedCutCycles[WriteIdx] = CutCycles;
		PublishedGenerations[WriteIdx] = Generation;

		const uint8 PreviousShared = PublishedSharedState.exchange(
			static_cast<uint8>(WriteIdx | TripleBufferNewFlag),
			std::memory_order_acq_rel);
		PublishedWriteIdx = PreviousShared & TripleBufferIndexMask;
	}

	bool FPredictedStateStorage::ReadPublished(void* OutBytes, const int32 InNumBytes, uint64& OutCutCycles, uint64& OutGeneration)
	{
		if (InNumBytes != NumBytes || bReleased.load(std::memory_order_acquire))
		{
			return false;
		}

		const uint8 Shared = PublishedSharedState.load(std::memory_order_acquire);
		if ((Shared & TripleBufferNewFlag) != 0)
		{
			const uint8 PreviousShared = PublishedSharedState.exchange(PublishedReadIdx, std::memory_order_acq_rel);
			PublishedReadIdx = PreviousShared & TripleBufferIndexMask;
			bHasPublishedRead = true;
		}

		// The two index bits also encode 3, which is outside the three published slots.
		const uint8 ReadIdx = PublishedReadIdx;
		if (!bHasPublishedRead || ReadIdx >= UE_ARRAY_COUNT(PublishedCutCycles) || PublishedCutCycles[ReadIdx] == 0)
		{
			return false;
		}

		FMemory::Memcpy(OutBytes, PublishedSlotData(ReadIdx), InNumBytes);
		OutCutCycles = PublishedCutCycles[ReadIdx];
		OutGeneration = PublishedGenerations[ReadIdx];
		return true;
	}

	bool FPredictedStateStorage::WritePresented(const void* State, const uint64 InInputCycles)
	{
		if (bReleased.load(std::memory_order_acquire))
		{
			return false;
		}

		// Single writer (render lane thread): reserve an inactive slot with zero active readers via CAS(0 -> WriterBit).
		// Never spins and never overwrites a pinned slot: if both inactive slots are held by readers, skip this write
		// immediately and leave the previous complete presentation intact.
		const uint32 CurrentActive = PresentedActiveIdx.load(std::memory_order_seq_cst);
		uint32 TargetIdx = 3u;
		for (uint32 Offset = 1u; Offset <= 2u; ++Offset)
		{
			const uint32 Candidate = (CurrentActive + Offset) % 3u;
			uint32 Expected = 0u;
			if (PresentedSlotState[Candidate].compare_exchange_strong(Expected, PresentedWriterBit, std::memory_order_seq_cst, std::memory_order_relaxed))
			{
				TargetIdx = Candidate;
				break;
			}
		}
		if (TargetIdx >= 3u)
		{
			return false;
		}

		// Exclusive writer ownership of PresentedSlotData(TargetIdx): readers cannot acquire while WriterBit is set.
		FMemory::Memcpy(PresentedSlotData(TargetIdx), State, NumBytes);
		PresentedInputCycles[TargetIdx] = InInputCycles;

		// Release writer ownership before publishing TargetIdx as active.
		PresentedSlotState[TargetIdx].store(0u, std::memory_order_release);
		PresentedActiveIdx.store(TargetIdx, std::memory_order_seq_cst);
		bPresentedValid.store(true, std::memory_order_release);
		return true;
	}

	void FPredictedStateStorage::InvalidatePresented()
	{
		bPresentedValid.store(false, std::memory_order_release);
	}

	bool FPredictedStateStorage::ReadPresented(void* Out, const int32 InNumBytes, uint64* OutInputCycles) const
	{
		if (InNumBytes != NumBytes || bReleased.load(std::memory_order_acquire) || !bPresentedValid.load(std::memory_order_acquire))
		{
			return false;
		}

		// One attempt only: a consumer can keep its previous copy on contention.
		const uint32 Idx = PresentedActiveIdx.load(std::memory_order_seq_cst);
		uint32 State = PresentedSlotState[Idx].load(std::memory_order_acquire);
		if (State >= PresentedMaxReaders ||
			!PresentedSlotState[Idx].compare_exchange_strong(State, State + 1u, std::memory_order_seq_cst, std::memory_order_relaxed))
		{
			return false;
		}

		const bool bRead = PresentedActiveIdx.load(std::memory_order_seq_cst) == Idx
			&& !bReleased.load(std::memory_order_acquire) && bPresentedValid.load(std::memory_order_acquire);
		if (bRead)
		{
			FMemory::Memcpy(Out, PresentedSlotData(Idx), InNumBytes);
			if (OutInputCycles)
			{
				*OutInputCycles = PresentedInputCycles[Idx];
			}
		}
		PresentedSlotState[Idx].fetch_sub(1u, std::memory_order_release);
		return bRead;
	}
}
