// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"

namespace UE::AgentEditor
{
	class FAgentGPUSlot
	{
	public:
		~FAgentGPUSlot() { Release(); }

		bool Acquire(int32 NumSlots, int32 RequiredMB, float TimeoutSeconds);
		void Release();
		bool IsHeld() const { return Fd >= 0; }

	private:
		int Fd = -1;
	};
}
