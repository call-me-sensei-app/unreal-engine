// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	ShaderMapResourceSharedCode.h: 
=============================================================================*/

#pragma once

#include "Shader.h"
#include <atomic>

class FShaderMapResource_SharedCode final : public FShaderMapResource
{
	void ReleaseRHIShadersFromLibrary();

public:
	FShaderMapResource_SharedCode(class FShaderLibraryInstance* InLibraryInstance, int32 InShaderMapIndex);
	virtual ~FShaderMapResource_SharedCode();

	// FRenderResource interface.
	virtual void ReleaseResource() override
	{
		FShaderMapResource::ReleaseResource();
		ensureMsgf(!bEntireShaderMapPreloaded && !LibraryInstance, TEXT("FShaderMapResource_SharedCode::ReleaseRHI() was not called on a shadermap resource owned by %s"), *GetOwnerName().ToString());
	}
	virtual void ReleaseRHI() override;

	// FShaderMapResource interface
	virtual FShaderHash GetShaderHash(int32 ShaderIndex) override;
	virtual FRHIShader* CreateRHIShaderOrCrash(int32 ShaderIndex, bool bRequired) override;
	virtual void ReleasePreloadedShaderCode(int32 ShaderIndex) override;
	virtual void PreloadShader(int32 ShaderIndex, FGraphEventArray& OutCompletionEvents) override;
	virtual void PreloadShaderMap(FGraphEventArray& OutCompletionEvents) override;
	virtual bool TryRelease() override;
	virtual uint32 GetSizeBytes() const override { return sizeof(*this) + GetAllocatedSize(); }
	virtual FString GetFriendlyName() const override;
	virtual int32 GetGroupIndexForShader(int32 ShaderIndex) const override;
	virtual int32 GetLibraryId() const override;
	virtual int32 GetLibraryShaderIndex(int32 ShaderIndex) const override;
	virtual uint32 GetShaderSizeBytes(int32 ShaderIndex) const override;
	virtual FShaderHash GetShaderMapHash() const override;
	virtual bool IsResolved() const override;

	// Assigns this resource to the new shader library with its new shadermap index. See FShaderLibrariesCollection::MoveShaderMapResourceOwnership().
	void AssignToNewShaderLibrary(FShaderLibraryInstance* NewLibraryInstance, int32 NewShaderMapIndex);

	/** Drops library and preload references and clears the library binding while Moving is set, so a later render-thread ReleaseRHI doesn't race woken Required shader work.
	 *  Doesn't clear the RHI shader slots: that ReleaseRHI does. */
	void DetachFromShaderLibrary();

	class FShaderLibraryInstance* LibraryInstance;
	int32 ShaderMapIndex;
	bool bEntireShaderMapPreloaded;
	/** Claimed once with exchange by TryRemoveResource (under ResourceLock) or by TryRelease when unbound.
	    A resurrection lets refs hit zero more than once, so only one release attempt may win. */
	std::atomic<bool> bReleaseClaimed{ false };

private:
	/** Copied at creation, because GetShaderMapHash may be called after ReleaseRHI cleared LibraryInstance. A move keeps the same hash. */
	const FShaderHash ShaderMapHash;
};
