// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "RHIFwd.h"
#include "RHIShaderPlatform.h"
#include "RHIFeatureLevel.h"
#include "ReadOnlyCVARCache.h"

class ITargetPlatform;
class ITargetPlatformSettings;
struct IPooledRenderTarget;
enum class ERayTracingMode : uint8;

extern RENDERCORE_API void RenderUtilsInit();

#define NUM_DEBUG_UTIL_COLORS (32)
inline constexpr FColor DebugUtilColor[NUM_DEBUG_UTIL_COLORS] = 
{
	FColor(20,226,64),
	FColor(210,21,0),
	FColor(72,100,224),
	FColor(14,153,0),
	FColor(186,0,186),
	FColor(54,0,175),
	FColor(25,204,0),
	FColor(15,189,147),
	FColor(23,165,0),
	FColor(26,206,120),
	FColor(28,163,176),
	FColor(29,0,188),
	FColor(130,0,50),
	FColor(31,0,163),
	FColor(147,0,190),
	FColor(1,0,109),
	FColor(2,126,203),
	FColor(3,0,58),
	FColor(4,92,218),
	FColor(5,151,0),
	FColor(18,221,0),
	FColor(6,0,131),
	FColor(7,163,176),
	FColor(8,0,151),
	FColor(102,0,216),
	FColor(10,0,171),
	FColor(11,112,0),
	FColor(12,167,172),
	FColor(13,189,0),
	FColor(16,155,0),
	FColor(178,161,0),
	FColor(19,25,126)
};

#define NUM_CUBE_VERTICES 36

/** The indices for drawing a cube. */
extern RENDERCORE_API const uint16 GCubeIndices[36];

/**
 * Maps from an X,Y,Z cube vertex coordinate to the corresponding vertex index.
 */
inline uint16 GetCubeVertexIndex(uint32 X,uint32 Y,uint32 Z) { return (uint16)(X * 4 + Y * 2 + Z); }

/**
* A 3x1 of xyz(11:11:10) format.
*/
struct FPackedPosition
{
	union
	{
		struct
		{
#if PLATFORM_LITTLE_ENDIAN
			int32	X :	11;
			int32	Y : 11;
			int32	Z : 10;
#else
			int32	Z : 10;
			int32	Y : 11;
			int32	X : 11;
#endif
		} Vector;

		uint32		Packed;
	};

	// Constructors.
	FPackedPosition() : Packed(0) {}
	FPackedPosition(const FVector3f& Other) : Packed(0) 
	{
		Set(Other);
	}
	FPackedPosition(const FVector3d& Other) : Packed(0) 
	{
		Set(Other);
	}
	
	// Conversion operators.
	FPackedPosition& operator=( FVector3f Other )
	{
		Set( Other );
		return *this;
	}
	FPackedPosition& operator=( FVector3d Other )
	{
		Set( Other );
		return *this;
	}

	operator FVector3f() const;
	VectorRegister GetVectorRegister() const;

	// Set functions.
	void Set(const FVector3f& InVector);
	void Set(const FVector3d& InVector);

	// Serializer.
	friend FArchive& operator<<(FArchive& Ar,FPackedPosition& N);
};


/** Flags that control ConstructTexture(2D/2DArray/Volume/etc.) */
enum EConstructTextureFlags : uint32
{
	/** Compress RGBA8 to DXT */
	CTF_Compress =				0x01,
	/** Don't actually compress until the package is saved */
	CTF_DeferCompression =		0x02,
	/** Enable SRGB on the texture */
	CTF_SRGB =					0x04,
	/** Generate mipmaps for the texture */
	CTF_AllowMips =				0x08,
	/** Use DXT1a to get 1 bit alpha but only 4 bits per pixel (note: color of alpha'd out part will be black) */
	CTF_ForceOneBitAlpha =		0x10,
	/** When rendering a masked material, the depth is in the alpha, and anywhere not rendered will be full depth, which should actually be alpha of 0, and anything else is alpha of 255 */
	CTF_RemapAlphaAsMasked =	0x20,
	/** Ensure the alpha channel of the texture is opaque white (255). */
	CTF_ForceOpaque =			0x40,
	/** Don't call a post edit change on the texture. */
	CTF_SkipPostEdit =			0x80,

	/** Default flags (maps to previous defaults to ConstructTexture2D) */
	CTF_Default = CTF_Compress | CTF_SRGB,
};

/**
 * Calculates the amount of memory used for a single mip-map of a texture 3D.
 *
 * Use GPixelFormats[Format].Get3DTextureMipSizeInBytes() instead.
 * 
 * @param TextureSizeX		Number of horizontal texels (for the base mip-level)
 * @param TextureSizeY		Number of vertical texels (for the base mip-level)
 * @param TextureSizeZ		Number of slices (for the base mip-level)
 * @param Format	Texture format
 * @param MipIndex	The index of the mip-map to compute the size of.
 */
RENDERCORE_API SIZE_T CalcTextureMipMapSize3D( uint32 TextureSizeX, uint32 TextureSizeY, uint32 TextureSizeZ, EPixelFormat Format, uint32 MipIndex);

/**
 * Calculates the extent of a mip.
 *
 * Incorrectly forces min mip size to be block dimensions: UE-159189
 * 
 * @param TextureSizeX		Number of horizontal texels (for the base mip-level)
 * @param TextureSizeY		Number of vertical texels (for the base mip-level)
 * @param TextureSizeZ		Number of depth texels (for the base mip-level)
 * @param Format			Texture format
 * @param MipIndex			The index of the mip-map to compute the size of.
 * @param OutXExtent		The extent X of the mip
 * @param OutYExtent		The extent Y of the mip
 * @param OutZExtent		The extent Z of the mip
 */
RENDERCORE_API void CalcMipMapExtent3D( uint32 TextureSizeX, uint32 TextureSizeY, uint32 TextureSizeZ, EPixelFormat Format, uint32 MipIndex, uint32& OutXExtent, uint32& OutYExtent, uint32& OutZExtent );

/**
 * Calculates the extent of a mip.
 *
 * Incorrectly forces min mip size to be block dimensions: UE-159189
 * 
 * @param TextureSizeX		Number of horizontal texels (for the base mip-level)
 * @param TextureSizeY		Number of vertical texels (for the base mip-level)
 * @param Format	Texture format
 * @param MipIndex	The index of the mip-map to compute the size of.
 */
RENDERCORE_API FIntPoint CalcMipMapExtent( uint32 TextureSizeX, uint32 TextureSizeY, EPixelFormat Format, uint32 MipIndex );

/**
 * Calculates the amount of memory used for a single mip-map of a texture.
 * 
 * Use GPixelFormats[Format].Get2DTextureMipSizeInBytes() instead.
 *
 * @param TextureSizeX		Number of horizontal texels (for the base mip-level)
 * @param TextureSizeY		Number of vertical texels (for the base mip-level)
 * @param Format	Texture format
 * @param MipIndex	The index of the mip-map to compute the size of.
 */
RENDERCORE_API SIZE_T CalcTextureMipMapSize( uint32 TextureSizeX, uint32 TextureSizeY, EPixelFormat Format, uint32 MipIndex );

/**
 * Calculates the amount of memory used for a texture.
 *
 * Use GPixelFormats[Format].Get2DTextureSizeInBytes() instead.
 * 
 * @param SizeX		Number of horizontal texels (for the base mip-level)
 * @param SizeY		Number of vertical texels (for the base mip-level)
 * @param Format	Texture format
 * @param MipCount	Number of mip-levels (including the base mip-level)
 */
RENDERCORE_API SIZE_T CalcTextureSize( uint32 SizeX, uint32 SizeY, EPixelFormat Format, uint32 MipCount );

/**
 * Calculates the amount of memory used for a texture.
 *
 * Use GPixelFormats[Format].Get3DTextureSizeInBytes() instead.
 * 
 * @param SizeX		Number of horizontal texels (for the base mip-level)
 * @param SizeY		Number of vertical texels (for the base mip-level)
 * @param SizeY		Number of depth texels (for the base mip-level)
 * @param Format	Texture format
 * @param MipCount	Number of mip-levels (including the base mip-level)
 */
RENDERCORE_API SIZE_T CalcTextureSize3D( uint32 SizeX, uint32 SizeY, uint32 SizeZ, EPixelFormat Format, uint32 MipCount );

/**
 * Copies the data for a 2D texture between two buffers with potentially different strides.
 * @param Source       - The source buffer
 * @param Dest         - The destination buffer.
 * @param SizeY        - The height of the texture data to copy in pixels.
 * @param Format       - The format of the texture being copied.
 * @param SourceStride - The stride of the source buffer.
 * @param DestStride   - The stride of the destination buffer.
 */
RENDERCORE_API void CopyTextureData2D(const void* Source,void* Dest,uint32 SizeY,EPixelFormat Format,uint32 SourceStride,uint32 DestStride);

/**
 *  Returns the valid channels for this pixel format
 * 
 * @return e.g. EPixelFormatChannelFlags::R for PF_R8
 */
RENDERCORE_API EPixelFormatChannelFlags GetPixelFormatValidChannels(EPixelFormat InPixelFormat);


/**
 * Convert from ECubeFace to text string
 * @param Face - ECubeFace type to convert
 * @return text string for cube face enum value
 */
RENDERCORE_API const TCHAR* GetCubeFaceName(ECubeFace Face);

/**
 * Convert from text string to ECubeFace 
 * @param Name e.g. RandomNamePosX
 * @return CubeFace_MAX if not recognized
 */
RENDERCORE_API ECubeFace GetCubeFaceFromName(const FString& Name);

RENDERCORE_API FVertexDeclarationRHIRef& GetVertexDeclarationFVector4();

RENDERCORE_API FVertexDeclarationRHIRef& GetVertexDeclarationFVector3();

RENDERCORE_API FVertexDeclarationRHIRef& GetVertexDeclarationFVector2();

/** True if HDR is enabled for the mobile renderer. */
inline bool IsMobileHDR()
{
	return FReadOnlyCVARCache::MobileHDR();
}

inline bool IsMobileDeferredShadingEnabled(const FStaticShaderPlatform Platform)
{
	return FReadOnlyCVARCache::MobileDeferredShading(Platform) && IsMobileHDR();
}

inline bool MobileForwardEnableLocalLights(const FStaticShaderPlatform Platform)
{
	return FReadOnlyCVARCache::MobileForwardLocalLights(Platform) > 0;
}

inline bool MobileForwardEnableParticleLights(const FStaticShaderPlatform Platform)
{
	return MobileForwardEnableLocalLights(Platform) && FReadOnlyCVARCache::MobileForwardParticleLights(Platform);
}

RENDERCORE_API bool PlatformGPUSceneUsesUniformBufferView(const FStaticShaderPlatform Platform);

RENDERCORE_API bool MobileRequiresSceneDepthAux(const FStaticShaderPlatform Platform);

RENDERCORE_API bool MobileAllowFramebufferFetch(const FStaticShaderPlatform Platform);

RENDERCORE_API bool SupportsTextureCubeArray(ERHIFeatureLevel::Type FeatureLevel);

RENDERCORE_API bool MaskedInEarlyPass(const FStaticShaderPlatform Platform);

RENDERCORE_API bool AllowPixelDepthOffset(const FStaticShaderPlatform Platform);

RENDERCORE_API bool AllowPerPixelShadingModels(const FStaticShaderPlatform Platform);

RENDERCORE_API uint32 GetPlatformShadingModelsMask(const FStaticShaderPlatform Platform);

/**
 * Whether Platform is a web shader platform (IsWebGPUShaderPlatform) cooked with r.Shaders.WebReducedGlobalShaders 1: its
 * global shaders leave out the permutations and passes that option lists, and the renderer never selects them there.
 * Always false on every other shader platform, whatever the option says.
 */
RENDERCORE_API bool IsWebReducedGlobalShaderPlatform(const FStaticShaderPlatform Platform);

/** IsWebReducedGlobalShaderPlatform on the web mobile (ES3.1) shader platform only. */
RENDERCORE_API bool IsWebMobileReducedGlobalShaderPlatform(const FStaticShaderPlatform Platform);

/**
 * Whether the reduced web set (IsWebReducedGlobalShaderPlatform) leaves out the screen-space AO shaders on Platform, and the renderer
 * its AO passes. The mobile tier keeps them where mobile AO is on (IsMobileAmbientOcclusionEnabled, or mobile deferred shading with
 * the full depth before its lighting); the desktop tier never does.
 */
RENDERCORE_API bool IsAmbientOcclusionLeftOutOfWebReducedSet(const FStaticShaderPlatform Platform);

/**
 * Whether the mobile tier of the reduced web set leaves out the HZB on Platform. It keeps it for its users there, mobile AO and
 * mobile SSR (AreMobileScreenSpaceReflectionsEnabled, or mobile deferred shading with the full depth before its lighting).
 */
RENDERCORE_API bool IsMobileHZBLeftOutOfWebReducedSet(const FStaticShaderPlatform Platform);

/** Whether the reduced web set leaves out local fog volumes on Platform: the project does not support them there (r.SupportLocalFogVolumes). */
RENDERCORE_API bool AreLocalFogVolumesLeftOutOfWebReducedSet(const FStaticShaderPlatform Platform);

/**
 * Cross-platform opt-in disabled shader feature bitmask (controlled by r.Shaders.DisabledFeatureMask, default 0).
 * Nonzero bits prune feature-exclusive shaders across all shader platforms (Desktop SM5/SM6, Mobile, Web) during
 * cooking and runtime without altering stock/Editor defaults or DDC keys when zero.
 */
namespace UE::ShaderFeatureMask
{
	inline constexpr uint32 None                 = 0u;
	inline constexpr uint32 LensFlare            = 1u << 0;
	inline constexpr uint32 MotionBlur           = 1u << 1;
	inline constexpr uint32 DepthOfField         = 1u << 2;
	inline constexpr uint32 VolumetricClouds     = 1u << 3;
	inline constexpr uint32 VolumetricFog        = 1u << 4;
	inline constexpr uint32 SkyAtmosphere        = 1u << 5;
	inline constexpr uint32 PlanarReflections    = 1u << 6;
	inline constexpr uint32 SSR                  = 1u << 7;
	inline constexpr uint32 Landscape            = 1u << 8;

	/** Mask of all implemented shader feature bits (bits 0-8). Unimplemented bits are ignored so they never pollute DDC keys. */
	inline constexpr uint32 AllSupported         = LensFlare | MotionBlur | DepthOfField | VolumetricClouds | VolumetricFog | SkyAtmosphere | PlanarReflections | SSR | Landscape;

	/** Subset of bits that affect material or vertex-factory shader permutation compilation. */
	inline constexpr uint32 MaterialAffectingMask = VolumetricClouds | VolumetricFog | Landscape;

	/** Scopes the active cook target's IniPlatformName on the current thread so cross-platform cooks (e.g. Linux Vulkan) resolve r.Shaders.DisabledFeatureMask against the true target INI instead of ShaderPlatformToPlatformName(). */
	struct RENDERCORE_API FScopedTargetIniPlatformName
	{
		explicit FScopedTargetIniPlatformName(FName InIniPlatformName);
		~FScopedTargetIniPlatformName();
		FScopedTargetIniPlatformName(const FScopedTargetIniPlatformName&) = delete;
		FScopedTargetIniPlatformName& operator=(const FScopedTargetIniPlatformName&) = delete;
	private:
		FName PreviousIniPlatformName;
	};
}

/** Returns the per-platform r.Shaders.DisabledFeatureMask bitmask (0 when unset, masked to UE::ShaderFeatureMask::AllSupported). */
RENDERCORE_API uint32 GetTargetDisabledShaderFeatureMask(const FStaticShaderPlatform Platform);

/** Returns r.Shaders.DisabledFeatureMask resolved directly against IniPlatformName (e.g. TargetPlatform->IniPlatformName()). */
RENDERCORE_API uint32 GetTargetDisabledShaderFeatureMask(FName IniPlatformName);

/** Returns true if any bit in FeatureMaskBit is disabled for Platform via r.Shaders.DisabledFeatureMask. */
RENDERCORE_API bool IsShaderFeatureDisabledForTarget(const FStaticShaderPlatform Platform, uint32 FeatureMaskBit);

/**
 * Whether the distance-field material nodes (DistanceToNearestSurface, DistanceFieldGradient, DistanceFieldApproxAO) take the
 * web fallback on Platform instead of failing the material: a web shader platform without distance fields (the web's mobile
 * forward and mobile deferred tiers; the desktop web tier has them and compiles the real lookups), and the editor's previews of
 * those tiers (Preview Platform), so these nodes read in a preview as they do on the tier. The nodes then read the values below in
 * both material translators. False on every other shader platform.
 */
RENDERCORE_API bool UsesWebDistanceFieldFallback(const FStaticShaderPlatform Platform);

/** The distance-field nodes' values where UsesWebDistanceFieldFallback holds: far from every surface, the no-distance-field
 *  gradient of GlobalDistanceFieldShared.ush (never an exact zero vector, so normalizing it is safe) and unoccluded. Both material
 *  translators' version keys append these values, so changing one re-keys the materials of those platforms */
namespace WebDistanceFieldFallback
{
	inline constexpr float DistanceToNearestSurface = 1.0e6f;
	inline constexpr float GradientX = 0.0f, GradientY = 0.0f, GradientZ = 0.001f;
	inline constexpr float ApproxAO = 1.0f;
}

/** Returns whether AO is enabled. Only valid for a mobile forward shading. */
RENDERCORE_API bool IsMobileAmbientOcclusionEnabled(const FStaticShaderPlatform Platform);

RENDERCORE_API bool AreMobileScreenSpaceReflectionsEnabled(const FStaticShaderPlatform Platform);

RENDERCORE_API bool IsMobileDistanceFieldEnabled(const FStaticShaderPlatform Platform);

RENDERCORE_API bool IsMobileMovableSpotlightShadowsEnabled(const FStaticShaderPlatform Platform);

RENDERCORE_API bool IsMobileCapsuleShadowsEnabled(const FStaticShaderPlatform Platform);

RENDERCORE_API bool IsMobileCapsuleDirectShadowsEnabled(const FStaticShaderPlatform Platform);

RENDERCORE_API bool MobileForwardEnableClusteredReflections(const FStaticShaderPlatform Platform);

enum class EMobileLocalLightShadowMethod : uint8
{
	/** Movable spot and point light shadows are not enabled on the platform */
	None,
	/** The shadow map is filtered in the local light shader. Deferred shading that always runs lighting in its own pass */
	Inline,
	/** Shadows are projected into the screen space shadow mask before lighting. Forward shading, and deferred shading that can run in a single pass */
	ShadowMask,
};

RENDERCORE_API EMobileLocalLightShadowMethod GetMobileLocalLightShadowMethod(const FStaticShaderPlatform Platform);

RENDERCORE_API bool MobileUsesShadowMaskTexture(const FStaticShaderPlatform Platform);

RENDERCORE_API bool MobileUsesExtendedGBuffer(const FStaticShaderPlatform Platform);

RENDERCORE_API bool MobileUsesGBufferCustomData(const FStaticShaderPlatform Platform);

/**
 * Whether mobile deferred shading marks DefaultLit with the other lit shading models' stencil class (SetMobileBasePassDepthState:
 * the base pass and the depth and velocity prepasses) and draws each directional and local light, and the reflection and sky
 * lighting, once over that class with the shading model support permutation (the light passes and their PSO precache
 * collectors), when Platform renders mobile deferred: r.Mobile.DeferredLighting.SingleShadingModelPass is on for Platform and
 * its GBuffer has custom data. False
 * without custom data, where every lit pixel is already in the DefaultLit class and lit by one pass. Only mobile deferred code
 * reads it; on other platforms its value has no meaning. Simple (particle) lights follow the directional light under clustered
 * deferred shading and are otherwise unchanged.
 */
RENDERCORE_API bool MobileDeferredLightingUsesSingleShadingModelPass(const FStaticShaderPlatform Platform);

RENDERCORE_API bool MobileBasePassAlwaysUsesCSM(const FStaticShaderPlatform Platform);

RENDERCORE_API bool MobileUsesFullDepthPrepass(const FStaticShaderPlatform Platform);

RENDERCORE_API bool ShouldForceFullDepthPass(const FStaticShaderPlatform Platform);

RENDERCORE_API bool SupportsGen4TAA(const FStaticShaderPlatform Platform);

RENDERCORE_API bool SupportsTSR(const FStaticShaderPlatform Platform);

/** Whether mobile TSR (r.Mobile.AntiAliasing=4) can run on this platform, which needs Gen4 TAA */
RENDERCORE_API bool SupportsMobileTSR(const FStaticShaderPlatform Platform);

/** Whether AAM_TSR can run on this platform, as desktop or mobile TSR */
RENDERCORE_API bool SupportsAnyTSR(const FStaticShaderPlatform Platform);

RENDERCORE_API bool PlatformSupportsVelocityRendering(const FStaticShaderPlatform Platform);

RENDERCORE_API bool IsUsingDBuffers(const FStaticShaderPlatform Platform);

/** Returns if ForwardShading is enabled. Only valid for the current platform (otherwise call ITargetPlatform::UsesForwardShading()). */
RENDERCORE_API bool IsForwardShadingEnabled(const FStaticShaderPlatform Platform);

/** Return true if all forward shaded material should blend the interpolated sky boxes for higher quality. */
RENDERCORE_API bool ForwardShadingForcesSkyLightCubemapBlending(const FStaticShaderPlatform Platform);

/** Return true the sky light capture can affect the height fog. */
RENDERCORE_API bool SupportsSkyLightCaptureAffectsHeightFogInScattering(const FStaticShaderPlatform Platform);

/** Returns if the GBuffer is used. Only valid for the current platform. */
RENDERCORE_API bool IsUsingGBuffers(const FStaticShaderPlatform Platform);

/** Returns whether the base pass should output to the velocity buffer is enabled for a given shader platform */
RENDERCORE_API bool IsUsingBasePassVelocity(const FStaticShaderPlatform Platform);

/** Returns whether the base pass should use selective outputs for a given shader platform */
RENDERCORE_API bool IsUsingSelectiveBasePassOutputs(const FStaticShaderPlatform Platform);

/** Returns whether distance fields are enabled for a given shader platform */
RENDERCORE_API bool IsUsingDistanceFields(const FStaticShaderPlatform Platform);

/** Returns if water should render distance field shadow a second time for the water surface. This is for a platofrm so can be used at cook time. */
RENDERCORE_API bool IsWaterDistanceFieldShadowEnabled(const FStaticShaderPlatform Platform);

/** Returns if water needs a separate main directional light texture. This is for a platofrm so can be used at cook time or at runtime. */
RENDERCORE_API bool IsWaterSeparateMainDirLightEnabled(const FStaticShaderPlatform Platform);

/** Returns if Mobile Distance Field AO Enabled. */
RENDERCORE_API bool IsMobileDistanceFieldAOEnabled(const FStaticShaderPlatform Platform);

/** Returns if Stencil For LOD Dither is Enabled for this ShaderPlatform. */
RENDERCORE_API bool IsStencilForLODDitherEnabled(const FStaticShaderPlatform Platform);

/** Returns shading path node material override. Returns -1 if no override. */
RENDERCORE_API int32 GetMaterialShadingPathNodeOverride(const FStaticShaderPlatform Platform);

/** Returns whether to simulate mobile for low material quality. */
RENDERCORE_API bool GetMaterialSimulateMobileForLowQuality();

UE_DEPRECATED(5.9, "This function is deprecated and will be removed")
RENDERCORE_API bool UseGPUScene(const FStaticShaderPlatform Platform, const FStaticFeatureLevel FeatureLevel);

UE_DEPRECATED(5.9, "This function is deprecated and will be removed")
RENDERCORE_API bool UseGPUScene(const FStaticShaderPlatform Platform);

RENDERCORE_API bool ForceSimpleSkyDiffuse(const FStaticShaderPlatform Platform);

RENDERCORE_API bool VelocityEncodeDepth(const FStaticShaderPlatform Platform);

RENDERCORE_API bool VelocityEncodeHasPixelAnimation(const FStaticShaderPlatform Platform);

RENDERCORE_API bool VelocitySupportsTemporalResponsiveness(const FStaticShaderPlatform Platform);

RENDERCORE_API bool VelocitySupportsPixelShaderMotionVectorWorldOffset(const FStaticShaderPlatform Platform);

RENDERCORE_API bool PlatformSupportsOpenXRMotionVectors(const FStaticShaderPlatform Platform);

RENDERCORE_API bool VelocityIncludeStationaryPrimitives(const FStaticShaderPlatform Platform);

RENDERCORE_API bool PlatformSupportsSeparatedSubsurfaceDiffuse(const FStaticShaderPlatform Platform);

/** Unit cube vertex buffer (VertexDeclarationFVector4) */
RENDERCORE_API FBufferRHIRef& GetUnitCubeVertexBuffer();

/** Unit cube index buffer */
RENDERCORE_API FBufferRHIRef& GetUnitCubeIndexBuffer();

/** Unit cube AABB vertex buffer (useful to create procedural raytracing geometry) */
RENDERCORE_API FBufferRHIRef& GetUnitCubeAABBVertexBuffer();

/**
* Takes the requested buffer size and quantizes it to an appropriate size for the rest of the
* rendering pipeline. Currently ensures that sizes are multiples of 4 so that they can safely
* be halved in size several times.
*/
RENDERCORE_API void QuantizeSceneBufferSize(const FIntPoint& InBufferSize, FIntPoint& OutBufferSize, const uint32 SuggestedDivisor = 0);

/**
* Checks if virtual texturing enabled and supported
*/
#if defined(UE_COMPILE_VIRTUAL_TEXTURING) && !UE_COMPILE_VIRTUAL_TEXTURING /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_TEXTURING */
FORCEINLINE bool UseVirtualTexturing(const FStaticShaderPlatform InShaderPlatform) { return false; }
#else
RENDERCORE_API bool UseVirtualTexturing(const FStaticShaderPlatform InShaderPlatform);
#endif
#if defined(UE_COMPILE_VIRTUAL_TEXTURING) && !UE_COMPILE_VIRTUAL_TEXTURING /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_TEXTURING */
FORCEINLINE bool UseVirtualTexturing(const ITargetPlatformSettings* InTargetPlatform) { return false; }
#else
RENDERCORE_API bool UseVirtualTexturing(const ITargetPlatformSettings* InTargetPlatform);
#endif
#if defined(UE_COMPILE_VIRTUAL_TEXTURING) && !UE_COMPILE_VIRTUAL_TEXTURING /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_TEXTURING */
FORCEINLINE bool UseVirtualTexturing(const FStaticShaderPlatform InShaderPlatform, const ITargetPlatformSettings* InTargetPlatform) { return false; }
#else
RENDERCORE_API bool UseVirtualTexturing(const FStaticShaderPlatform InShaderPlatform, const ITargetPlatformSettings* InTargetPlatform);
#endif

RENDERCORE_API bool NaniteUsesVisBufferAtomics32(EShaderPlatform Platform);
RENDERCORE_API bool NaniteAtomicsSupported(EShaderPlatform Platform);
RENDERCORE_API bool NaniteAtomicsSupported();
RENDERCORE_API bool NaniteWorkGraphMaterialsSupported();
RENDERCORE_API bool NaniteMeshShadersSupported(EShaderPlatform Platform);
RENDERCORE_API bool NaniteSplineMeshesSupported();
RENDERCORE_API bool NaniteSkinnedMeshesSupported();
RENDERCORE_API bool NaniteTranslucencySupported();
RENDERCORE_API bool NaniteAssembliesSupported();
RENDERCORE_API bool NaniteVoxelsSupported();
RENDERCORE_API bool NaniteCurvesSupported();

RENDERCORE_API bool UseNaniteBindlessShading(EShaderPlatform Platform);
RENDERCORE_API bool UseNaniteBindlessRasterization(EShaderPlatform Platform);

RENDERCORE_API bool UseNaniteFastTileClear();
RENDERCORE_API bool UseNaniteTessellation();

#if defined(UE_COMPILE_NANITE) && !UE_COMPILE_NANITE /* UE_OPTIN_INLINE:UE_COMPILE_NANITE */
FORCEINLINE bool DoesPlatformSupportNanite(EShaderPlatform Platform, bool bCheckForProjectSetting = true) { return false; }
#else
RENDERCORE_API bool DoesPlatformSupportNanite(EShaderPlatform Platform, bool bCheckForProjectSetting = true);
#endif
#if defined(UE_COMPILE_NANITE) && !UE_COMPILE_NANITE /* UE_OPTIN_INLINE:UE_COMPILE_NANITE */
FORCEINLINE bool DoesRuntimeSupportNanite(EShaderPlatform ShaderPlatform, bool bCheckForAtomicSupport, bool bCheckForProjectSetting) { return false; }
#else
RENDERCORE_API bool DoesRuntimeSupportNanite(EShaderPlatform ShaderPlatform, bool bCheckForAtomicSupport, bool bCheckForProjectSetting);
#endif
#if defined(UE_COMPILE_NANITE) && !UE_COMPILE_NANITE /* UE_OPTIN_INLINE:UE_COMPILE_NANITE */
FORCEINLINE bool DoesTargetPlatformSupportNanite(const ITargetPlatform* TargetPlatform) { return false; }
#else
RENDERCORE_API bool DoesTargetPlatformSupportNanite(const ITargetPlatform* TargetPlatform);
#endif
RENDERCORE_API bool DoesMaterialQualitySupportNanite(EShaderPlatform ShaderPlatform, int32 MaterialQualityLevel);

/**
 * Returns true if Nanite rendering should be used for the given shader platform.
 */
#if defined(UE_COMPILE_NANITE) && !UE_COMPILE_NANITE /* UE_OPTIN_INLINE:UE_COMPILE_NANITE */
FORCEINLINE bool UseNanite(EShaderPlatform ShaderPlatform, bool bCheckForAtomicSupport = true, bool bCheckForProjectSetting = true) { return false; }
#else
RENDERCORE_API bool UseNanite(EShaderPlatform ShaderPlatform, bool bCheckForAtomicSupport = true, bool bCheckForProjectSetting = true);
#endif

/**
* Returns true if Nanite Fallback Meshes are enabled for the given shader platform.
*/
RENDERCORE_API bool AreNaniteFallbackMeshesEnabledForPlatform(const FStaticShaderPlatform Platform);

/**
* Returns true if classic (non-virtual) shadow map techniques are supported on the given shader platform.
*/
RENDERCORE_API bool DoesPlatformSupportClassicShadowMaps(EShaderPlatform Platform);

/**
 * Returns true if Virtual Shadow Maps should be used for the given shader platform.
 * Note: Virtual Shadow Maps require Nanite support.
 */
#if defined(UE_COMPILE_VIRTUAL_SHADOW_MAPS) && !UE_COMPILE_VIRTUAL_SHADOW_MAPS /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_SHADOW_MAPS */
FORCEINLINE bool UseVirtualShadowMaps(EShaderPlatform ShaderPlatform) { return false; }
#else
RENDERCORE_API bool UseVirtualShadowMaps(EShaderPlatform ShaderPlatform);
#endif

/**
 * Returns true if Virtual Shadow Maps should be used for the given shader platform.
 * Note: Virtual Shadow Maps require Nanite support.
 */
#if defined(UE_COMPILE_VIRTUAL_SHADOW_MAPS) && !UE_COMPILE_VIRTUAL_SHADOW_MAPS /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_SHADOW_MAPS */
FORCEINLINE bool UseVirtualShadowMaps(EShaderPlatform ShaderPlatform, const FStaticFeatureLevel FeatureLevel) { return false; }
#else
RENDERCORE_API bool UseVirtualShadowMaps(EShaderPlatform ShaderPlatform, const FStaticFeatureLevel FeatureLevel);
#endif

/**
* Returns true if Virtual Shadow Mapsare supported for the given shader platform.
* Note: Virtual Shadow Maps require Nanite platform support.
*/
#if defined(UE_COMPILE_VIRTUAL_SHADOW_MAPS) && !UE_COMPILE_VIRTUAL_SHADOW_MAPS /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_SHADOW_MAPS */
FORCEINLINE bool DoesPlatformSupportVirtualShadowMaps(EShaderPlatform Platform) { return false; }
#else
RENDERCORE_API bool DoesPlatformSupportVirtualShadowMaps(EShaderPlatform Platform);
#endif

/**
* Returns true if non-Nanite virtual shadow maps are enabled by CVar r.Shadow.Virtual.NonNanite.ProjectEnabled
* and the runtime supports Nanite/virtual shadow maps.
*/
#if defined(UE_COMPILE_VIRTUAL_SHADOW_MAPS) && !UE_COMPILE_VIRTUAL_SHADOW_MAPS /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_SHADOW_MAPS */
FORCEINLINE bool DoesPlatformSupportNonNaniteVirtualShadowMaps(EShaderPlatform ShaderPlatform) { return false; }
#else
RENDERCORE_API bool DoesPlatformSupportNonNaniteVirtualShadowMaps(EShaderPlatform ShaderPlatform);
#endif

/**
* Similar to DoesPlatformSupportNonNaniteVirtualShadowMaps, but checks if nanite and virtual shadow maps are enabled (at runtime).
*/
#if defined(UE_COMPILE_VIRTUAL_SHADOW_MAPS) && !UE_COMPILE_VIRTUAL_SHADOW_MAPS /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_SHADOW_MAPS */
FORCEINLINE bool UseNonNaniteVirtualShadowMaps(EShaderPlatform ShaderPlatform, FStaticFeatureLevel FeatureLevel) { return false; }
#else
RENDERCORE_API bool UseNonNaniteVirtualShadowMaps(EShaderPlatform ShaderPlatform, FStaticFeatureLevel FeatureLevel);
#endif

/** Returns if water should evaluate virtual shadow maps a second time for the water surface. This is for a platform so can be used at cook time. */
RENDERCORE_API bool IsWaterVirtualShadowMapFilteringEnabled(const FStaticShaderPlatform Platform);

/*
 * Detect (at runtime) if the runtime supports heterogeneous volumes.
 */
#if defined(UE_COMPILE_HETEROGENEOUS_VOLUMES) && !UE_COMPILE_HETEROGENEOUS_VOLUMES /* UE_OPTIN_INLINE:UE_COMPILE_HETEROGENEOUS_VOLUMES */
FORCEINLINE bool DoesRuntimeSupportHeterogeneousVolumes(EShaderPlatform Platform) { return false; }
#else
RENDERCORE_API bool DoesRuntimeSupportHeterogeneousVolumes(EShaderPlatform Platform);
#endif

/**
 * Returns true if Heterogeneous Volumes should be used for the given shader platform.
 */
#if defined(UE_COMPILE_HETEROGENEOUS_VOLUMES) && !UE_COMPILE_HETEROGENEOUS_VOLUMES /* UE_OPTIN_INLINE:UE_COMPILE_HETEROGENEOUS_VOLUMES */
FORCEINLINE bool DoesPlatformSupportHeterogeneousVolumes(EShaderPlatform Platform) { return false; }
#else
RENDERCORE_API bool DoesPlatformSupportHeterogeneousVolumes(EShaderPlatform Platform);
#endif

/**
 * Returns true if SparseVolumeTextures are supported on the given shader platform.
 */
RENDERCORE_API bool DoesPlatformSupportSparseVolumeTextures(EShaderPlatform Platform);

/**
 * Returns true if SparseVolumeTextures are supported on the given shader platform and are enabled.
 */
RENDERCORE_API bool UseSparseVolumeTextures(EShaderPlatform Platform);

/**
*	(Non-runtime) Checks if the depth prepass for single layer water is enabled. This also depends on virtual shadow maps to be supported on the platform.
*/
RENDERCORE_API bool IsSingleLayerWaterDepthPrepassEnabled(const FStaticShaderPlatform Platform, FStaticFeatureLevel FeatureLevel);

/**
*	(Runtime) Whether platform uses translucent fallback for SLW rendering.
*/
RENDERCORE_API bool IsUsingSingleLayerWaterFallback(FStaticShaderPlatform Platform);

/**
*	Checks if virtual texturing lightmap enabled and supported
*/
#if defined(UE_COMPILE_VIRTUAL_TEXTURING) && !UE_COMPILE_VIRTUAL_TEXTURING /* UE_OPTIN_INLINE:UE_COMPILE_VIRTUAL_TEXTURING */
FORCEINLINE bool UseVirtualTextureLightmap(const FStaticShaderPlatform Platform, const ITargetPlatformSettings* TargetPlatform = nullptr) { return false; }
#else
RENDERCORE_API bool UseVirtualTextureLightmap(const FStaticShaderPlatform Platform, const ITargetPlatformSettings* TargetPlatform = nullptr);
#endif

/**
*	Checks if platform uses a Nanite landscape mesh
*/
RENDERCORE_API bool UseNaniteLandscapeMesh(EShaderPlatform ShaderPlatform);

/**
 *  Checks if the non-pipeline shaders will not be compild and ones from FShaderPipeline used instead.
 */
RENDERCORE_API bool ExcludeNonPipelinedShaderTypes(EShaderPlatform ShaderPlatform);

/**
 *  Returns true if Hair Complex Transmittance is enabled for all hair surfaces/pixels
 */
RENDERCORE_API bool IsHairComplexTransmittanceEnabled(EShaderPlatform Platform);

/**
 *  Checks if shader pipelines is enable for a specific platform.
 */
RENDERCORE_API bool UseShaderPipelines(EShaderPlatform ShaderPlatform);

/**
 *  Checks if we can strip unused interpolators for a specific platform.
 */
RENDERCORE_API bool UseRemoveUnsedInterpolators(EShaderPlatform ShaderPlatform);

/**
 *   Checks if inline skinning shaders are enabled for the platform (via r.SkinCache.CompileShaders)
 */
RENDERCORE_API bool AreInlineSkinningShadersEnabled(EShaderPlatform Platform);

/**
 *   Checks if skin cache shaders are enabled for the platform (via r.SkinCache.CompileShaders)
 */
RENDERCORE_API bool AreSkinCacheShadersEnabled(EShaderPlatform Platform);

/**
 * Checks if skin cache shaders are allowed for the platform (via r.SkinCache.Allow)
 */
RENDERCORE_API bool IsGPUSkinCacheAllowed(EShaderPlatform Platform);

/**
 * Can the skin cache be used (ie shaders added, etc)
 */
RENDERCORE_API bool IsGPUSkinCacheAvailable(EShaderPlatform Platform);

/**
 * Checks if mesh deformers can be used for a specific platform.
 */
RENDERCORE_API bool AreMeshDeformersAvailable(EShaderPlatform Platform);

/**
 * Does the platform support GPUSkinPassthrough permutations.
 * This knowledge can be used to indicate if we need to create SRV for index/vertex buffers.
 */
RENDERCORE_API bool IsGPUSkinPassThroughSupported(EShaderPlatform Platform);

/**
 * Returns true if we need to create SRVs for all index/vertex buffers.
 * This has a memory overhead for the RHI objects so we only return true if the platform or project settings require this.
 */
RENDERCORE_API bool AreBufferSRVsAlwaysCreatedByDefault(EShaderPlatform ShaderPlatform);

/*
 * Detect (at runtime) if the runtime supports rendering one-pass point light shadows (i.e., cube maps)
 */
RENDERCORE_API bool DoesRuntimeSupportOnePassPointLightShadows(EShaderPlatform Platform);

/** Detect (at runtime) if the runtime supports rendering point light shadow maps, in one pass or face by face */
RENDERCORE_API bool DoesRuntimeSupportPointLightShadows(EShaderPlatform Platform);

/**
 * Read-only switch to check if translucency per object shadows are enabled.
 */
RENDERCORE_API bool AllowTranslucencyPerObjectShadows(const FStaticShaderPlatform Platform);

/**
* Read-only switch to check if compiling explicit 128BitRT BasePass Pixel Shaders is allowed
* They are infrequently necessary, and can save 50k shaders / 15 MiB / platform on large projects
* Check bRequiresExplicit128bitRT in a platform's DataDrivenPlatformInfo.ini to see if that platform requires explicit 128Bit shaders
*/
RENDERCORE_API bool Allow128BitBasePassPSCompilation(const FStaticShaderPlatform Platform);

/**Note, this should only be used when a platform requires special shader compilation for 32 bit pixel format render targets.
Does not replace pixel format associations across the board**/

RENDERCORE_API bool PlatformRequires128bitRT(EPixelFormat PixelFormat);

RENDERCORE_API bool IsRayTracingEnabledForProject(EShaderPlatform ShaderPlatform);
RENDERCORE_API bool ShouldCompileRayTracingShadersForProject(EShaderPlatform ShaderPlatform, bool bSupportsSimplifiedMaterial = false);
RENDERCORE_API bool ShouldCompileRayTracingCallableShadersForProject(EShaderPlatform ShaderPlatform);

// Whether ShaderPlatform uses the SimplifiedMaterial ray tracing mode, which selects the ray tracing material payload layout and the
// material features compiled into the hit shaders. Always false when no ray tracing pipeline shaders are compiled for ShaderPlatform.
RENDERCORE_API bool IsRayTracingSimplifiedMaterialPlatform(EShaderPlatform ShaderPlatform);

#if WITH_EDITOR
// Applies a changed r.RayTracing.SimplifiedMaterialOverride to GMaxRHIShaderPlatform. The override is ignored by commandlets, so a cook
// running in the editor process compiles for the cooked platform's RayTracingMode. Returns true when its ray tracing mode changed, with
// rendering flushed; the caller then has to recompile every ray tracing shader before rendering again, as the material payload changed with it.
RENDERCORE_API bool ApplyRayTracingSimplifiedMaterialOverride();
#endif

// Returns `true` when running on RT-capable machine, RT support is enabled for the project and by game graphics options and RT is enabled with r.Raytracing.Enable
// This function may only be called at runtime, never during cooking.
extern RENDERCORE_API bool IsRayTracingEnabled();

// Returns 'true' when running on RT-capable machine, RT support is enabled for the project and by game graphics options and ShaderPlatform supports RT and RT is enabled with r.Raytracing.Enable
// This function may only be called at runtime, never during cooking.
RENDERCORE_API bool IsRayTracingEnabled(EShaderPlatform ShaderPlatform);

// Whether ray tracing shaders (RayGen/hit/miss) can be used at runtime for ShaderPlatform.
// This function may only be called at runtime, never during cooking.
RENDERCORE_API bool CanUseRayTracingShaders(EShaderPlatform ShaderPlatform, bool bSupportsSimplifiedMaterial = false);

// Whether inline ray tracing can be used at runtime for ShaderPlatform.
// This function may only be called at runtime, never during cooking.
RENDERCORE_API bool CanUseInlineRayTracing(EShaderPlatform ShaderPlatform);

// Returns 'true' when running on RT-capable machine, RT support is enabled for the project and by game graphics options
// This function may only be called at runtime, never during cooking.
extern RENDERCORE_API bool IsRayTracingAllowed();

// Returns 'true' when opacity micromaps may be built and referenced by ray tracing pipelines.
// Requires device support, and can be disabled per-project with r.RayTracing.OpacityMicromaps.ProjectEnabled.
// This function may only be called at runtime, never during cooking.
extern RENDERCORE_API bool AreOpacityMicromapsEnabled();

// Returns the ray tracing mode if ray tracing is allowed.
// This function may only be called at runtime, never during cooking.
extern RENDERCORE_API ERayTracingMode GetRayTracingMode();

// Returns 'true' when using TLAS references to determine ray tracing geometry residency
// In which case the runtime should track which ray tracing geometries are referenced in the TLAS
RENDERCORE_API bool IsRayTracingUsingReferenceBasedResidency();

UE_DEPRECATED(5.9, "Ray tracing on-demand is always supported. Remove the call (it always returns true).")
inline bool IsRayTracingEnableOnDemandSupported()
{
	return true;
}

RENDERCORE_API bool ShouldGenerateRayTracingProxiesByDefault();

// Returns 'true' when static lighting is enabled for the project
inline bool IsStaticLightingAllowed()
{
	return FReadOnlyCVARCache::AllowStaticLighting();
}

// Returns 'true' when first person primitives are tagged in the GBuffer.
RENDERCORE_API bool HasFirstPersonGBufferBit(EShaderPlatform ShaderPlatform);

RENDERCORE_API bool DoesProjectSupportLumenGI(EShaderPlatform Platform);

RENDERCORE_API bool DoesProjectSupportAVBOIT(EShaderPlatform Platform);

extern RENDERCORE_API bool DoesPlatformSupportLumenGI(EShaderPlatform Platform, bool bSkipProjectCheck = false);
extern RENDERCORE_API bool DoesProjectSupportLumenRayTracedTranslucentRefraction();

RENDERCORE_API bool ShouldCompileMegaLightsShaders(EShaderPlatform ShaderPlatform);

RENDERCORE_API bool DoesProjectSupportExpFogMatchesVolumetricFog();

/** Whether or not the platform supports the scene spline texture for spline meshes */
RENDERCORE_API bool UseSplineMeshSceneResources(const FStaticShaderPlatform Platform);

RENDERCORE_API bool RenderRectLightsAsSpotLights(const FStaticFeatureLevel FeatureLevel);

namespace Substrate
{
#if defined(UE_COMPILE_SUBSTRATE) && !UE_COMPILE_SUBSTRATE /* UE_OPTIN_INLINE:UE_COMPILE_SUBSTRATE */
	FORCEINLINE bool IsSubstrateEnabled() { return false; }
#else
	RENDERCORE_API bool IsSubstrateEnabled();
#endif
	RENDERCORE_API bool IsSubstrateBlendableGBufferEnabled(EShaderPlatform InPlatform);
	RENDERCORE_API bool IsStochasticLightingEnabled(EShaderPlatform InPlatform);
	RENDERCORE_API bool IsRoughDiffuseEnabled();
	RENDERCORE_API bool IsRoughDiffuseEnabled(EShaderPlatform InPlatform);
	UE_DEPRECATED(5.7, "Please use IsGlintEnabled(EShaderPlatform InPlatform)")
	RENDERCORE_API bool IsGlintEnabled();
	RENDERCORE_API bool IsGlintEnabled(EShaderPlatform InPlatform);
	RENDERCORE_API uint32 GlintLUTIndex();
	RENDERCORE_API float GlintLevelBias();
	RENDERCORE_API float GlintLevelMin();
	RENDERCORE_API bool IsToonProfileEnabled();
	RENDERCORE_API bool IsSpecularProfileEnabled();
	RENDERCORE_API bool IsSpecularProfileEnabled(EShaderPlatform InPlatform);
	RENDERCORE_API bool IsDBufferPassEnabled(EShaderPlatform InPlatform);
	RENDERCORE_API bool IsOpaqueRoughRefractionEnabled(EShaderPlatform InPlatform);
	UE_DEPRECATED(5.7, "Please use IsAdvancedVisualizationEnabled(EShaderPlatform InPlatform)")
	RENDERCORE_API bool IsAdvancedVisualizationEnabled();
	RENDERCORE_API bool IsAdvancedVisualizationEnabled(EShaderPlatform InPlatform);
	RENDERCORE_API bool IsMaterialLayeringSupportEnabled();

	RENDERCORE_API bool IsHiddenMaterialAssetConversionEnabled();

	RENDERCORE_API bool AreLightingPassesTiled();
	RENDERCORE_API bool UseTileSize16();

	RENDERCORE_API uint32 GetRayTracingMaterialPayloadSizeInBytes(bool bFullySimplifiedMaterial);

	RENDERCORE_API uint32 GetBytePerPixel(EShaderPlatform InPlatform);

	UE_DEPRECATED(5.8, "GetClosurePerPixel(EShaderPlatform InPlatform, uint8 InMaterialQualityLevel)")
	RENDERCORE_API uint32 GetClosurePerPixel(EShaderPlatform InPlatform);

	inline const uint8 IgnoreMaterialQualityLevelsForClosurePerPixel = 255;
	RENDERCORE_API uint32 GetClosurePerPixel(EShaderPlatform InPlatform, uint8 InMaterialQualityLevel);

	RENDERCORE_API uint32 GetNormalQuality();

	UE_DEPRECATED(5.8, "This function is no longer used. It will always return 1.")
	RENDERCORE_API uint32 GetSheenQuality();
	UE_DEPRECATED(5.8, "This function is no longer used. It will always return 1.")
	RENDERCORE_API uint32 GetSheenQuality(EShaderPlatform InPlatform);

	RENDERCORE_API uint32 GetShadingQuality();
	RENDERCORE_API uint32 GetShadingQuality(EShaderPlatform InPlatform);
}

// Light function atlas settings
RENDERCORE_API int32 GetLightFunctionAtlasFormat();
// Light function atlas project settings triggering shader compilation
RENDERCORE_API bool GetSingleLayerWaterUsesLightFunctionAtlas();
RENDERCORE_API bool GetTranslucentUsesLightFunctionAtlas();
RENDERCORE_API bool GetTranslucentUsesLightRectLights();
RENDERCORE_API bool GetTranslucentUsesLightIESProfiles();
RENDERCORE_API bool GetTranslucentUsesShadowedLocalLights();

RENDERCORE_API bool GetHairStrandsUsesTriangleStrips();
RENDERCORE_API uint32 GetHairStrandsLODMode();

// Helper function to calculate Z params for froxel grids
// Used in shaders with ComputeDepthFromZSlice(...)
inline FVector CalculateGridZParams(float NearPlane, float FarPlane, float DepthDistributionScale, int32 GridSizeZ)
{
	// S = distribution scale
	// B, O are solved for given the z distances of the first+last slice, and the # of slices.
	//
	// slice = log2(z*B + O) * S

	// Don't spend lots of resolution right in front of the near plane
	double NearOffset = .095 * 100;
	// Space out the slices so they aren't all clustered at the near plane
	double S = DepthDistributionScale;

	double N = NearPlane + NearOffset;
	double F = FarPlane;

	double O = (F - N * FMath::Exp2(GridSizeZ / S)) / (F - N);
	double B = (1 - O) / N;

	return FVector(B, O, S);
}

// LuminanceMax is the amount of light that will cause the sensor to saturate at EV100.
//  See also https://en.wikipedia.org/wiki/Film_speed and https://en.wikipedia.org/wiki/Exposure_value for more info.
inline float EV100ToLuminance(float LuminanceMax, float EV100)
{
	return LuminanceMax * FMath::Pow(2.0f, EV100);
}

inline float EV100ToLuminance(float EV100)
{
	// LuminanceMax set to 1 for lighting to be unitless (1.0cd/m^2 becomes 1.0 at EV100)
	return EV100ToLuminance(1.0f, EV100);
}

inline float EV100ToLog2(float LuminanceMax, float EV100)
{
	return EV100 + FMath::Log2(LuminanceMax);
}

inline float LuminanceToEV100(float LuminanceMax, float Luminance)
{
	return FMath::Log2(Luminance / LuminanceMax);
}

inline float LuminanceToEV100(float Luminance)
{
	// LuminanceMax set to 1 for lighting to be unitless (1.0cd/m^2 becomes 1.0 at EV100)
	return FMath::Log2(Luminance);
}

inline float Log2ToEV100(float LuminanceMax, float Log2)
{
	return Log2 - FMath::Log2(LuminanceMax);
}

// Whether or not VRS is supported via r.VRS.Support and the current platform's DDPI
RENDERCORE_API bool HardwareVariableRateShadingSupportedByPlatform(EShaderPlatform ShaderPlatform);

/**
 * Returns true if the renderer should use parallel tasks
 */
RENDERCORE_API bool ShouldUseParallelRendererTasks();
