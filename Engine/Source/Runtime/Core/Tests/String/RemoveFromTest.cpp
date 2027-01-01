// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_TESTS

#include "String/RemoveFrom.h"

#include "Containers/StringView.h"
#include "Tests/TestHarnessAdapter.h"

TEST_CASE_NAMED(FStringRemoveFromTest, "System::Core::String::RemoveFrom", "[Core][String][SmokeFilter]")
{
	SECTION("RemoveFromStart")
	{
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AbCABCAbCABC"), TEXTVIEW("Ab")) == TEXTVIEW("CABCAbCABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AbCABCAbCABC"), TEXTVIEW("Abc")) == TEXTVIEW("AbCABCAbCABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AbCABCAbCABC"), TEXTVIEW("Abc"), ESearchCase::IgnoreCase) == TEXTVIEW("ABCAbCABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AbCABCAbCABC"), TEXTVIEW("AbD"), ESearchCase::IgnoreCase) == TEXTVIEW("AbCABCAbCABC"));
		
		// Empty
		CHECK(UE::String::RemoveFromStart(TEXTVIEW(""), TEXTVIEW("A")) == TEXTVIEW(""));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW(""), TEXTVIEW("ABC")) == TEXTVIEW(""));

		// Exact
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("A"), TEXTVIEW("A")) == TEXTVIEW(""));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("A"), TEXTVIEW("A"), ESearchCase::IgnoreCase) == TEXTVIEW(""));

		// Duplicate
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AA"), TEXTVIEW("A")) == TEXTVIEW("A"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AA"), TEXTVIEW("A"), ESearchCase::IgnoreCase) == TEXTVIEW("A"));

		// Different Case
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("A"), TEXTVIEW("a")) == TEXTVIEW("A"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("A"), TEXTVIEW("a"), ESearchCase::IgnoreCase) == TEXTVIEW(""));

		// Substring
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXTVIEW("A")) == TEXTVIEW("BC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXTVIEW("a")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXTVIEW("a"), ESearchCase::IgnoreCase) == TEXTVIEW("BC"));

		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXTVIEW("B")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXTVIEW("C")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXTVIEW("BC")) == TEXTVIEW("ABC"));
	}

	SECTION("RemoveFromStart with null-terminated prefixes")
	{
		// Literals
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AbCABC"), TEXT("Ab")) == TEXTVIEW("CABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AbCABC"), TEXT("Abc")) == TEXTVIEW("AbCABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AbCABC"), TEXT("Abc"), ESearchCase::IgnoreCase) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("AbCABC"), TEXT("AbD"), ESearchCase::IgnoreCase) == TEXTVIEW("AbCABC"));

		// Exact, and a prefix longer than the view, including when the memory beyond the view would match
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXT("ABC")) == TEXTVIEW(""));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXT("ABCD")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABCD").Left(3), TEXT("ABCD")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABCD").Left(3), TEXT("abcd"), ESearchCase::IgnoreCase) == TEXTVIEW("ABC"));

		// Empty and null
		const TCHAR* NullPrefix = nullptr;
		CHECK(UE::String::RemoveFromStart(TEXTVIEW(""), TEXT("A")) == TEXTVIEW(""));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), TEXT("")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), NullPrefix) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW(""), NullPrefix) == TEXTVIEW(""));

		// Pointers, const and non-const, and buffers which are compared up to their terminator, not their extent
		TCHAR Buffer[16] = TEXT("ab");
		TCHAR* MutablePrefix = Buffer;
		const TCHAR* ConstPrefix = Buffer;
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), Buffer) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), Buffer, ESearchCase::IgnoreCase) == TEXTVIEW("C"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), MutablePrefix, ESearchCase::IgnoreCase) == TEXTVIEW("C"));
		CHECK(UE::String::RemoveFromStart(TEXTVIEW("ABC"), ConstPrefix, ESearchCase::IgnoreCase) == TEXTVIEW("C"));

		// Other character types, including a compatible prefix
		CHECK(UE::String::RemoveFromStart(ANSITEXTVIEW("AbCABC"), "aBc", ESearchCase::IgnoreCase) == ANSITEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(UTF8TEXTVIEW("AbCABC"), UTF8TEXT("aBc"), ESearchCase::IgnoreCase) == UTF8TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(UTF8TEXTVIEW("AbCABC"), "aBc", ESearchCase::IgnoreCase) == UTF8TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromStart(UTF8TEXTVIEW("AbCABC"), "aBc") == UTF8TEXTVIEW("AbCABC"));
	}

	SECTION("RemoveFromEnd")
	{
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AbCABCAbCABC"), TEXTVIEW("ABC")) == TEXTVIEW("AbCABCAbC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AbCABCAbCABC"), TEXTVIEW("abc")) == TEXTVIEW("AbCABCAbCABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AbCABCAbCABC"), TEXTVIEW("abc"), ESearchCase::IgnoreCase) == TEXTVIEW("AbCABCAbC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AbCABCAbCABC"), TEXTVIEW("abD"), ESearchCase::IgnoreCase) == TEXTVIEW("AbCABCAbCABC"));

		// Empty
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW(""), TEXTVIEW("A")) == TEXTVIEW(""));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW(""), TEXTVIEW("ABC")) == TEXTVIEW(""));

		// Exact
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("A"), TEXTVIEW("A")) == TEXTVIEW(""));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("A"), TEXTVIEW("A"), ESearchCase::IgnoreCase) == TEXTVIEW(""));

		// Duplicate
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AA"), TEXTVIEW("A")) == TEXTVIEW("A"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AA"), TEXTVIEW("A"), ESearchCase::IgnoreCase) == TEXTVIEW("A"));

		// Different Case
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("A"), TEXTVIEW("a")) == TEXTVIEW("A"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("A"), TEXTVIEW("a"), ESearchCase::IgnoreCase) == TEXTVIEW(""));

		// Substring
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXTVIEW("C")) == TEXTVIEW("AB"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXTVIEW("c")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXTVIEW("c"), ESearchCase::IgnoreCase) == TEXTVIEW("AB"));

		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXTVIEW("A")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXTVIEW("B")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXTVIEW("AB")) == TEXTVIEW("ABC"));
	}

	SECTION("RemoveFromEnd with null-terminated suffixes")
	{
		// Literals
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AbCABC"), TEXT("BC")) == TEXTVIEW("AbCA"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AbCABC"), TEXT("abc")) == TEXTVIEW("AbCABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AbCABC"), TEXT("abc"), ESearchCase::IgnoreCase) == TEXTVIEW("AbC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("AbCABC"), TEXT("abD"), ESearchCase::IgnoreCase) == TEXTVIEW("AbCABC"));

		// Exact, and a suffix longer than the view, including when the memory before the view would match
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXT("ABC")) == TEXTVIEW(""));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXT("ZABC")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ZABC").Right(3), TEXT("ZABC")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ZABC").Right(3), TEXT("zabc"), ESearchCase::IgnoreCase) == TEXTVIEW("ABC"));

		// Empty and null
		const TCHAR* NullSuffix = nullptr;
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW(""), TEXT("A")) == TEXTVIEW(""));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), TEXT("")) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), NullSuffix) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW(""), NullSuffix) == TEXTVIEW(""));

		// Pointers, const and non-const, and buffers which are compared up to their terminator, not their extent
		TCHAR Buffer[16] = TEXT("bc");
		TCHAR* MutableSuffix = Buffer;
		const TCHAR* ConstSuffix = Buffer;
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), Buffer) == TEXTVIEW("ABC"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), Buffer, ESearchCase::IgnoreCase) == TEXTVIEW("A"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), MutableSuffix, ESearchCase::IgnoreCase) == TEXTVIEW("A"));
		CHECK(UE::String::RemoveFromEnd(TEXTVIEW("ABC"), ConstSuffix, ESearchCase::IgnoreCase) == TEXTVIEW("A"));

		// Other character types, including a compatible suffix
		CHECK(UE::String::RemoveFromEnd(ANSITEXTVIEW("AbCABC"), "aBc", ESearchCase::IgnoreCase) == ANSITEXTVIEW("AbC"));
		CHECK(UE::String::RemoveFromEnd(UTF8TEXTVIEW("AbCABC"), UTF8TEXT("aBc"), ESearchCase::IgnoreCase) == UTF8TEXTVIEW("AbC"));
		CHECK(UE::String::RemoveFromEnd(UTF8TEXTVIEW("AbCABC"), "aBc", ESearchCase::IgnoreCase) == UTF8TEXTVIEW("AbC"));
		CHECK(UE::String::RemoveFromEnd(UTF8TEXTVIEW("AbCABC"), "aBc") == UTF8TEXTVIEW("AbCABC"));
	}
}

#endif //WITH_TESTS
