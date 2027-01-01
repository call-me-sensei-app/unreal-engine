// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Stack.h"

namespace UE::Mover::Private
{
	/**
	 * Steps over a custom thunk's wildcard struct parameter, leaving its property and address in Stack.MostRecentProperty and
	 * Stack.MostRecentPropertyAddress. The caller must check the property's type: a native call (ProcessEvent, e.g. from tests
	 * or Python) passes the placeholder int32 the reflected signature declares, not a struct.
	 */
	inline void StepWildcardParameter(FFrame& Stack)
	{
		Stack.MostRecentPropertyAddress = nullptr;
		Stack.MostRecentPropertyContainer = nullptr;

		// A native call asserts (checkSlow) on both the property type given here and a null result buffer, so step as any property.
		// Blueprint bytecode copies the value into a non-null result buffer and the struct can be any size, so it gets none; a
		// native call's parameter is the int32 placeholder, so an int32 holds it.
		int32 NativeCallPlaceholder = 0;
		Stack.StepCompiledIn<FProperty>(Stack.Code ? nullptr : &NativeCallPlaceholder);
	}
}
