// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Concepts/CompatibleStringViewable.h"
#include "Containers/StringFwd.h"
#include "Misc/CString.h"
#include <type_traits>

namespace UE::String
{
	template <typename CharType, CCompatibleStringViewable<CharType> PrefixType>
	[[nodiscard]] inline TStringView<CharType> RemoveFromStart(const TStringView<CharType> View, const PrefixType InPrefix, ESearchCase::Type SearchCase = ESearchCase::CaseSensitive)
	{
		if constexpr (std::is_pointer_v<PrefixType>)
		{
			// Compare as we go rather than constructing a view of the prefix, which would need its length first
			if (!InPrefix)
			{
				return View;
			}

			const int32 PrefixLen = UE::Core::Private::MatchNullTerminatedPrefix(View.GetData(), View.Len(), (const CharType*)InPrefix, SearchCase);
			return PrefixLen == INDEX_NONE ? View : View.RightChop(PrefixLen);
		}
		else
		{
			const TStringView<CharType> Prefix(InPrefix);
			return View.StartsWith(Prefix, SearchCase) ? View.RightChop(Prefix.Len()) : View;
		}
	}

	template <typename CharType, CCompatibleStringViewable<CharType> PrefixType>
	[[nodiscard]] inline TStringView<CharType> RemoveFromEnd(const TStringView<CharType> View, const PrefixType InPrefix, ESearchCase::Type SearchCase = ESearchCase::CaseSensitive)
	{
		if constexpr (std::is_pointer_v<PrefixType>)
		{
			// Stop measuring the suffix once it is known to be longer than the view, rather than constructing a view of it
			if (!InPrefix)
			{
				return View;
			}

			const int32 SuffixLen = UE::Core::Private::MatchNullTerminatedSuffix(View.GetData(), View.Len(), (const CharType*)InPrefix, SearchCase);
			return SuffixLen == INDEX_NONE ? View : View.LeftChop(SuffixLen);
		}
		else
		{
			const TStringView<CharType> Prefix(InPrefix);
			return View.EndsWith(Prefix, SearchCase) ? View.LeftChop(Prefix.Len()) : View;
		}
	}
} // UE::String
