// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"

class ULevel;

namespace UE::AgentEditor
{
	void StartSaveGuard();
	bool CanSaveLevel(const ULevel& Level, const FString& PackageName);
	FString ConsumeSaveConflict();
}
