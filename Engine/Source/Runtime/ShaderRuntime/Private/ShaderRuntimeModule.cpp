// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "IShaderRuntimeModule.h"
#include "ShaderRuntimeRegistry.h"
#include "Modules/ModuleManager.h"
#if UE_SHADER_RUNTIME_WITH_D3D
#include "D3D/ShaderRuntimeD3D.h"
#endif

class FShaderRuntimeModule : public IShaderRuntimeModule
{
public:
	FShaderRuntimeModule()
	{
	}

	virtual void StartupModule() override
	{
#if UE_SHADER_RUNTIME_WITH_D3D
		RuntimeD3D = MakeUnique<FShaderRuntimeD3D>();

		FShaderRuntimeRegistry& Registry = FShaderRuntimeRegistry::Get();
		Registry.Register(SP_PCD3D_SM6, RuntimeD3D.Get());
#endif
	}

	virtual void ShutdownModule() override
	{
#if UE_SHADER_RUNTIME_WITH_D3D
		FShaderRuntimeRegistry& Registry = FShaderRuntimeRegistry::Get();
		Registry.Deregister(SP_PCD3D_SM6);
#endif
	}

private:
#if UE_SHADER_RUNTIME_WITH_D3D
	TUniquePtr<FShaderRuntimeD3D> RuntimeD3D;
#endif
};

IMPLEMENT_MODULE(FShaderRuntimeModule, ShaderRuntime);
