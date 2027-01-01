// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// TLS through pthread keys; thread ids from Emscripten's pthread_self (the thread's control block address in the wasm
// heap, unique per live thread).

#pragma once

#include "CoreTypes.h"
#include "WasmSystemIncludes.h" // IWYU pragma: export
#include "Misc/AssertionMacros.h"
#include "GenericPlatform/GenericPlatformTLS.h"

struct FWASMTLS : public FGenericPlatformTLS
{
#if defined(UE_WASM_NO_PTHREAD) && UE_WASM_NO_PTHREAD
	static inline uint32 GetCurrentThreadId(void)
	{
		return 1u;
	}

	static void ClearThreadIdTLS(void)
	{
	}

	static constexpr uint32 MaxSingleThreadSlots = 512;

	static inline void** SingleThreadSlots()
	{
		static void* Slots[MaxSingleThreadSlots] = {};
		return Slots;
	}

	static inline uint8* SingleThreadUsed()
	{
		static uint8 Used[MaxSingleThreadSlots] = {};
		return Used;
	}

	static uint32 AllocTlsSlot(void)
	{
		uint8* Used = SingleThreadUsed();
		for (uint32 i = 0; i < MaxSingleThreadSlots; ++i)
		{
			if (!Used[i])
			{
				Used[i] = 1;
				SingleThreadSlots()[i] = nullptr;
				return i;
			}
		}
		return static_cast<uint32>(INDEX_NONE);
	}

	static UE_FORCEINLINE_HINT void SetTlsValue(uint32 SlotIndex, void* Value)
	{
		if (SlotIndex < MaxSingleThreadSlots)
		{
			SingleThreadSlots()[SlotIndex] = Value;
		}
	}

	static UE_FORCEINLINE_HINT void* GetTlsValue(uint32 SlotIndex)
	{
		return (SlotIndex < MaxSingleThreadSlots) ? SingleThreadSlots()[SlotIndex] : nullptr;
	}

	static UE_FORCEINLINE_HINT void FreeTlsSlot(uint32 SlotIndex)
	{
		if (SlotIndex < MaxSingleThreadSlots)
		{
			SingleThreadSlots()[SlotIndex] = nullptr;
			SingleThreadUsed()[SlotIndex] = 0;
		}
	}
#else
	static inline uint32 GetCurrentThreadId(void)
	{
		return static_cast<uint32>(pthread_self());
	}

	static void ClearThreadIdTLS(void)
	{
	}

	static uint32 AllocTlsSlot(void)
	{
		pthread_key_t Key = 0;
		if (pthread_key_create(&Key, nullptr) != 0)
		{
			return static_cast<uint32>(INDEX_NONE);
		}
		if (static_cast<uint32>(Key) == static_cast<uint32>(INDEX_NONE))
		{
			pthread_key_t NewKey = 0;
			const int SecondKeyAllocResult = pthread_key_create(&NewKey, nullptr);
			pthread_key_delete(Key);
			if (SecondKeyAllocResult != 0)
			{
				return static_cast<uint32>(INDEX_NONE);
			}
			Key = NewKey;
		}
		return static_cast<uint32>(Key);
	}

	static UE_FORCEINLINE_HINT void SetTlsValue(uint32 SlotIndex, void* Value)
	{
		pthread_setspecific(static_cast<pthread_key_t>(SlotIndex), Value);
	}

	static UE_FORCEINLINE_HINT void* GetTlsValue(uint32 SlotIndex)
	{
		return pthread_getspecific(static_cast<pthread_key_t>(SlotIndex));
	}

	static UE_FORCEINLINE_HINT void FreeTlsSlot(uint32 SlotIndex)
	{
		pthread_key_delete(static_cast<pthread_key_t>(SlotIndex));
	}
#endif
};

typedef FWASMTLS FPlatformTLS;
