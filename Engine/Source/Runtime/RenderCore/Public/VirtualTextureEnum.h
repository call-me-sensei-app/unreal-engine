// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Misc/EnumRange.h"
#if WITH_COREUOBJECT
#include "VirtualTextureEnum.generated.h"
#else
#ifndef UENUM
#define UENUM(...)
#endif
#ifndef UMETA
#define UMETA(...)
#endif
#endif

/** Enumeration of the priority assigned to a given virtual texture producer. Must match EVTProducerPriority in RenderCore (they are duplicate because RenderCore cannot declare UENUMs) */
UENUM()
enum class EVTProducerPriority : uint8
{
	Lowest = 0,
	Lower,
	Low,
	BelowNormal,
	Normal,
	AboveNormal,
	High,
	Highest, 

	Count UMETA(Hidden)
};
ENUM_RANGE_BY_COUNT(EVTProducerPriority, EVTProducerPriority::Count);


/** Describes whether an invalidated VT area should be prioritized against others. Allows to improve reactiveness when invalidating a large number of pages */
UENUM()
enum class EVTInvalidatePriority : uint8
{
	Normal = 0,
	High,

	Count UMETA(Hidden)
};
ENUM_RANGE_BY_COUNT(EVTInvalidatePriority, EVTInvalidatePriority::Count);
