// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NetworkAutomationTest.h"
#include "NetworkAutomationTestMacros.h"
#include "Containers/ArrayView.h"
#include "HAL/UnrealMemory.h"
#include "Math/RandomStream.h"
#include "Serialization/BitReader.h"
#include "Serialization/BitWriter.h"
#include <limits>

namespace UE::Net::Private::BitArchiveTests
{
	static TArray<uint8> MakeRandomBytes(int32 NumBytes, int32 Seed)
	{
		FRandomStream Random(Seed);
		TArray<uint8> Bytes;

		Bytes.SetNumUninitialized(NumBytes);

		for (uint8& CurByte : Bytes)
		{
			CurByte = static_cast<uint8>(Random.RandRange(0, 255));
		}

		return Bytes;
	}

	/** The bits of Source from bit FirstBit to bit NumBits, starting at bit 0, with the bits after them in the last byte cleared */
	static TArray<uint8> GetBits(TConstArrayView<uint8> Source, int64 NumBits, int64 FirstBit)
	{
		FBitReader Reader(Source.GetData(), NumBits);
		TArray<uint8> Bits;

		Reader.Skip(static_cast<int32>(FirstBit));
		Bits.SetNumZeroed(static_cast<int32>((NumBits - FirstBit + 7) >> 3));

		if (NumBits > FirstBit)
		{
			Reader.SerializeBits(Bits.GetData(), NumBits - FirstBit);
		}

		return Bits;
	}

	static bool HoldsBytes(const FBitReader& Reader, TConstArrayView<uint8> Expected)
	{
		return Reader.GetNumBytes() == Expected.Num() && Reader.GetBuffer().Num() == Expected.Num() && FMemory::Memcmp(Reader.GetData(), Expected.GetData(), Expected.Num()) == 0;
	}
}

namespace UE::Net::Private
{
	UE_NET_TEST(FNetBitArchive, ResetData)
	{
		using namespace BitArchiveTests;

		const TArray<uint8> Small = MakeRandomBytes(10, 1);
		const TArray<uint8> Large = MakeRandomBytes(300, 2);
		const TArray<uint8> OtherSmall = MakeRandomBytes(12, 3);
		FBitReader Reader;

		Reader.ResetData(Small.GetData(), (Small.Num() * 8) - 3);

		UE_NET_ASSERT_TRUE_MSG(HoldsBytes(Reader, GetBits(Small, (Small.Num() * 8) - 3, 0)), "ResetData copies the bits, and clears the bits after them in the last byte");
		UE_NET_ASSERT_EQ_MSG(Reader.GetNumBits(), int64((Small.Num() * 8) - 3), "ResetData sets the number of bits");

		Reader.Skip(7);
		Reader.SetError();
		Reader.ResetData(Large.GetData(), Large.Num() * 8);

		const uint8* LargeData = Reader.GetData();
		const int32 LargeCapacity = Reader.GetBuffer().Max();

		UE_NET_ASSERT_EQ_MSG(Reader.GetPosBits(), int64(0), "ResetData resets the position");
		UE_NET_ASSERT_FALSE_MSG(Reader.IsError(), "ResetData clears the error");
		UE_NET_ASSERT_TRUE_MSG(HoldsBytes(Reader, Large), "ResetData copies a larger packet");

		Reader.ResetData(OtherSmall.GetData(), OtherSmall.Num() * 8);

		UE_NET_ASSERT_TRUE_MSG(HoldsBytes(Reader, OtherSmall), "ResetData copies a smaller packet");
		UE_NET_ASSERT_EQ_MSG(Reader.GetData(), LargeData, "ResetData keeps the buffer for a smaller packet");
		UE_NET_ASSERT_EQ_MSG(Reader.GetBuffer().Max(), LargeCapacity, "ResetData keeps the capacity for a smaller packet");

		Reader.ResetData(Large.GetData(), Large.Num() * 8);

		UE_NET_ASSERT_EQ_MSG(Reader.GetData(), LargeData, "ResetData reuses the buffer for a packet it already held");
		UE_NET_ASSERT_EQ_MSG(Reader.GetBuffer().Max(), LargeCapacity, "ResetData keeps the capacity for a packet it already held");

		Reader.ResetData(nullptr, 20);

		UE_NET_ASSERT_EQ_MSG(Reader.GetNumBits(), int64(20), "ResetData without data sets the number of bits");
		UE_NET_ASSERT_EQ_MSG(Reader.GetBuffer().Num(), 3, "ResetData without data sizes the buffer");
		UE_NET_ASSERT_EQ_MSG(Reader.GetData(), LargeData, "ResetData without data keeps the buffer");
	}

	UE_NET_TEST(FNetBitArchive, DiscardReadBits)
	{
		using namespace BitArchiveTests;

		const TArray<uint8> Source = MakeRandomBytes(37, 4);

		for (const int64 NumBits : { int64(37 * 8), int64(37 * 8) - 5, int64(9) })
		{
			for (int64 ReadBits=0; ReadBits<=FMath::Min<int64>(NumBits, 40); ReadBits++)
			{
				FBitReader Reader(Source.GetData(), NumBits);
				const uint8* Data = Reader.GetData();

				Reader.Skip(static_cast<int32>(ReadBits));
				Reader.DiscardReadBits();

				const bool bMatches = Reader.GetPosBits() == 0 && Reader.GetNumBits() == NumBits - ReadBits && HoldsBytes(Reader, GetBits(Source, NumBits, ReadBits));

				UE_NET_ASSERT_TRUE_MSG(bMatches, "The unread bits move to the start, with the bits after them cleared. NumBits " << NumBits << ", ReadBits " << ReadBits);
				const bool bBufferInPlace = Reader.GetData() == Data || Reader.GetNumBytes() == 0;

				UE_NET_ASSERT_TRUE_MSG(bBufferInPlace, "The buffer stays in place. NumBits " << NumBits << ", ReadBits " << ReadBits);
			}
		}

		{
			FBitReader Reader(Source.GetData(), Source.Num() * 8);

			Reader.Skip(Source.Num() * 8);
			Reader.DiscardReadBits();

			UE_NET_ASSERT_EQ_MSG(Reader.GetNumBits(), int64(0), "With every bit read, no bit is left");
			UE_NET_ASSERT_EQ_MSG(Reader.GetPosBits(), int64(0), "With every bit read, the position is 0");
			UE_NET_ASSERT_EQ_MSG(Reader.GetBuffer().Num(), 0, "With every bit read, no byte is left");
		}

		{
			FBitReader Reader(Source.GetData(), 291);

			Reader.Skip(291 - 3);
			Reader.DiscardReadBits();

			UE_NET_ASSERT_TRUE_MSG(HoldsBytes(Reader, GetBits(Source, 291, 291 - 3)), "The last bits of a long reader move to the start");
		}

		{
			FBitReader Reader(Source.GetData(), 64);
			FBitReader Reference(Source.GetData(), 64);
			uint32 Value = 0;
			uint32 ExpectedValue = 0;

			Reader.Skip(5);
			Reader.DiscardReadBits();
			Reader.SerializeBits(&Value, 32);
			Reference.Skip(5);
			Reference.SerializeBits(&ExpectedValue, 32);

			UE_NET_ASSERT_EQ_MSG(Value, ExpectedValue, "A reader reads the unread bits after DiscardReadBits");
			UE_NET_ASSERT_EQ_MSG(Reader.GetBitsLeft(), int64(27), "A reader counts the bits left after DiscardReadBits");
			UE_NET_ASSERT_FALSE_MSG(Reader.IsError(), "Reading after DiscardReadBits does not overflow");
		}

		{
			FBitReader Reader;

			Reader.ResetData(nullptr, 30);
			FMemory::Memset(Reader.GetData(), 0xFF, Reader.GetBuffer().Num());
			Reader.Skip(3);
			Reader.DiscardReadBits();

			UE_NET_ASSERT_EQ_MSG(Reader.GetNumBits(), int64(27), "DiscardReadBits keeps the unread bits of a reader filled through GetData");
			UE_NET_ASSERT_EQ_MSG(Reader.GetData()[3], uint8(0x07), "DiscardReadBits clears the bits after the last bit");
		}

		{
			FBitReader LongReader(Source.GetData(), 50);

			LongReader.Skip(50);

			FBitReaderMark PastEnd(LongReader);
			FBitReader Reader(Source.GetData(), 20);

			PastEnd.Pop(Reader);
			Reader.DiscardReadBits();

			UE_NET_ASSERT_EQ_MSG(Reader.GetNumBits(), int64(0), "A position past the end leaves no bit");
			UE_NET_ASSERT_EQ_MSG(Reader.GetPosBits(), int64(0), "A position past the end leaves position 0");
			UE_NET_ASSERT_EQ_MSG(Reader.GetBuffer().Num(), 0, "A position past the end leaves no byte");
		}

		{
			FBitReader Reader(Source.GetData(), Source.Num() * 8);

			Reader.Skip(11);
			Reader.SetError();
			Reader.DiscardReadBits();

			UE_NET_ASSERT_TRUE_MSG(Reader.IsError(), "DiscardReadBits leaves the error state as it is");
			UE_NET_ASSERT_EQ_MSG(Reader.GetNumBits(), int64((Source.Num() * 8) - 11), "DiscardReadBits drops the read bits of a reader in error");
		}
	}

	UE_NET_TEST(FNetBitArchive, SerializeIntPacked32)
	{
		{
			const uint32 Values[] =
			{
				std::numeric_limits<uint32>::lowest(), std::numeric_limits<uint32>::max(), uint32(0), uint32(-1), (std::numeric_limits<uint32>::max() + std::numeric_limits<uint32>::lowest()) / uint32(2) - uint32(15), uint32(2048458 % std::numeric_limits<uint32>::max())
			};

			const SIZE_T ValueCount = sizeof(Values) / sizeof(Values[0]);

			for (SIZE_T ValueIt = 0; ValueIt < ValueCount; ++ValueIt)
			{
				uint32 Value = Values[ValueIt];

				FBitWriter Writer(0, true);
				Writer.SerializeIntPacked(Value);

				UE_NET_ASSERT_FALSE(Writer.IsError());

				FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

				uint32 ResultValue = ~Value;
				Reader.SerializeIntPacked(ResultValue);

				UE_NET_ASSERT_FALSE(Reader.IsError());
				UE_NET_ASSERT_EQ(Value, ResultValue);
			}
		}
	}

	UE_NET_TEST(FNetBitArchive, SerializeIntPacked64)
	{
		{
			const uint64 Values[] =
			{
				std::numeric_limits<uint64>::lowest(), std::numeric_limits<uint64>::max(), uint64(0), uint64(-1), (std::numeric_limits<uint64>::max() + std::numeric_limits<uint64>::lowest()) / uint64(2) - uint64(15), uint64(2048458 % std::numeric_limits<uint64>::max())
			};

			const SIZE_T ValueCount = sizeof(Values) / sizeof(Values[0]);

			for (SIZE_T ValueIt = 0; ValueIt < ValueCount; ++ValueIt)
			{
				uint64 Value = Values[ValueIt];

				FBitWriter Writer(0, true);
				Writer.SerializeIntPacked64(Value);

				UE_NET_ASSERT_FALSE(Writer.IsError());

				FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

				uint64 ResultValue = ~Value;
				Reader.SerializeIntPacked64(ResultValue);

				UE_NET_ASSERT_FALSE(Reader.IsError());
				UE_NET_ASSERT_EQ(Value, ResultValue);
			}
		}
	}

	// Pulled from NetBitsTest.cpp
	UE_NET_TEST(FNetBitArchive, SerializeInt)
	{
		// SerializeInt, Zero Value, 2 range
		{
			FBitWriter Writer(0, true);

			uint32 WriteValue = 0;
			Writer.SerializeInt(WriteValue, 2);

			UE_NET_ASSERT_FALSE(Writer.IsError());
			UE_NET_ASSERT_EQ(Writer.GetNumBits(), (int64)1);

			FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

			uint32 ReadValue = ~WriteValue;
			Reader.SerializeInt(ReadValue, 2);

			UE_NET_ASSERT_FALSE(Reader.IsError());
			UE_NET_ASSERT_EQ(ReadValue, WriteValue);
		}

		// SerializeInt, 1 Value, 2 range
		{
			FBitWriter Writer(0, true);

			uint32 WriteValue = 1;
			Writer.SerializeInt(WriteValue, 2);

			UE_NET_ASSERT_FALSE(Writer.IsError());
			UE_NET_ASSERT_EQ(Writer.GetNumBits(), (int64)1);

			FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

			uint32 ReadValue = ~WriteValue;
			Reader.SerializeInt(ReadValue, 2);

			UE_NET_ASSERT_FALSE(Reader.IsError());
			UE_NET_ASSERT_EQ(ReadValue, WriteValue);
		}

		// SerializeInt, 0 Value, 3 range
		{
			FBitWriter Writer(0, true);

			uint32 WriteValue = 0;
			Writer.SerializeInt(WriteValue, 3);

			UE_NET_ASSERT_FALSE(Writer.IsError());
			UE_NET_ASSERT_EQ(Writer.GetNumBits(), (int64)2);

			FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

			uint32 ReadValue = ~WriteValue;
			Reader.SerializeInt(ReadValue, 3);

			UE_NET_ASSERT_FALSE(Reader.IsError());
			UE_NET_ASSERT_EQ(ReadValue, WriteValue);
		}

		// SerializeInt, 1 Value, 3 range
		{
			FBitWriter Writer(0, true);
			uint32 WriteValue = 1;

			Writer.SerializeInt(WriteValue, 3);

			UE_NET_ASSERT_FALSE(Writer.IsError());
			UE_NET_ASSERT_EQ(Writer.GetNumBits(), (int64)1);

			FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

			uint32 ReadValue = ~WriteValue;
			Reader.SerializeInt(ReadValue, 3);

			UE_NET_ASSERT_FALSE(Reader.IsError());
			UE_NET_ASSERT_EQ(ReadValue, WriteValue);
		}

		// SerializeInt, 2 Value, 3 range
		{
			FBitWriter Writer(0, true);
			uint32 WriteValue = 2;

			Writer.SerializeInt(WriteValue, 3);

			UE_NET_ASSERT_FALSE(Writer.IsError());
			UE_NET_ASSERT_EQ(Writer.GetNumBits(), (int64)2);

			FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

			uint32 ReadValue = ~WriteValue;
			Reader.SerializeInt(ReadValue, 3);

			UE_NET_ASSERT_FALSE(Reader.IsError());
			UE_NET_ASSERT_EQ(ReadValue, WriteValue);
		}

		// SerializeInt, 0 Value, 4294967295U range
		{
			FBitWriter Writer(0, true);
			uint32 WriteValue = 0;

			Writer.SerializeInt(WriteValue, 4294967295U);

			UE_NET_ASSERT_FALSE(Writer.IsError());
			UE_NET_ASSERT_EQ(Writer.GetNumBits(), (int64)32);

			FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

			uint32 ReadValue = ~WriteValue;
			Reader.SerializeInt(ReadValue, 4294967295U);

			UE_NET_ASSERT_FALSE(Reader.IsError());
			UE_NET_ASSERT_EQ(ReadValue, WriteValue);
		}

		// SerializeInt, 4294967294U Value, 4294967295U range
		{
			FBitWriter Writer(0, true);
			uint32 WriteValue = 4294967294U;

			Writer.SerializeInt(WriteValue, 4294967295U);

			UE_NET_ASSERT_FALSE(Writer.IsError());
			UE_NET_ASSERT_EQ(Writer.GetNumBits(), (int64)32);

			FBitReader Reader(Writer.GetData(), Writer.GetNumBits());

			uint32 ReadValue = ~WriteValue;
			Reader.SerializeInt(ReadValue, 4294967295U);

			UE_NET_ASSERT_FALSE(Reader.IsError());
			UE_NET_ASSERT_EQ(ReadValue, WriteValue);
		}
	}
}
