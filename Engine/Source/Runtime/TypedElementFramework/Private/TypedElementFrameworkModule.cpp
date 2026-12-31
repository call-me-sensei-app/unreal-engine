// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Elements/Framework/TypedElementRegistry.h"
#include "Modules/ModuleManager.h"

class FTypedElementFrameworkModule : public FDefaultModuleImpl
{
public:
	virtual void StartupModule() override
	{
#if WITH_EDITOR || !defined(UE_COMPILE_TYPED_ELEMENTS) || UE_COMPILE_TYPED_ELEMENTS
		UTypedElementRegistry::Private_InitializeInstance();
#endif
	}

	virtual void ShutdownModule() override
	{
#if WITH_EDITOR || !defined(UE_COMPILE_TYPED_ELEMENTS) || UE_COMPILE_TYPED_ELEMENTS
		UTypedElementRegistry::Private_ShutdownInstance();
#endif
	}
};

IMPLEMENT_MODULE(FTypedElementFrameworkModule, TypedElementFramework)
