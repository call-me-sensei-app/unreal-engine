// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "CoreGlobals.h"
#include "HAL/UnrealMemory.h"
#include "InputActionValue.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "InputTriggers.h"
#include "Misc/AssertionMacros.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/UnrealTemplate.h"

#include <atomic>
#include <type_traits>

#define UE_API RENDERASYNCPLAYERINPUT_API

class UEnhancedInputComponent;
class URenderAsyncEnhancedInputComponent;
class URenderAsyncPlayerInputLane;

namespace UE::RenderAsyncPlayerInput
{
	/**
	 * Plain-data state that a predicted input handler can read or change.
	 * Copied byte-for-byte across threads: by convention, must not hold pointers or UObject handles.
	 */
	template<typename TState>
	concept CRenderInputState = std::is_trivially_copyable_v<TState>
		&& std::is_standard_layout_v<TState>
		&& !std::is_polymorphic_v<TState>
		&& !std::is_pointer_v<TState>;

	/**
	 * Explicit input semantics for a predicted state binding, avoiding runtime key-sniffing ambiguity between GT and RT.
	 *
	 * @todo Consider moving prediction opt-in and Delta/Rate semantics onto UInputAction asset configuration so
	 *       actions can be authored for prediction in data rather than specified at every BindPredictedAction call site.
	 */
	enum class EPredictedInputKind : uint8
	{
		/** One-shot / discrete delta (mouse counts, button edges): Value applies once; DeltaTime is 0, bIsDelta is true. */
		Delta,

		/** Held continuous rate (gamepad stick): Value integrates over DeltaTime; bIsDelta is false. */
		Rate,
	};

	/**
	 * UObject-free input passed to a stateless predicted handler on both GT and RT.
	 *
	 * @todo Consider extracting a UObject-free POD evaluation struct inside EnhancedInput (embedded by
	 *       FInputActionInstance) so predicted handlers can use a standard Enhanced Input type instead of
	 *       this plugin-specific struct, and/or offering a lightweight FInputActionValue overload for simple delta handlers.
	 */
	struct FPredictedInputParams
	{
		FInputActionValue Value;
		ETriggerEvent TriggerEvent = ETriggerEvent::None;

		/** Real-time delta seconds covered by this call (nonzero for Rate bindings; 0 for Delta / Event bindings). */
		float DeltaTime = 0.0f;

		/** Capture timestamp (FPlatformTime::Cycles64) of the input event on RT, or 0 on GT. */
		uint64 EventCycles = 0;

		/** Monotonic presentation evaluation batch sequence on RT (for presentation-local reconciliation), or 0 on GT. */
		uint64 EventSequence = 0;

		/** True for Delta / Event bindings; false for Rate bindings. */
		bool bIsDelta = false;

		/** True on the render lane; false on the authoritative game thread. */
		bool bIsPredicted = false;
	};

	/** Stateless handler for continuous predicted state (e.g. camera look). Runs on GT and re-folds on RT. */
	template<CRenderInputState TState>
	using TPredictedStateHandler = void (*)(const FPredictedInputParams& Input, TState& State);

	/** Stateless handler for discrete one-shot presentation events (e.g. muzzle flash). Fires once per edge on RT. */
	template<CRenderInputState TState>
	using TPredictedEventHandler = void (*)(const FPredictedInputParams& Input, const TState& EligibilityState);

	namespace Private
	{
		class FRenderAsyncLocalPlayerInput;

		// Bindings share one array across state types. Only the typed function pointer is captured.
		using FPredictedStateHandlerErased = TFunction<void(const FPredictedInputParams&, void*)>;
		using FPredictedEventHandlerErased = TFunction<void(const FPredictedInputParams&, const void*)>;

		/**
		 * Single-allocation, lock-free storage for one TPredictedInputStateHandle<TState>.
		 *
		 * Strictly one-directional (GT -> RT):
		 * - Slot 0 (Game):           GT-only authoritative state.
		 * - Slots 1..3 (Published):  Single-writer GT -> single-reader RT lock-free triple buffer (with CutCycles + Generation).
		 * - Slots 4..6 (Presented):  Single-writer RT -> multi-reader any-thread lock-free 3-slot buffer using per-slot
		 *                            atomic writer-bit + reader-count ownership (writer never spins or overwrites a pinned slot).
		 */
		class FPredictedStateStorage
		{
			TWeakObjectPtr<const UEnhancedInputComponent> FirstSource;

		public:
			UE_API FPredictedStateStorage(int32 InNumBytes, int32 InAlignment);

			/** GT only. The first binding establishes ownership even before LocalPlayer attachment. */
			UE_API bool AcceptsSource(const UEnhancedInputComponent& Source);

			/** Game thread only: direct pointer to the authoritative game state. */
			void* GetGameStateBytes()
			{
				return Backing.GetData();
			}

			const void* GetGameStateBytes() const
			{
				return Backing.GetData();
			}

			int32 GetNumBytes() const
			{
				return NumBytes;
			}

			int32 GetAlignment() const
			{
				return Alignment;
			}

			/** Marks the owning handle as released. The lane stops publishing/presenting and prunes bindings. */
			UE_API void Release();

			bool IsReleased() const
			{
				return bReleased.load(std::memory_order_acquire);
			}

			/** Lock-free read of the last presented state. Callable from any thread. */
			UE_API bool ReadPresented(void* Out, int32 InNumBytes, uint64* OutInputCycles) const;

		private:
			friend class FRenderAsyncLocalPlayerInput;
#if WITH_DEV_AUTOMATION_TESTS
			friend struct FPresentedStorageTestAccess;
#endif
			friend class ::URenderAsyncPlayerInputLane;

			uint8* PublishedSlotData(uint32 Index) { return Backing.GetData() + Stride * (1u + Index); }
			const uint8* PublishedSlotData(uint32 Index) const { return Backing.GetData() + Stride * (1u + Index); }
			uint8* PresentedSlotData(uint32 Index) { return Backing.GetData() + Stride * (4u + Index); }
			const uint8* PresentedSlotData(uint32 Index) const { return Backing.GetData() + Stride * (4u + Index); }

			/** Game thread: snapshots Game bytes + CutCycles + Generation into an uncontended triple-buffer slot. */
			UE_API void Publish(uint64 CutCycles, uint64 Generation);

			/** Render lane thread: acquires the latest published slot and copies it into OutBytes. */
			UE_API bool ReadPublished(void* OutBytes, int32 InNumBytes, uint64& OutCutCycles, uint64& OutGeneration);

			/**
			 * Render lane thread: reserves a free inactive slot via atomic CAS (no spinning; skips immediately if both
			 * inactive slots are pinned by readers, leaving the previous complete presentation intact).
			 */
			UE_API bool WritePresented(const void* State, uint64 InInputCycles);

			/** Marks the presented snapshot invalid until the next WritePresented. */
			UE_API void InvalidatePresented();

			static constexpr uint32 PresentedWriterBit = 0x80000000u;
			static constexpr uint32 PresentedMaxReaders = 0x40000000u;

			int32 NumBytes = 0;
			int32 Alignment = 1;
			int32 Stride = 0;

			/** Single contiguous 16-byte-aligned allocation holding Game (1) + Published (3) + Presented (3). */
			TArray<uint8, TAlignedHeapAllocator<16>> Backing;

			/** Single-writer GT -> single-reader RT lock-free triple buffer metadata. */
			uint64 PublishedCutCycles[3] = { 0, 0, 0 };
			uint64 PublishedGenerations[3] = { 0, 0, 0 };
			uint8 PublishedWriteIdx = 0;
			uint8 PublishedReadIdx = 2;
			bool bHasPublishedRead = false;
			/** Bits 0..1: shared slot index; bit 2: bHasNewPublished. */
			std::atomic<uint8> PublishedSharedState { 1 };

			/** Single-writer RT -> multi-reader any-thread lock-free 3-slot ownership metadata. */
			uint64 PresentedInputCycles[3] = { 0, 0, 0 };
			mutable std::atomic<uint32> PresentedSlotState[3] = { 0, 0, 0 };
			std::atomic<uint32> PresentedActiveIdx { 0 };
			std::atomic<bool> bPresentedValid { false };

			std::atomic<bool> bReleased { false };
		};
	}

	/**
	 * Copyable thread-safe reader for a predicted input state (holds its own stable reference to the storage so
	 * concurrent reads never race with owner Release() or move assignment).
	 */
	template<CRenderInputState TState>
	class TPredictedInputStateReader
	{
	public:
		TPredictedInputStateReader() = default;

		/** Lock-free copy of the last presented state into Out. Safe to call from any thread. */
		bool ReadPresented(TState& Out, uint64* OutInputCycles = nullptr) const
		{
			return Storage.IsValid() && Storage->ReadPresented(&Out, int32(sizeof(TState)), OutInputCycles);
		}

		bool IsValid() const
		{
			return Storage.IsValid() && !Storage->IsReleased();
		}

	private:
		template<CRenderInputState>
		friend class TPredictedInputStateHandle;

		explicit TPredictedInputStateReader(TSharedPtr<Private::FPredictedStateStorage> InStorage)
			: Storage(MoveTemp(InStorage))
		{
		}

		TSharedPtr<Private::FPredictedStateStorage> Storage;
	};

	/**
	 * Move-only owning handle to a predicted input state (following StateStream's handle idiom).
	 *
	 * Threading:
	 * - The handle itself is game-thread owned (Game(), Release(), move, destruction).
	 * - For concurrent off-game-thread reads (e.g. a render loop), call CreateReader() on the game thread and pass
	 *   the copyable TPredictedInputStateReader<TState> to the reader thread.
	 *
	 * @todo Once the engine's view state stream and render loop are available, replace this handle for
	 *       StateStream-backed features (such as camera look) with the view's StateStream entity handle carrying
	 *       the state + CutCycles as a component, folding directly from the render consumer. The stateless
	 *       handler signature (TPredictedStateHandler) stays unchanged.
	 */
	template<CRenderInputState TState>
	class TPredictedInputStateHandle
	{
		static_assert(alignof(TState) <= 16, "Predicted input state alignment must be 16 bytes or less");

	public:
		TPredictedInputStateHandle() = default;

		TPredictedInputStateHandle(const TPredictedInputStateHandle&) = delete;
		TPredictedInputStateHandle& operator=(const TPredictedInputStateHandle&) = delete;

		TPredictedInputStateHandle(TPredictedInputStateHandle&& Other) noexcept
			: Storage(MoveTemp(Other.Storage))
		{
		}

		TPredictedInputStateHandle& operator=(TPredictedInputStateHandle&& Other) noexcept
		{
			if (this != &Other)
			{
				Release();
				Storage = MoveTemp(Other.Storage);
			}
			return *this;
		}

		~TPredictedInputStateHandle()
		{
			Release();
		}

		static TPredictedInputStateHandle<TState> Create(const TState& InitialValue = TState())
		{
			TSharedRef<Private::FPredictedStateStorage> NewStorage = MakeShared<Private::FPredictedStateStorage>(int32(sizeof(TState)), int32(alignof(TState)));
			FMemory::Memcpy(NewStorage->GetGameStateBytes(), &InitialValue, sizeof(TState));
			return TPredictedInputStateHandle<TState>(MoveTemp(NewStorage));
		}

		bool IsValid() const
		{
			return Storage.IsValid() && !Storage->IsReleased();
		}

		void Release()
		{
			if (Storage.IsValid())
			{
				Storage->Release();
				Storage.Reset();
			}
		}

		/** Game thread only: authoritative game state. */
		TState& Game()
		{
			check(IsInGameThread());
			check(Storage.IsValid());
			return *static_cast<TState*>(Storage->GetGameStateBytes());
		}

		const TState& Game() const
		{
			check(IsInGameThread());
			check(Storage.IsValid());
			return *static_cast<const TState*>(Storage->GetGameStateBytes());
		}

		/** Creates an independent copyable reader for off-game-thread consumption (safe across owner Release/move). */
		TPredictedInputStateReader<TState> CreateReader() const
		{
			check(IsInGameThread());
			return TPredictedInputStateReader<TState>(Storage);
		}

		/**
		 * Convenience read on the owning thread (or while the handle itself is not being moved/released concurrently).
		 * For concurrent off-thread reads across owner Release/move, use CreateReader().
		 */
		bool ReadPresented(TState& Out, uint64* OutInputCycles = nullptr) const
		{
			return Storage.IsValid() && Storage->ReadPresented(&Out, int32(sizeof(TState)), OutInputCycles);
		}

	private:
		friend class ::URenderAsyncEnhancedInputComponent;

		TSharedPtr<Private::FPredictedStateStorage> GetStorageInternal() const
		{
			return Storage;
		}

		explicit TPredictedInputStateHandle(TSharedRef<Private::FPredictedStateStorage> InStorage)
			: Storage(MoveTemp(InStorage))
		{
		}

		TSharedPtr<Private::FPredictedStateStorage> Storage;
	};
}

#undef UE_API
