// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// Floor 0 Real Unreal Engine 5.9 RHI/RenderCore benchmark replicating ThreeNativeHQ/threeblood stress scene:
//   4,000 trees (4,000 trunks + 4,000 canopies), 6,000 rocks, 120 houses (240 meshes), 600 props,
//   120 walking 65-bone rigged mannequins (Walk_Loop, unique clip offsets), 4-cascade 2048^2 CSM, 4x MSAA, 1280x720.
// Runs identically via UE 5.9 FRHICommandList on Browser Wasm (WebGPURHI) and Native macOS arm64 (MetalRHI).

#include "CoreMinimal.h"
#include "RequiredProgramMainCPPInclude.h"
#include "DynamicRHI.h"
#include "RHI.h"
#include "RHICommandList.h"
#include "RHIResourceUtils.h"
#include "RHIStaticStates.h"
#include "PipelineStateCache.h"
#include "RenderResource.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Modules/ModuleManager.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Crc.h"
#include "HAL/PlatformTime.h"
#include "Serialization/MemoryWriter.h"

#include "ThreeBloodStressAssets.h"
#include "ThreeBloodStressShaders.h"

#if PLATFORM_WASM
#include <emscripten/emscripten.h>
#include <emscripten/em_js.h>
#include "WebGPURHI.h"
#include "WebGPUShaderCode.h"
#elif PLATFORM_MAC
#include "ShaderCore.h"
#include "MetalShaderResources.h"
#include "HAL/IConsoleManager.h"
#include <sys/resource.h>
#include <pthread/qos.h>

#endif

#include <cmath>
#include <cstdio>
#include <algorithm>
#include <vector>

static_assert(!WITH_ENGINE, "ThreeBloodStressRHI must compile strictly without Engine (Floor 0)");

IMPLEMENT_APPLICATION(ThreeBloodStressRHI, "ThreeBloodStressRHI");

using namespace StressAssets;
using namespace StressShaders;

namespace
{
	// ---- Exact ThreeBlood layout.mjs constants & seeded PRNG ----
	static constexpr float WORLD_HALF = 180.0f;
	static constexpr float TOWN_HALF  = 45.0f;
	static constexpr int32 COUNT_TREES  = 4000;
	static constexpr int32 COUNT_ROCKS  = 6000;
	static constexpr int32 COUNT_HOUSES = 120;
	static constexpr int32 COUNT_PROPS  = 600;
	static constexpr int32 COUNT_CROWD  = 120;

	static constexpr uint32 STATE_TREES  = 2551314124u;
	static constexpr uint32 STATE_ROCKS  = 2193691068u;
	static constexpr uint32 STATE_HOUSES = 4280405364u;
	static constexpr uint32 STATE_PROPS  = 3428539988u;
	static constexpr uint32 STATE_CROWD  = 1380539740u;

	static constexpr float CASCADE_SPLITS[4] = { 16.0f, 48.0f, 96.0f, 160.0f };
	static constexpr float LIGHT_MARGIN = 200.0f;

#pragma pack(push, 1)
	struct FStaticVert
	{
		float px, py, pz;
		float nx, ny, nz;
	};
	static_assert(sizeof(FStaticVert) == 24);

	struct FSkinnedVert
	{
		float px, py, pz;
		float nx, ny, nz;
		uint8 joints[4];
		float weights[4];
	};
	static_assert(sizeof(FSkinnedVert) == 44);
#pragma pack(pop)

	struct alignas(16) FStaticInstGpu
	{
		float M[16];          // Column-major 4x4 world matrix
		float ColorRough[4];  // Linear RGB + roughness
	};
	static_assert(sizeof(FStaticInstGpu) == 80);

	struct alignas(16) FWalkerDescGpu
	{
		float Radius;
		float Speed;
		float Phase;
		float ClipOffset;
	};
	static_assert(sizeof(FWalkerDescGpu) == 16);

	struct FStaticBatchRange
	{
		uint32 MeshId;
		uint32 InstOffset;
		uint32 InstCount;
		bool bCastShadow;
		bool bShowInClose;
	};

	// ---- Exact Color & Math Helpers (matching Three.js r188) ----
	static inline float SrgbToLinear(float c)
	{
		return (c <= 0.04045f) ? (c / 12.92f) : FMath::Pow((c + 0.055f) / 1.055f, 2.4f);
	}

	static inline FVector3f HexToLinear(uint32 Hex)
	{
		const float r = float((Hex >> 16) & 0xFF) / 255.0f;
		const float g = float((Hex >> 8) & 0xFF) / 255.0f;
		const float b = float(Hex & 0xFF) / 255.0f;
		return FVector3f(SrgbToLinear(r), SrgbToLinear(g), SrgbToLinear(b));
	}

	static inline float Hue2Rgb(float p, float q, float t)
	{
		if (t < 0.0f) t += 1.0f;
		if (t > 1.0f) t -= 1.0f;
		if (t < 1.0f / 6.0f) return p + (q - p) * 6.0f * t;
		if (t < 0.5f) return q;
		if (t < 2.0f / 3.0f) return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
		return p;
	}

	static inline FVector3f HslToLinear(float h, float s, float l)
	{
		h = h - FMath::FloorToFloat(h);
		float r, g, b;
		if (s == 0.0f)
		{
			r = g = b = l;
		}
		else
		{
			const float q = (l < 0.5f) ? (l * (1.0f + s)) : (l + s - l * s);
			const float p = 2.0f * l - q;
			r = Hue2Rgb(p, q, h + 1.0f / 3.0f);
			g = Hue2Rgb(p, q, h);
			b = Hue2Rgb(p, q, h - 1.0f / 3.0f);
		}
		return FVector3f(SrgbToLinear(r), SrgbToLinear(g), SrgbToLinear(b));
	}

	static inline FVector3f SafeNorm(const FVector3f& V, const FVector3f& Fallback = FVector3f(0.0f, 1.0f, 0.0f))
	{
		const float L2 = V.SizeSquared();
		return (L2 > 1e-12f) ? (V * FMath::InvSqrt(L2)) : Fallback;
	}

	static FMat4Col M4Ident()
	{
		FMat4Col R = {};
		R.M[0] = R.M[5] = R.M[10] = R.M[15] = 1.0f;
		return R;
	}

	static FMat4Col M4Mul(const FMat4Col& A, const FMat4Col& B)
	{
		FMat4Col R = {};
		for (int32 c = 0; c < 4; ++c)
		{
			for (int32 r = 0; r < 4; ++r)
			{
				R.M[c * 4 + r] =
					A.M[0 * 4 + r] * B.M[c * 4 + 0] +
					A.M[1 * 4 + r] * B.M[c * 4 + 1] +
					A.M[2 * 4 + r] * B.M[c * 4 + 2] +
					A.M[3 * 4 + r] * B.M[c * 4 + 3];
			}
		}
		return R;
	}

	static FVector3f M4TransformPoint(const FMat4Col& M, const FVector3f& P)
	{
		return FVector3f(
			M.M[0] * P.X + M.M[4] * P.Y + M.M[8]  * P.Z + M.M[12],
			M.M[1] * P.X + M.M[5] * P.Y + M.M[9]  * P.Z + M.M[13],
			M.M[2] * P.X + M.M[6] * P.Y + M.M[10] * P.Z + M.M[14]);
	}

	// Three.js Euler XYZ + translation + scale
	static FMat4Col M4ComposeEulerXYZ(float tx, float ty, float tz, float rx, float ry, float rz, float sx, float sy, float sz)
	{
		const float cx = cosf(rx), sxr = sinf(rx);
		const float cy = cosf(ry), syr = sinf(ry);
		const float cz = cosf(rz), szr = sinf(rz);
		const float ae = cx * cz, af = cx * szr, be = sxr * cz, bf = sxr * szr;

		FMat4Col M = {};
		M.M[0]  = (cy * cz) * sx;
		M.M[1]  = (af + be * syr) * sx;
		M.M[2]  = (bf - ae * syr) * sx;
		M.M[3]  = 0.0f;

		M.M[4]  = (-cy * szr) * sy;
		M.M[5]  = (ae - bf * syr) * sy;
		M.M[6]  = (be + af * syr) * sy;
		M.M[7]  = 0.0f;

		M.M[8]  = (syr) * sz;
		M.M[9]  = (-sxr * cy) * sz;
		M.M[10] = (cx * cy) * sz;
		M.M[11] = 0.0f;

		M.M[12] = tx;
		M.M[13] = ty;
		M.M[14] = tz;
		M.M[15] = 1.0f;
		return M;
	}

	static FMat4Col M4LookAt(const FVector3f& Eye, const FVector3f& Tgt, const FVector3f& UpIn)
	{
		const FVector3f F = SafeNorm(Tgt - Eye, FVector3f(0.0f, 0.0f, -1.0f));
		FVector3f U = SafeNorm(UpIn);
		if (FMath::Abs(FVector3f::DotProduct(F, U)) > 0.998f)
		{
			U = (FMath::Abs(F.Z) < 0.9f) ? FVector3f(0.0f, 0.0f, -1.0f) : FVector3f(1.0f, 0.0f, 0.0f);
		}
		const FVector3f R = SafeNorm(FVector3f::CrossProduct(F, U), FVector3f(1.0f, 0.0f, 0.0f));
		const FVector3f TrueUp = FVector3f::CrossProduct(R, F);
		FMat4Col M = M4Ident();
		M.M[0] = R.X;      M.M[4] = R.Y;      M.M[8]  = R.Z;      M.M[12] = -FVector3f::DotProduct(R, Eye);
		M.M[1] = TrueUp.X; M.M[5] = TrueUp.Y; M.M[9]  = TrueUp.Z; M.M[13] = -FVector3f::DotProduct(TrueUp, Eye);
		M.M[2] = -F.X;     M.M[6] = -F.Y;     M.M[10] = -F.Z;     M.M[14] =  FVector3f::DotProduct(F, Eye);
		return M;
	}

	// Right-handed Perspective with [0, 1] depth (near -> 0, far -> 1)
	static FMat4Col M4Persp01(float FovYDeg, float Aspect, float Zn, float Zf)
	{
		const float F = 1.0f / tanf(FMath::DegreesToRadians(FovYDeg * 0.5f));
		FMat4Col M = {};
		M.M[0]  = F / FMath::Max(Aspect, 1e-4f);
		M.M[5]  = F;
		M.M[10] = Zf / (Zn - Zf);
		M.M[11] = -1.0f;
		M.M[14] = (Zf * Zn) / (Zn - Zf);
		return M;
	}

	// Right-handed Ortho with [0, 1] depth (near -> 0, far -> 1)
	static FMat4Col M4Ortho01(float L, float R, float B, float T, float N, float F)
	{
		if (FMath::Abs(R - L) < 1e-5f) R = L + 1.0f;
		if (FMath::Abs(T - B) < 1e-5f) T = B + 1.0f;
		if (FMath::Abs(F - N) < 1e-5f) F = N + 1.0f;
		FMat4Col M = M4Ident();
		M.M[0]  =  2.0f / (R - L);
		M.M[5]  =  2.0f / (T - B);
		M.M[10] = -1.0f / (F - N);
		M.M[12] = -(R + L) / (R - L);
		M.M[13] = -(T + B) / (T - B);
		M.M[14] = -N / (F - N);
		return M;
	}

	// ---- Global RHI & Scene State ----
	static bool GInited = false;
	static bool GEnginePreInited = false;
	static int32 GWidth = 1280, GHeight = 720;
	static int32 GShadowCache = 1; // 0 = full 4-cascade redraw every frame, 1 = static shadow cache + dynamic walkers every frame
	static int32 GViewClose = 0;   // 0 = orbit, 1 = close on walker 0
	static bool GStaticShadowsValid = false;

	static FViewportRHIRef GViewport;
	static FTextureRHIRef GOutputColorTex; // Used on Mac (1x resolve target)
	static FTextureRHIRef GMsaaColorTex;   // 4x MSAA color target
	static FTextureRHIRef GMsaaDepthTex;   // 4x MSAA depth target
	static FTextureRHIRef GShadowAtlasTex; // 4096x4096 PF_ShadowDepth (4x 2048^2 cascades)
	static FTextureRHIRef GDynShadowTex;   // 2048x2048 PF_ShadowDepth (dynamic walkers when ShadowCache=1)
	static FSamplerStateRHIRef GShadowCompareSampler;

	// Shaders & Decls
	static FComputeShaderRHIRef GAnimCS;
	static FVertexShaderRHIRef  GShadowStaticVS, GShadowSkinnedVS, GMainStaticVS, GMainSkinnedVS;
	static FPixelShaderRHIRef   GMainPS;
	static FVertexDeclarationRHIRef GShadowStaticDecl, GShadowSkinnedDecl, GMainStaticDecl, GMainSkinnedDecl;

	// GPU Geometry & Buffers
	static FBufferRHIRef GStaticVB, GStaticIB, GStaticInstVB;
	static FBufferRHIRef GSkinnedVB, GSkinnedIB;
	static FBufferRHIRef GWalkersBuf, GParentsBuf, GIBMsBuf, GTrackDescsBuf, GAnimTimesBuf, GAnimValsBuf, GBonesBuf;
	static FShaderResourceViewRHIRef GWalkersSRV, GParentsSRV, GIBMsSRV, GTrackDescsSRV, GAnimTimesSRV, GAnimValsSRV, GBonesSRV;
	static FUnorderedAccessViewRHIRef GBonesUAV;

	static TArray<FStaticBatchRange> GStaticBatches;
	static TArray<FWalkerDescGpu> GWalkersCPU;
	static FMat4Col GStaticCascadeVP[4];
	static FVector3f GSunDir;
	static FVector3f GSunColorLin;
	static FVector3f GAmbColorLin;
	static FLinearColor GClearSkyColor;

	// ---- Platform Shader Compilation Helpers ----
#if PLATFORM_WASM
	static FWebGPUShaderBinding MakeWgpuUniform(uint8 Group, uint8 Binding, uint32 Size)
	{
		FWebGPUShaderBinding B;
		B.Group = Group; B.Binding = Binding; B.Kind = EWebGPUBindingKind::UniformBuffer;
		B.bPackedGlobals = 1; B.UEIndex = 0; B.UniformSize = Size;
		return B;
	}
	static FWebGPUShaderBinding MakeWgpuStorageRead(uint8 Group, uint8 Binding, uint16 UEIdx)
	{
		FWebGPUShaderBinding B;
		B.Group = Group; B.Binding = Binding; B.Kind = EWebGPUBindingKind::StorageBufferRead;
		B.UEIndex = UEIdx;
		return B;
	}
	static FWebGPUShaderBinding MakeWgpuStorageRW(uint8 Group, uint8 Binding, uint16 UEIdx)
	{
		FWebGPUShaderBinding B;
		B.Group = Group; B.Binding = Binding; B.Kind = EWebGPUBindingKind::StorageBuffer;
		B.UEIndex = UEIdx;
		return B;
	}
	static FWebGPUShaderBinding MakeWgpuDepthTex(uint8 Group, uint8 Binding, uint16 UEIdx)
	{
		FWebGPUShaderBinding B;
		B.Group = Group; B.Binding = Binding; B.Kind = EWebGPUBindingKind::SampledTexture;
		B.Dimension = EWebGPUTextureDim::D2; B.SampleType = EWebGPUSampleType::Depth; B.UEIndex = UEIdx;
		return B;
	}
	static FWebGPUShaderBinding MakeWgpuCompSamp(uint8 Group, uint8 Binding, uint16 UEIdx)
	{
		FWebGPUShaderBinding B;
		B.Group = Group; B.Binding = Binding; B.Kind = EWebGPUBindingKind::ComparisonSampler;
		B.UEIndex = UEIdx;
		return B;
	}

	template <typename TRef>
	static TRef CompileWgpuShader(EWebGPUShaderStage Stage, const char* Wgsl,
		TConstArrayView<FWebGPUShaderBinding> Bindings, TConstArrayView<FWebGPUVertexInput> Inputs)
	{
		static const ANSICHAR Entry[] = "main";
		const uint32 EntryLen = 4;
		const uint32 CodeLen = uint32(FCStringAnsi::Strlen(Wgsl));
		FWebGPUShaderHeader Hdr;
		Hdr.Stage = Stage;
		Hdr.NumBindings = uint16(Bindings.Num());
		Hdr.NumVertexInputs = uint16(Inputs.Num());
		Hdr.EntryPointLength = EntryLen;
		Hdr.CodeLength = CodeLen;
		Hdr.ResourceTableLength = 0;

		TArray<uint8> Blob;
		Blob.Reserve(sizeof(Hdr) + Bindings.Num() * sizeof(FWebGPUShaderBinding) + Inputs.Num() * sizeof(FWebGPUVertexInput) + EntryLen + CodeLen);
		auto Append = [&Blob](const void* Ptr, SIZE_T Len) {
			const int32 Pos = Blob.Num();
			Blob.AddUninitialized(int32(Len));
			FMemory::Memcpy(Blob.GetData() + Pos, Ptr, Len);
		};
		Append(&Hdr, sizeof(Hdr));
		if (Bindings.Num() > 0) Append(Bindings.GetData(), Bindings.Num() * sizeof(FWebGPUShaderBinding));
		if (Inputs.Num() > 0)   Append(Inputs.GetData(), Inputs.Num() * sizeof(FWebGPUVertexInput));
		Append(Entry, EntryLen);
		Append(Wgsl, CodeLen);

		if constexpr (std::is_same_v<TRef, FVertexShaderRHIRef>)
			return RHICreateVertexShader(Blob, FShaderHash());
		else if constexpr (std::is_same_v<TRef, FPixelShaderRHIRef>)
			return RHICreatePixelShader(Blob, FShaderHash());
		else
			return RHICreateComputeShader(Blob, FShaderHash());
	}
#elif PLATFORM_MAC
	template <typename TRef>
	static TRef CompileMetalShader(EShaderFrequency Freq, const char* MslTemplate, uint32 PackedGlobalBytes,
		uint32 BufferMask, uint32 InOutMaskBits, uint8 NumSamplers, uint8 NumUAVs = 0, uint32 ThreadsX = 0, uint32 ThreadsY = 0, uint32 ThreadsZ = 0)
	{
		// Generate deterministic unique SourceLen + SourceCRC so FMetalBaseShader looks up Main_<len>_<crc>
		const uint32 TemplateLen = uint32(FCStringAnsi::Strlen(MslTemplate));
		const uint32 TemplateCRC = FCrc::MemCrc32(MslTemplate, TemplateLen, uint32(Freq) + 1337u);
		const FString EntryName = FString::Printf(TEXT("Main_%0.8x_%0.8x"), TemplateLen, TemplateCRC);
		FString SrcStr = FString(ANSI_TO_TCHAR(MslTemplate));
		SrcStr.ReplaceInline(TEXT("ENTRY_NAME"), *EntryName);
		FTCHARToUTF8 Utf8(*SrcStr);

		FMetalCodeHeader Header;
		Header.SourceLen = TemplateLen;
		Header.SourceCRC = TemplateCRC;
		Header.Version = 8; // MTL::LanguageVersion3_0
		Header.Frequency = uint8(Freq);
		Header.NumThreadsX = ThreadsX;
		Header.NumThreadsY = ThreadsY;
		Header.NumThreadsZ = ThreadsZ;
		Header.CompileFlags = 0;
		Header.SideTable = -1;
		Header.Bindings.ConstantBuffers = BufferMask;
		Header.Bindings.InOutMask.Bitmask = InOutMaskBits;
		Header.Bindings.NumSamplers = NumSamplers;
		Header.Bindings.NumUAVs = NumUAVs;
		if (PackedGlobalBytes > 0)
		{
			CrossCompiler::FPackedArrayInfo Info;
			Info.Size = PackedGlobalBytes;
			Info.TypeName = CrossCompiler::PACKED_TYPENAME_HIGHP;
			Info.TypeIndex = CrossCompiler::PACKED_TYPEINDEX_HIGHP;
			Header.Bindings.PackedGlobalArrays.Add(Info);
		}

		TArray<uint8> Blob;
		FMemoryWriter Ar(Blob, true);
		uint8 OfflineFlag = 0; // Text MSL compiled via MTLDevice::newLibrary
		Ar << OfflineFlag;
		FShaderResourceTable EmptySRT;
		Header.Serialize(Ar, EmptySRT);
		Ar.Serialize(const_cast<ANSICHAR*>(Utf8.Get()), Utf8.Length());
		uint8 NullTerm = 0;
		Ar << NullTerm;

		// FShaderCodeReader expects optional-data trailer (int32 PackedSize = 0 at the end if using FShaderCodePackedResourceCounts? No, let's check!)
		// Note: FShaderCodeReader::GetActualShaderCodeSize() reads trailing int32 optional-data size if last byte/tag matches;
		// using FShaderCode ensures 100% exact UE FShaderCodeReader framing!
		FShaderCode Packed;
		Packed.GetWriteAccess() = MoveTemp(Blob);
		Packed.FinalizeShaderCode();

		if constexpr (std::is_same_v<TRef, FVertexShaderRHIRef>)
			return RHICreateVertexShader(Packed.GetReadView(), FShaderHash());
		else if constexpr (std::is_same_v<TRef, FPixelShaderRHIRef>)
			return RHICreatePixelShader(Packed.GetReadView(), FShaderHash());
		else
			return RHICreateComputeShader(Packed.GetReadView(), FShaderHash());
	}
#endif

	// ---- Exact Deterministic Scene Generation (matching threeblood/test/stress/layout.mjs) ----
	static void BuildSceneInstances(TArray<FStaticInstGpu>& OutInsts)
	{
		uint32 State = 4242u;
		auto Random = [&State]() -> double
		{
			State = uint32(uint64(State) * 1664525ull + 1013904223ull);
			return double(State) / 4294967296.0;
		};
		auto Spot = [&](bool bAvoidTown, float& OutX, float& OutZ)
		{
			for (;;)
			{
				const float X = float((Random() * 2.0 - 1.0) * WORLD_HALF);
				const float Z = float((Random() * 2.0 - 1.0) * WORLD_HALF);
				if (!bAvoidTown || FMath::Abs(X) > TOWN_HALF || FMath::Abs(Z) > TOWN_HALF)
				{
					OutX = X; OutZ = Z; return;
				}
			}
		};

		struct FTree { float x, z, height, spin; };
		struct FRock { float x, z, size, rx, ry; };
		struct FHouse { float x, z, width, height, ry; };
		struct FProp { float x, z, size, ry; bool bBarrel; float h, s, l, rough; };

		TArray<FTree> Trees; Trees.Reserve(COUNT_TREES);
		for (int32 i = 0; i < COUNT_TREES; ++i)
		{
			FTree T; Spot(true, T.x, T.z);
			T.height = float(5.0 + Random() * 7.0);
			T.spin = float(Random() * UE_DOUBLE_TWO_PI);
			Trees.Add(T);
		}
		checkf(State == STATE_TREES, TEXT("Trees PRNG mismatch: %u != %u"), State, STATE_TREES);

		TArray<FRock> Rocks; Rocks.Reserve(COUNT_ROCKS);
		for (int32 i = 0; i < COUNT_ROCKS; ++i)
		{
			FRock R; Spot(false, R.x, R.z);
			R.size = float(0.3 + Random() * 1.6);
			R.rx = float(Random() * 3.0);
			R.ry = float(Random() * 3.0);
			Rocks.Add(R);
		}
		checkf(State == STATE_ROCKS, TEXT("Rocks PRNG mismatch: %u != %u"), State, STATE_ROCKS);

		const int32 Columns = FMath::CeilToInt(FMath::Sqrt(float(COUNT_HOUSES)));
		TArray<FHouse> Houses; Houses.Reserve(COUNT_HOUSES);
		for (int32 i = 0; i < COUNT_HOUSES; ++i)
		{
			FHouse H;
			H.width = float(4.0 + Random() * 4.0);
			H.height = float(3.0 + Random() * 4.0);
			const double Cx = (double(i % Columns) / double(Columns - 1) - 0.5) * TOWN_HALF * 1.8;
			const double Cz = (double(i / Columns) / double(Columns - 1) - 0.5) * TOWN_HALF * 1.8;
			H.x = float(Cx + (Random() - 0.5) * 3.0);
			H.z = float(Cz + (Random() - 0.5) * 3.0);
			H.ry = float(floor(Random() * 4.0) * (UE_DOUBLE_PI * 0.5));
			Houses.Add(H);
		}
		checkf(State == STATE_HOUSES, TEXT("Houses PRNG mismatch: %u != %u"), State, STATE_HOUSES);

		TArray<FProp> Props; Props.Reserve(COUNT_PROPS);
		for (int32 i = 0; i < COUNT_PROPS; ++i)
		{
			FProp P;
			P.size = float(0.5 + Random() * 0.6);
			P.x = float((Random() * 2.0 - 1.0) * TOWN_HALF);
			P.z = float((Random() * 2.0 - 1.0) * TOWN_HALF);
			P.ry = float(Random() * UE_DOUBLE_PI);
			P.bBarrel = (i % 2) == 1;
			P.h = float(fmod(double(i) * 0.137, 1.0));
			P.s = 0.45f; P.l = 0.45f;
			P.rough = 0.6f + float(i % 5) * 0.06f;
			Props.Add(P);
		}
		checkf(State == STATE_PROPS, TEXT("Props PRNG mismatch: %u != %u"), State, STATE_PROPS);

		GWalkersCPU.Reset();
		GWalkersCPU.Reserve(COUNT_CROWD);
		for (int32 i = 0; i < COUNT_CROWD; ++i)
		{
			FWalkerDescGpu W;
			W.Radius = float(6.0 + Random() * (TOWN_HALF - 8.0));
			W.Speed = float(1.2 + Random() * 0.4);
			W.Phase = float(Random() * UE_DOUBLE_TWO_PI);
			W.ClipOffset = float(fmod(double(i) * 0.137, 1.0));
			GWalkersCPU.Add(W);
		}
		checkf(State == STATE_CROWD, TEXT("Crowd PRNG mismatch: %u != %u"), State, STATE_CROWD);

		// Pack all static instances into contiguous per-mesh ranges for 8 static instanced draw calls total!
		OutInsts.Reset();
		OutInsts.Reserve(1 + COUNT_TREES * 2 + COUNT_ROCKS + COUNT_HOUSES * 2 + COUNT_PROPS);
		GStaticBatches.Reset();

		auto PushInst = [&OutInsts](const FMat4Col& M, const FVector3f& LinCol, float Rough)
		{
			FStaticInstGpu G;
			FMemory::Memcpy(G.M, M.M, 64);
			G.ColorRough[0] = LinCol.X; G.ColorRough[1] = LinCol.Y; G.ColorRough[2] = LinCol.Z; G.ColorRough[3] = Rough;
			OutInsts.Add(G);
		};

		// 0. Ground (1)
		{
			const uint32 Off = uint32(OutInsts.Num());
			PushInst(M4ComposeEulerXYZ(0, 0, 0, 0, 0, 0, WORLD_HALF * 2.0f, 1.0f, WORLD_HALF * 2.0f), HexToLinear(0x5d6b3a), 0.95f);
			GStaticBatches.Add({ Mesh_Ground, Off, 1u, false, true });
		}
		// 1. Trunks (4,000)
		{
			const uint32 Off = uint32(OutInsts.Num());
			const FVector3f Col = HexToLinear(0x5a4030);
			for (const FTree& T : Trees)
				PushInst(M4ComposeEulerXYZ(T.x, 0.0f, T.z, 0.0f, T.spin, 0.0f, 1.0f, T.height * 0.45f, 1.0f), Col, 0.9f);
			GStaticBatches.Add({ Mesh_Trunk, Off, uint32(Trees.Num()), true, false });
		}
		// 2. Canopies (4,000)
		{
			const uint32 Off = uint32(OutInsts.Num());
			const FVector3f Col = HexToLinear(0x2f5a2a);
			for (const FTree& T : Trees)
				PushInst(M4ComposeEulerXYZ(T.x, T.height * 0.3f, T.z, 0.0f, T.spin, 0.0f, T.height * 0.28f, T.height * 0.75f, T.height * 0.28f), Col, 0.8f);
			GStaticBatches.Add({ Mesh_Canopy, Off, uint32(Trees.Num()), true, false });
		}
		// 3. Rocks (6,000)
		{
			const uint32 Off = uint32(OutInsts.Num());
			const FVector3f Col = HexToLinear(0x7c7a74);
			for (const FRock& R : Rocks)
				PushInst(M4ComposeEulerXYZ(R.x, R.size * 0.2f, R.z, R.rx, R.ry, 0.0f, R.size, R.size * 0.7f, R.size), Col, 0.85f);
			GStaticBatches.Add({ Mesh_Rock, Off, uint32(Rocks.Num()), true, false });
		}
		// 4. House walls (120)
		{
			const uint32 Off = uint32(OutInsts.Num());
			const FVector3f Col = HexToLinear(0xc9b99a);
			for (const FHouse& H : Houses)
			{
				const FMat4Col GroupM = M4ComposeEulerXYZ(H.x, 0.0f, H.z, 0.0f, H.ry, 0.0f, 1.0f, 1.0f, 1.0f);
				const FMat4Col LocalM = M4ComposeEulerXYZ(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, H.width, H.height, H.width * 0.8f);
				PushInst(M4Mul(GroupM, LocalM), Col, 0.9f);
			}
			GStaticBatches.Add({ Mesh_House, Off, uint32(Houses.Num()), true, false });
		}
		// 5. House roofs (120)
		{
			const uint32 Off = uint32(OutInsts.Num());
			const FVector3f Col = HexToLinear(0x8a3b2c);
			for (const FHouse& H : Houses)
			{
				const FMat4Col GroupM = M4ComposeEulerXYZ(H.x, 0.0f, H.z, 0.0f, H.ry, 0.0f, 1.0f, 1.0f, 1.0f);
				const FMat4Col LocalM = M4ComposeEulerXYZ(0.0f, H.height, 0.0f, 0.0f, 0.0f, 0.0f, H.width * 0.9f, H.width * 0.5f, H.width * 0.75f);
				PushInst(M4Mul(GroupM, LocalM), Col, 0.7f);
			}
			GStaticBatches.Add({ Mesh_Roof, Off, uint32(Houses.Num()), true, false });
		}
		// 6. Crates (300)
		{
			const uint32 Off = uint32(OutInsts.Num());
			for (const FProp& P : Props)
			{
				if (!P.bBarrel)
					PushInst(M4ComposeEulerXYZ(P.x, P.size * 0.5f, P.z, 0.0f, P.ry, 0.0f, P.size, P.size, P.size), HslToLinear(P.h, P.s, P.l), P.rough);
			}
			GStaticBatches.Add({ Mesh_Crate, Off, uint32(OutInsts.Num()) - Off, true, false });
		}
		// 7. Barrels (300)
		{
			const uint32 Off = uint32(OutInsts.Num());
			for (const FProp& P : Props)
			{
				if (P.bBarrel)
					PushInst(M4ComposeEulerXYZ(P.x, P.size * 0.5f, P.z, 0.0f, P.ry, 0.0f, P.size, P.size, P.size), HslToLinear(P.h, P.s, P.l), P.rough);
			}
			GStaticBatches.Add({ Mesh_Barrel, Off, uint32(OutInsts.Num()) - Off, true, false });
		}
	}

	static FBufferRHIRef CreateStaticBuf(FRHICommandListImmediate& RHICmdList, const TCHAR* Name, const void* Data, uint32 Bytes, EBufferUsageFlags Usage, uint32 Stride = 0)
	{
		FRHIBufferCreateDesc Desc = (Stride > 0)
			? FRHIBufferCreateDesc::CreateStructured(Name, Bytes, Stride)
			: FRHIBufferCreateDesc::CreateVertex(Name, Bytes);
		Desc.AddUsage(Usage).SetInitialState(ERHIAccess::SRVMask);
		FBufferRHIRef Buf = RHICmdList.CreateBuffer(Desc);
		if (Data && Bytes > 0)
		{
			if (void* Dst = RHICmdList.LockBuffer(Buf, 0, Bytes, RLM_WriteOnly))
			{
				FMemory::Memcpy(Dst, Data, Bytes);
				RHICmdList.UnlockBuffer(Buf);
			}
		}
		return Buf;
	}

	static FMat4Col ComputeCascadeLightVP(const FVector3f& CamEye, const FVector3f& CamFwd, const FVector3f& CamRight, const FVector3f& CamUp,
		float FovYDeg, float Aspect, float SplitNear, float SplitFar, float& OutMinWorldY)
	{
		const float TanHalfY = tanf(FMath::DegreesToRadians(FovYDeg * 0.5f));
		const float TanHalfX = TanHalfY * Aspect;

		const FVector3f LightUp = (FMath::Abs(GSunDir.Y) > 0.96f) ? FVector3f(0.0f, 0.0f, 1.0f) : FVector3f(0.0f, 1.0f, 0.0f);
		const FMat4Col LightView = M4LookAt(FVector3f(0.0f, 0.0f, 0.0f), -GSunDir, LightUp);

		float MinX = FLT_MAX, MaxX = -FLT_MAX;
		float MinY = FLT_MAX, MaxY = -FLT_MAX;
		float MinZ = FLT_MAX, MaxZ = -FLT_MAX;
		OutMinWorldY = FLT_MAX;

		const float Dists[2] = { SplitNear, SplitFar };
		for (int32 d = 0; d < 2; ++d)
		{
			const float Dist = Dists[d];
			const float HalfH = Dist * TanHalfY;
			const float HalfW = Dist * TanHalfX;
			const FVector3f Center = CamEye + CamFwd * Dist;
			for (int32 sy = -1; sy <= 1; sy += 2)
			{
				for (int32 sx = -1; sx <= 1; sx += 2)
				{
					const FVector3f Corner = Center + CamRight * (float(sx) * HalfW) + CamUp * (float(sy) * HalfH);
					OutMinWorldY = FMath::Min(OutMinWorldY, Corner.Y);
					const FVector3f LP = M4TransformPoint(LightView, Corner);
					MinX = FMath::Min(MinX, LP.X); MaxX = FMath::Max(MaxX, LP.X);
					MinY = FMath::Min(MinY, LP.Y); MaxY = FMath::Max(MaxY, LP.Y);
					MinZ = FMath::Min(MinZ, LP.Z); MaxZ = FMath::Max(MaxZ, LP.Z);
				}
			}
		}

		// Texel-snap to eliminate shadow swimming
		const float ExtX = MaxX - MinX;
		const float ExtY = MaxY - MinY;
		const float Span = FMath::Max(ExtX, ExtY);
		const float Texel = Span / 2048.0f;
		const float Cx = floorf(((MinX + MaxX) * 0.5f) / Texel) * Texel;
		const float Cy = floorf(((MinY + MaxY) * 0.5f) / Texel) * Texel;
		const float Half = Span * 0.5f;

		// Right-handed LightView looks down -Z: nearer to sun = larger Z, farther = more negative Z
		const float OrthoNear = -(MaxZ + LIGHT_MARGIN);
		const float OrthoFar  = -(MinZ - 50.0f);
		return M4Mul(M4Ortho01(Cx - Half, Cx + Half, Cy - Half, Cy + Half, OrthoNear, OrthoFar), LightView);
	}

	static FMat4Col ComputeCenteredOrthoLightVP(const FVector3f& Center, float HalfExtent)
	{
		const FVector3f LightUp = (FMath::Abs(GSunDir.Y) > 0.96f) ? FVector3f(0.0f, 0.0f, 1.0f) : FVector3f(0.0f, 1.0f, 0.0f);
		const FMat4Col LightView = M4LookAt(Center + GSunDir * 220.0f, Center, LightUp);
		return M4Mul(M4Ortho01(-HalfExtent, HalfExtent, -HalfExtent, HalfExtent, 1.0f, 480.0f), LightView);
	}

	static bool InitRenderer(int32 Width, int32 Height, int32 ShadowCache, int32 ViewClose, const char* CanvasSelector = "#canvas")
	{
		GWidth = FMath::Max(1, Width);
		GHeight = FMath::Max(1, Height);
		GShadowCache = ShadowCache;
		GViewClose = ViewClose;
		GStaticShadowsValid = false;

		GSunDir = SafeNorm(FVector3f(0.555f, 0.742f, 0.38f));
		GSunColorLin = HexToLinear(0xfff2e0);
		GAmbColorLin = HexToLinear(0xffffff);
		// Canvas background is #8fb4d9 sRGB -> clear value in linear/sRGB matching non-sRGB BGRA8 render target
		GClearSkyColor = FLinearColor(0x8f / 255.0f, 0xb4 / 255.0f, 0xd9 / 255.0f, 1.0f);

		FTaskTagScope Scope(ETaskTag::EGameThread);
		if (!GEnginePreInited)
		{
#if PLATFORM_WASM
			TCHAR Arg0[] = TEXT("ThreeBloodStressRHI");
			TCHAR Arg1[] = TEXT("-nothreading");
			TCHAR Arg2[] = TEXT("-WebGPUSyncPipelines");
			TCHAR Arg3[] = TEXT("-NODEFAULTLOG");
			TCHAR* ArgV[] = { Arg0, Arg1, Arg2, Arg3 };
			if (GEngineLoop.PreInit(4, ArgV) != 0)
			{
				return false;
			}
#else
			TCHAR Arg0[] = TEXT("ThreeBloodStressRHI");
			TCHAR Arg1[] = TEXT("-NODEFAULTLOG");
			TCHAR* ArgV[] = { Arg0, Arg1 };
			if (GEngineLoop.PreInit(2, ArgV) != 0)
			{
				return false;
			}
#endif
			FGenericDataDrivenShaderPlatformInfo::Initialize();
			GEnginePreInited = true;
		}

		if (!GDynamicRHI)
		{
#if PLATFORM_WASM
			WebGPUSetCanvasSelector(CanvasSelector);
			WebGPUSetCanvasAlpha(false);
			if (IDynamicRHIModule* Mod = FModuleManager::Get().LoadModulePtr<IDynamicRHIModule>(TEXT("WebGPURHI")))
			{
				if (Mod->IsSupported())
				{
					GDynamicRHI = Mod->CreateRHI(ERHIFeatureLevel::ES3_1);
				}
			}
#elif PLATFORM_MAC
			if (IDynamicRHIModule* Mod = FModuleManager::Get().LoadModulePtr<IDynamicRHIModule>(TEXT("MetalRHI")))
			{
				if (Mod->IsSupported())
				{
					GDynamicRHI = Mod->CreateRHI(ERHIFeatureLevel::SM5);
				}
			}
#endif
			if (!GDynamicRHI) return false;
			GDynamicRHI->Init();
#if PLATFORM_WASM
			if (!WebGPUIsDeviceReady()) return false;
#endif
			FRHICommandListImmediate& InitCmdList = FRHICommandListImmediate::Get();
			InitCmdList.SetGPUMask(FRHIGPUMask::All());
			TArray<uint32> PixelFormatByteWidth;
			PixelFormatByteWidth.AddZeroed(PF_MAX);
			for (int32 i = 0; i < PF_MAX; ++i)
			{
				PixelFormatByteWidth[i] = GPixelFormats[i].BlockBytes;
			}
			RHIPostInit(PixelFormatByteWidth);
			FRenderResource::InitPreRHIResources();
			PipelineStateCache::Init();
		}

		FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();

		EPixelFormat ColorFmt = PF_B8G8R8A8;
#if PLATFORM_WASM
		GViewport = RHICreateViewport((void*)CanvasSelector, uint32(GWidth), uint32(GHeight), false, PF_B8G8R8A8);
		if (!GViewport.IsValid()) return false;
		FTextureRHIRef BB = RHIGetViewportBackBuffer(GViewport);
		if (BB.IsValid()) ColorFmt = BB->GetDesc().Format;
#elif PLATFORM_MAC
		GOutputColorTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("StressOutputColor"), GWidth, GHeight, ColorFmt)
			.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::ResolveTargetable | ETextureCreateFlags::ShaderResource)
			.SetClearValue(FClearValueBinding(GClearSkyColor))
			.SetInitialState(ERHIAccess::RTV));
#endif

		// 4x MSAA Color & Depth targets
		GMsaaColorTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("StressMsaaColor"), GWidth, GHeight, ColorFmt)
			.SetNumSamples(4)
			.SetFlags(ETextureCreateFlags::RenderTargetable)
			.SetClearValue(FClearValueBinding(GClearSkyColor))
			.SetInitialState(ERHIAccess::RTV));

		GMsaaDepthTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("StressMsaaDepth"), GWidth, GHeight, PF_DepthStencil)
			.SetNumSamples(4)
			.SetFlags(ETextureCreateFlags::DepthStencilTargetable)
			.SetClearValue(FClearValueBinding::DepthOne)
			.SetInitialState(ERHIAccess::DSVWrite));

		// 4096x4096 2x2 Shadow Cascade Atlas (4 x 2048^2) + 2048x2048 Dynamic Walker Shadow Map
		GShadowAtlasTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("StressShadowAtlas"), 4096, 4096, PF_ShadowDepth)
			.SetFlags(ETextureCreateFlags::DepthStencilTargetable | ETextureCreateFlags::ShaderResource)
			.SetClearValue(FClearValueBinding::DepthOne)
			.SetInitialState(ERHIAccess::DSVWrite));

		GDynShadowTex = RHICmdList.CreateTexture(FRHITextureCreateDesc::Create2D(TEXT("StressDynShadow"), 2048, 2048, PF_ShadowDepth)
			.SetFlags(ETextureCreateFlags::DepthStencilTargetable | ETextureCreateFlags::ShaderResource)
			.SetClearValue(FClearValueBinding::DepthOne)
			.SetInitialState(ERHIAccess::DSVWrite));

		GShadowCompareSampler = RHICreateSamplerState(FSamplerStateInitializerRHI(
			SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp, 0.0f, 1, 0.0f, FLT_MAX, 0, SCF_Less));

		// Vertex declarations
		{
			FVertexDeclarationElementList ShSt;
			ShSt.Add(FVertexElement(0, offsetof(FStaticVert, px), VET_Float3, 0, sizeof(FStaticVert)));
			ShSt.Add(FVertexElement(1, 0,  VET_Float4, 2, sizeof(FStaticInstGpu), true));
			ShSt.Add(FVertexElement(1, 16, VET_Float4, 3, sizeof(FStaticInstGpu), true));
			ShSt.Add(FVertexElement(1, 32, VET_Float4, 4, sizeof(FStaticInstGpu), true));
			ShSt.Add(FVertexElement(1, 48, VET_Float4, 5, sizeof(FStaticInstGpu), true));
			GShadowStaticDecl = PipelineStateCache::GetOrCreateVertexDeclaration(ShSt);

			FVertexDeclarationElementList ShSk;
			ShSk.Add(FVertexElement(0, offsetof(FSkinnedVert, px),      VET_Float3, 0, sizeof(FSkinnedVert)));
			ShSk.Add(FVertexElement(0, offsetof(FSkinnedVert, joints),  VET_UByte4, 2, sizeof(FSkinnedVert)));
			ShSk.Add(FVertexElement(0, offsetof(FSkinnedVert, weights), VET_Float4, 3, sizeof(FSkinnedVert)));
			GShadowSkinnedDecl = PipelineStateCache::GetOrCreateVertexDeclaration(ShSk);

			FVertexDeclarationElementList MnSt = ShSt;
			MnSt.Add(FVertexElement(0, offsetof(FStaticVert, nx), VET_Float3, 1, sizeof(FStaticVert)));
			MnSt.Add(FVertexElement(1, 64, VET_Float4, 6, sizeof(FStaticInstGpu), true));
			GMainStaticDecl = PipelineStateCache::GetOrCreateVertexDeclaration(MnSt);

			FVertexDeclarationElementList MnSk = ShSk;
			MnSk.Add(FVertexElement(0, offsetof(FSkinnedVert, nx), VET_Float3, 1, sizeof(FSkinnedVert)));
			GMainSkinnedDecl = PipelineStateCache::GetOrCreateVertexDeclaration(MnSk);
		}

		// Compile Shaders
#if PLATFORM_WASM
		{
			const FWebGPUShaderBinding AnimB[] = {
				MakeWgpuUniform(0, 0, sizeof(FAnimCSGlobals)),
				MakeWgpuStorageRead(0, 1, 1),
				MakeWgpuStorageRead(0, 2, 2),
				MakeWgpuStorageRead(0, 3, 3),
				MakeWgpuStorageRead(0, 4, 4),
				MakeWgpuStorageRead(0, 5, 5),
				MakeWgpuStorageRead(0, 6, 6),
				MakeWgpuStorageRW(0, 7, 7),
			};
			GAnimCS = CompileWgpuShader<FComputeShaderRHIRef>(EWebGPUShaderStage::Compute, kAnimCS_WGSL, AnimB, {});

			const FWebGPUVertexInput ShStIn[] = { {0,0,3,0}, {2,0,4,0}, {3,0,4,0}, {4,0,4,0}, {5,0,4,0} };
			GShadowStaticVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kShadowStaticVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FShadowVSGlobals)) }, ShStIn);

			const FWebGPUVertexInput ShSkIn[] = { {0,0,3,0}, {2,2,4,0}, {3,0,4,0} };
			const FWebGPUShaderBinding ShSkB[] = { MakeWgpuUniform(0, 0, sizeof(FShadowVSGlobals)), MakeWgpuStorageRead(0, 1, 1) };
			GShadowSkinnedVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kShadowSkinnedVS_WGSL, ShSkB, ShSkIn);

			const FWebGPUVertexInput MnStIn[] = { {0,0,3,0}, {1,0,3,0}, {2,0,4,0}, {3,0,4,0}, {4,0,4,0}, {5,0,4,0}, {6,0,4,0} };
			GMainStaticVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kMainStaticVS_WGSL,
				{ MakeWgpuUniform(0, 0, sizeof(FMainStaticVSGlobals)) }, MnStIn);

			const FWebGPUVertexInput MnSkIn[] = { {0,0,3,0}, {1,0,3,0}, {2,2,4,0}, {3,0,4,0} };
			const FWebGPUShaderBinding MnSkB[] = { MakeWgpuUniform(0, 0, sizeof(FMainSkinnedVSGlobals)), MakeWgpuStorageRead(0, 1, 1) };
			GMainSkinnedVS = CompileWgpuShader<FVertexShaderRHIRef>(EWebGPUShaderStage::Vertex, kMainSkinnedVS_WGSL, MnSkB, MnSkIn);

			const FWebGPUShaderBinding PsB[] = {
				MakeWgpuUniform(1, 0, sizeof(FMainPSGlobals)),
				MakeWgpuDepthTex(1, 1, 0),
				MakeWgpuCompSamp(1, 2, 0),
				MakeWgpuDepthTex(1, 3, 1),
			};
			GMainPS = CompileWgpuShader<FPixelShaderRHIRef>(EWebGPUShaderStage::Pixel, kMainPS_WGSL, PsB, {});
		}
#elif PLATFORM_MAC
		{
			GAnimCS          = CompileMetalShader<FComputeShaderRHIRef>(SF_Compute, kAnimCS_MSL,         sizeof(FAnimCSGlobals),        0xFFu, 0x00u, 0, 1, 64, 1, 1);
			GShadowStaticVS  = CompileMetalShader<FVertexShaderRHIRef>(SF_Vertex,   kShadowStaticVS_MSL, sizeof(FShadowVSGlobals),      0x01u, 0x3Du, 0);
			GShadowSkinnedVS = CompileMetalShader<FVertexShaderRHIRef>(SF_Vertex,   kShadowSkinnedVS_MSL,sizeof(FShadowVSGlobals),      0x03u, 0x0Du, 0);
			GMainStaticVS    = CompileMetalShader<FVertexShaderRHIRef>(SF_Vertex,   kMainStaticVS_MSL,   sizeof(FMainStaticVSGlobals),  0x01u, 0x7Fu, 0);
			GMainSkinnedVS   = CompileMetalShader<FVertexShaderRHIRef>(SF_Vertex,   kMainSkinnedVS_MSL,  sizeof(FMainSkinnedVSGlobals), 0x03u, 0x0Fu, 0);
			GMainPS          = CompileMetalShader<FPixelShaderRHIRef>(SF_Pixel,     kMainPS_MSL,         sizeof(FMainPSGlobals),        0x01u, 0x01u, 1);
		}
#endif
		if (!GAnimCS.IsValid() || !GShadowStaticVS.IsValid() || !GShadowSkinnedVS.IsValid()
			|| !GMainStaticVS.IsValid() || !GMainSkinnedVS.IsValid() || !GMainPS.IsValid())
		{
			return false;
		}

		// Generate deterministic layout & upload ALL static geometry/instances ONCE!
		TArray<FStaticInstGpu> StaticInsts;
		BuildSceneInstances(StaticInsts);

		GStaticVB = CreateStaticBuf(RHICmdList, TEXT("StaticVB"), GStaticVertsRaw, GStaticVertsBytes, EBufferUsageFlags::Static | EBufferUsageFlags::VertexBuffer);
		{
			const FRHIBufferCreateDesc IDesc = FRHIBufferCreateDesc::CreateIndex(TEXT("StaticIB"), GStaticIndicesBytes, 2u)
				.AddUsage(EBufferUsageFlags::Static).SetInitialState(ERHIAccess::VertexOrIndexBuffer);
			GStaticIB = RHICmdList.CreateBuffer(IDesc);
			if (void* Dst = RHICmdList.LockBuffer(GStaticIB, 0, GStaticIndicesBytes, RLM_WriteOnly))
			{
				FMemory::Memcpy(Dst, GStaticIndicesRaw, GStaticIndicesBytes);
				RHICmdList.UnlockBuffer(GStaticIB);
			}
		}
		GStaticInstVB = CreateStaticBuf(RHICmdList, TEXT("StaticInstVB"), StaticInsts.GetData(), uint32(StaticInsts.Num()) * sizeof(FStaticInstGpu),
			EBufferUsageFlags::Static | EBufferUsageFlags::VertexBuffer);

		GSkinnedVB = CreateStaticBuf(RHICmdList, TEXT("SkinnedVB"), GSkinnedVertsRaw, GSkinnedVertsBytes, EBufferUsageFlags::Static | EBufferUsageFlags::VertexBuffer);
		{
			const FRHIBufferCreateDesc IDesc = FRHIBufferCreateDesc::CreateIndex(TEXT("SkinnedIB"), GSkinnedIndicesBytes, 2u)
				.AddUsage(EBufferUsageFlags::Static).SetInitialState(ERHIAccess::VertexOrIndexBuffer);
			GSkinnedIB = RHICmdList.CreateBuffer(IDesc);
			if (void* Dst = RHICmdList.LockBuffer(GSkinnedIB, 0, GSkinnedIndicesBytes, RLM_WriteOnly))
			{
				FMemory::Memcpy(Dst, GSkinnedIndicesRaw, GSkinnedIndicesBytes);
				RHICmdList.UnlockBuffer(GSkinnedIB);
			}
		}

		// Upload static GPU animation buffers ONCE (26.6 KiB!) + create GPU output bone palette buffer (120 * 65 * 3 * vec4f = 374.4 KiB in VRAM!)
		const EBufferUsageFlags SrUsage = EBufferUsageFlags::Static | EBufferUsageFlags::StructuredBuffer | EBufferUsageFlags::ShaderResource;
		GWalkersBuf    = CreateStaticBuf(RHICmdList, TEXT("WalkersBuf"),    GWalkersCPU.GetData(), uint32(GWalkersCPU.Num()) * sizeof(FWalkerDescGpu), SrUsage, 16u);
		GParentsBuf    = CreateStaticBuf(RHICmdList, TEXT("ParentsBuf"),    GJointParents, sizeof(GJointParents), SrUsage, 4u);
		GIBMsBuf       = CreateStaticBuf(RHICmdList, TEXT("IBMsBuf"),       GJointIBMsRaw, GJointIBMsBytes, SrUsage, 64u);
		GTrackDescsBuf = CreateStaticBuf(RHICmdList, TEXT("TrackDescsBuf"), GAnimDescsRaw, GAnimDescsBytes, SrUsage, 16u);
		GAnimTimesBuf  = CreateStaticBuf(RHICmdList, TEXT("AnimTimesBuf"),  GAnimTimesRaw, GAnimTimesBytes, SrUsage, 4u);
		GAnimValsBuf   = CreateStaticBuf(RHICmdList, TEXT("AnimValsBuf"),   GAnimValsRaw,  GAnimValsBytes,  SrUsage, 16u);

		const uint32 BonesBytes = NumWalkers * StressAssets::NumJoints * 3u * 16u;
		{
			const FRHIBufferCreateDesc BDesc = FRHIBufferCreateDesc::CreateStructured(TEXT("BonesPaletteBuf"), BonesBytes, 16u)
				.AddUsage(EBufferUsageFlags::UnorderedAccess | EBufferUsageFlags::ShaderResource)
				.SetInitialState(ERHIAccess::UAVCompute);
			GBonesBuf = RHICmdList.CreateBuffer(BDesc);
		}

		GWalkersSRV    = RHICmdList.CreateShaderResourceView(GWalkersBuf,    FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Structured));
		GParentsSRV    = RHICmdList.CreateShaderResourceView(GParentsBuf,    FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Structured));
		GIBMsSRV       = RHICmdList.CreateShaderResourceView(GIBMsBuf,       FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Structured));
		GTrackDescsSRV = RHICmdList.CreateShaderResourceView(GTrackDescsBuf, FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Structured));
		GAnimTimesSRV  = RHICmdList.CreateShaderResourceView(GAnimTimesBuf,  FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Structured));
		GAnimValsSRV   = RHICmdList.CreateShaderResourceView(GAnimValsBuf,   FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Structured));
		GBonesSRV      = RHICmdList.CreateShaderResourceView(GBonesBuf,      FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Structured));
		GBonesUAV      = RHICmdList.CreateUnorderedAccessView(GBonesBuf,     FRHIViewDesc::CreateBufferUAV().SetType(FRHIViewDesc::EBufferType::Structured));

		// Precompute static concentric 4-cascade shadow VPs for ShadowCache=1 mode
		const float StaticHalfs[4] = { 28.0f, 60.0f, 120.0f, 220.0f };
		for (int32 c = 0; c < 4; ++c)
		{
			GStaticCascadeVP[c] = ComputeCenteredOrthoLightVP(FVector3f(0.0f, 0.0f, 0.0f), StaticHalfs[c]);
		}

		GInited = true;
		return true;
	}

	static void DrawShadowCasters(FRHICommandListImmediate& RHICmdList, const FMat4Col& LightVP, bool bDrawStatic, bool bDrawSkinned)
	{
		FShadowVSGlobals VData;
		VData.LightVP = LightVP;

		if (bDrawStatic)
		{
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GShadowStaticDecl;
			Init.BoundShaderState.VertexShaderRHI = GShadowStaticVS;
			Init.BoundShaderState.PixelShaderRHI = nullptr;
			Init.BlendState = TStaticBlendState<CW_NONE>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_CW>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<true, CF_LessEqual>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FRHIBatchedShaderParameters& VP = RHICmdList.GetScratchShaderParameters();
			VP.SetShaderParameter(0, 0, sizeof(VData), &VData);
			RHICmdList.SetBatchedShaderParameters(GShadowStaticVS.GetReference(), VP);
			RHICmdList.SetStreamSource(0, GStaticVB, 0);

			for (const FStaticBatchRange& B : GStaticBatches)
			{
				if (!B.bCastShadow) continue;
				if (GViewClose && !B.bShowInClose) continue;
				const FMeshSlice& S = GStaticSlices[B.MeshId];
				RHICmdList.SetStreamSource(1, GStaticInstVB, B.InstOffset * sizeof(FStaticInstGpu));
				RHICmdList.DrawIndexedPrimitive(GStaticIB, int32(S.VertOffset), 0, S.VertCount, S.IndexOffset, S.IndexCount / 3u, B.InstCount);
			}
		}

		if (bDrawSkinned)
		{
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GShadowSkinnedDecl;
			Init.BoundShaderState.VertexShaderRHI = GShadowSkinnedVS;
			Init.BoundShaderState.PixelShaderRHI = nullptr;
			Init.BlendState = TStaticBlendState<CW_NONE>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_CW>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<true, CF_LessEqual>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FRHIBatchedShaderParameters& VP = RHICmdList.GetScratchShaderParameters();
			VP.SetShaderParameter(0, 0, sizeof(VData), &VData);
			VP.SetShaderResourceViewParameter(1, GBonesSRV);
			RHICmdList.SetBatchedShaderParameters(GShadowSkinnedVS.GetReference(), VP);
			RHICmdList.SetStreamSource(0, GSkinnedVB, 0);

			for (uint32 sm = 0; sm < NumSkinnedSubmeshes; ++sm)
			{
				const FMeshSlice& S = GSkinnedSlices[sm];
				RHICmdList.DrawIndexedPrimitive(GSkinnedIB, int32(S.VertOffset), 0, S.VertCount, S.IndexOffset, S.IndexCount / 3u, NumWalkers);
			}
		}
	}

	static void RenderFrame(float TimeSec)
	{
		if (!GInited) return;
		FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();

		// ---- 1. Compute Camera (exact ThreeBlood orbit(time) / close view) ----
		FVector3f CamEye, CamTgt;
		if (GViewClose)
		{
			const FWalkerDescGpu& W0 = GWalkersCPU[0];
			const float A = W0.Phase + (TimeSec * W0.Speed) / W0.Radius;
			const float WX = cosf(A) * W0.Radius;
			const float WZ = sinf(A) * W0.Radius;
			CamEye = FVector3f(WX + 1.5f, 1.4f, WZ + 2.5f);
			CamTgt = FVector3f(WX, 0.9f, WZ);
		}
		else
		{
			const float A = (TimeSec / 40.0f) * UE_TWO_PI;
			CamEye = FVector3f(cosf(A) * 70.0f, 24.0f + sinf(A * 2.0f) * 4.0f, sinf(A) * 70.0f);
			CamTgt = FVector3f(0.0f, 2.0f, 0.0f);
		}
		const FVector3f CamFwd = SafeNorm(CamTgt - CamEye);
		const FVector3f CamRight = SafeNorm(FVector3f::CrossProduct(CamFwd, FVector3f(0.0f, 1.0f, 0.0f)));
		const FVector3f CamUp = FVector3f::CrossProduct(CamRight, CamFwd);
		const float Aspect = float(GWidth) / float(GHeight);
		const FMat4Col ViewM = M4LookAt(CamEye, CamTgt, FVector3f(0.0f, 1.0f, 0.0f));
		const FMat4Col ProjM = M4Persp01(60.0f, Aspect, 0.1f, 600.0f);
		const FMat4Col ViewProjM = M4Mul(ProjM, ViewM);

		// ---- 2. GPU Compute Pass: Evaluate all 120 walkers' exact 65-bone Walk_Loop skeletons on GPU! ----
		RHICmdList.Transition(FRHITransitionInfo(GBonesUAV, ERHIAccess::SRVMask, ERHIAccess::UAVCompute));
		SetComputePipelineState(RHICmdList, GAnimCS);
		{
			FAnimCSGlobals CSData;
			CSData.TimeParams = FVector4f(TimeSec, WalkDuration, float(NumWalkers), float(StressAssets::NumJoints));
			FRHIBatchedShaderParameters& CP = RHICmdList.GetScratchShaderParameters();
			CP.SetShaderParameter(0, 0, sizeof(CSData), &CSData);
			CP.SetShaderResourceViewParameter(1, GWalkersSRV);
			CP.SetShaderResourceViewParameter(2, GParentsSRV);
			CP.SetShaderResourceViewParameter(3, GIBMsSRV);
			CP.SetShaderResourceViewParameter(4, GTrackDescsSRV);
			CP.SetShaderResourceViewParameter(5, GAnimTimesSRV);
			CP.SetShaderResourceViewParameter(6, GAnimValsSRV);
			CP.SetUAVParameter(7, GBonesUAV);
			RHICmdList.SetBatchedShaderParameters(GAnimCS.GetReference(), CP);
			RHICmdList.DispatchComputeShader(2u, 1u, 1u); // 2 * 64 = 128 threads >= 120 walkers
		}
		RHICmdList.Transition(FRHITransitionInfo(GBonesUAV, ERHIAccess::UAVCompute, ERHIAccess::SRVMask));

		// ---- 3. Shadow Passes (4-cascade 2048^2 CSM) ----
		FMat4Col CascadeVPs[4];
		FMat4Col DynamicVP = M4Ident();

		if (GShadowCache == 0)
		{
			// Full Redraw Every Frame: exact frustum-fitted 4-cascade 2048^2 CSM redrawing all static + dynamic casters
			const float NearSplits[4] = { 0.1f, CASCADE_SPLITS[0], CASCADE_SPLITS[1], CASCADE_SPLITS[2] };
			bool bCascadeNonEmpty[4] = { true, true, true, true };
			for (int32 c = 0; c < 4; ++c)
			{
				float MinWorldY = 0.0f;
				CascadeVPs[c] = ComputeCascadeLightVP(CamEye, CamFwd, CamRight, CamUp, 60.0f, Aspect, NearSplits[c], CASCADE_SPLITS[c], MinWorldY);
				// Max scene height is 12.6m (tallest tree); if all 8 frustum corners lie strictly above 13.0m, 0 receivers exist in this slice
				if (!GViewClose && MinWorldY > 13.0f) bCascadeNonEmpty[c] = false;
			}

			RHICmdList.Transition(FRHITransitionInfo(GShadowAtlasTex, ERHIAccess::SRVGraphics, ERHIAccess::DSVWrite));
			FRHIRenderPassInfo ShadowPass(GShadowAtlasTex, EDepthStencilTargetActions::ClearDepthStencil_StoreDepthStencil);
			RHICmdList.BeginRenderPass(ShadowPass, TEXT("CSMFullRedraw"));
			for (int32 c = 0; c < 4; ++c)
			{
				if (!bCascadeNonEmpty[c]) continue;
				const uint32 Ox = uint32(c & 1) * 2048u;
				const uint32 Oy = uint32((c >> 1) & 1) * 2048u;
				RHICmdList.SetViewport(float(Ox), float(Oy), 0.0f, float(Ox + 2048u), float(Oy + 2048u), 1.0f);
				RHICmdList.SetScissorRect(true, Ox, Oy, Ox + 2048u, Oy + 2048u);
				DrawShadowCasters(RHICmdList, CascadeVPs[c], true, true);
			}
			RHICmdList.EndRenderPass();
			RHICmdList.Transition(FRHITransitionInfo(GShadowAtlasTex, ERHIAccess::DSVWrite, ERHIAccess::SRVGraphics));
		}
		else
		{
			// Static Shadow Cache (matching ThreeBlood): 4x 2048^2 static world cascades rendered once + live 2048^2 dynamic walker shadows every frame!
			for (int32 c = 0; c < 4; ++c) CascadeVPs[c] = GStaticCascadeVP[c];
			if (!GStaticShadowsValid)
			{
				RHICmdList.Transition(FRHITransitionInfo(GShadowAtlasTex, ERHIAccess::SRVGraphics, ERHIAccess::DSVWrite));
				FRHIRenderPassInfo StaticPass(GShadowAtlasTex, EDepthStencilTargetActions::ClearDepthStencil_StoreDepthStencil);
				RHICmdList.BeginRenderPass(StaticPass, TEXT("CSMStaticBake"));
				for (int32 c = 0; c < 4; ++c)
				{
					const uint32 Ox = uint32(c & 1) * 2048u;
					const uint32 Oy = uint32((c >> 1) & 1) * 2048u;
					RHICmdList.SetViewport(float(Ox), float(Oy), 0.0f, float(Ox + 2048u), float(Oy + 2048u), 1.0f);
					RHICmdList.SetScissorRect(true, Ox, Oy, Ox + 2048u, Oy + 2048u);
					DrawShadowCasters(RHICmdList, CascadeVPs[c], true, false);
				}
				RHICmdList.EndRenderPass();
				RHICmdList.Transition(FRHITransitionInfo(GShadowAtlasTex, ERHIAccess::DSVWrite, ERHIAccess::SRVGraphics));
				GStaticShadowsValid = true;
			}

			// Live Dynamic Shadow Map for all 120 walking humanoids every single frame
			DynamicVP = GViewClose
				? ComputeCenteredOrthoLightVP(CamTgt, 12.0f)
				: ComputeCenteredOrthoLightVP(FVector3f(0.0f, 1.0f, 0.0f), 50.0f);

			RHICmdList.Transition(FRHITransitionInfo(GDynShadowTex, ERHIAccess::SRVGraphics, ERHIAccess::DSVWrite));
			FRHIRenderPassInfo DynPass(GDynShadowTex, EDepthStencilTargetActions::ClearDepthStencil_StoreDepthStencil);
			RHICmdList.BeginRenderPass(DynPass, TEXT("DynamicWalkersShadow"));
			RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, 2048.0f, 2048.0f, 1.0f);
			RHICmdList.SetScissorRect(true, 0, 0, 2048, 2048);
			DrawShadowCasters(RHICmdList, DynamicVP, false, true);
			RHICmdList.EndRenderPass();
			RHICmdList.Transition(FRHITransitionInfo(GDynShadowTex, ERHIAccess::DSVWrite, ERHIAccess::SRVGraphics));
		}

		// ---- 4. Main Forward 4x MSAA Pass (hardware MSAA resolve directly into BackBuffer / Output) ----
#if PLATFORM_WASM
		FTextureRHIRef ResolveTarget = RHIGetViewportBackBuffer(GViewport);
#else
		FTextureRHIRef ResolveTarget = GOutputColorTex;
#endif
		FRHIRenderPassInfo MainPass(
			GMsaaColorTex,
			MakeRenderTargetActions(ERenderTargetLoadAction::EClear, ERenderTargetStoreAction::EMultisampleResolve),
			ResolveTarget,
			GMsaaDepthTex,
			EDepthStencilTargetActions::ClearDepthStencil_DontStoreDepthStencil,
			nullptr);
		RHICmdList.BeginRenderPass(MainPass, TEXT("MainForwardMSAA4x"));
		RHICmdList.SetViewport(0.0f, 0.0f, 0.0f, float(GWidth), float(GHeight), 1.0f);
		RHICmdList.SetScissorRect(true, 0, 0, uint32(GWidth), uint32(GHeight));

		FMainPSGlobals PSData;
		for (int32 c = 0; c < 4; ++c) PSData.CascadeVP[c] = CascadeVPs[c];
		PSData.DynamicVP = DynamicVP;
		PSData.CascadeSplits = FVector4f(CASCADE_SPLITS[0], CASCADE_SPLITS[1], CASCADE_SPLITS[2], CASCADE_SPLITS[3]);
		PSData.CamPosMode = FVector4f(CamEye.X, CamEye.Y, CamEye.Z, float(GShadowCache));
		PSData.SunDirInt = FVector4f(GSunDir.X, GSunDir.Y, GSunDir.Z, 3.0f);
		PSData.SunColor = FVector4f(GSunColorLin.X, GSunColorLin.Y, GSunColorLin.Z, 0.0f);
		PSData.AmbColorInt = FVector4f(GAmbColorLin.X, GAmbColorLin.Y, GAmbColorLin.Z, 0.6f);
		PSData.ShadowParams = FVector4f(-0.0005f, 0.05f, 1.0f / 4096.0f, 1.0f / 2048.0f);

		auto BindPS = [&]()
		{
			FRHIBatchedShaderParameters& PP = RHICmdList.GetScratchShaderParameters();
			PP.SetShaderParameter(0, 0, sizeof(PSData), &PSData);
			PP.SetShaderTexture(0, GShadowAtlasTex);
			PP.SetShaderSampler(0, GShadowCompareSampler);
			PP.SetShaderTexture(1, (GShadowCache != 0) ? GDynShadowTex : GShadowAtlasTex);
			RHICmdList.SetBatchedShaderParameters(GMainPS.GetReference(), PP);
		};

		// 4a. Early-Z Front-to-Back: Draw 120 close hero walkers FIRST so hardware HSR/Early-Z skips occluded ground/props!
		{
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GMainSkinnedDecl;
			Init.BoundShaderState.VertexShaderRHI = GMainSkinnedVS;
			Init.BoundShaderState.PixelShaderRHI = GMainPS;
			Init.BlendState = TStaticBlendState<>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_CW>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<true, CF_LessEqual>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			BindPS();
			RHICmdList.SetStreamSource(0, GSkinnedVB, 0);

			// Exact mannequin.glb PBR materials:
			// Submesh 0: M_Main   ([0.8, 0.8, 0.8], rough=0.35, metal=0.0)
			// Submesh 1: M_Joints ([0.045, 0.047, 0.05], rough=0.45, metal=0.6)
			const FVector4f SubMatColRough[2] = {
				FVector4f(0.8f, 0.8f, 0.8f, 0.35f),
				FVector4f(0.045f, 0.047f, 0.05f, 0.45f),
			};
			const float SubMatMetal[2] = { 0.0f, 0.6f };

			for (uint32 sm = 0; sm < NumSkinnedSubmeshes; ++sm)
			{
				FMainSkinnedVSGlobals VData;
				VData.ViewProj = ViewProjM;
				VData.View = ViewM;
				VData.BaseColorRough = SubMatColRough[sm];
				VData.MetalPad = FVector4f(SubMatMetal[sm], 0.0f, 0.0f, 0.0f);
				FRHIBatchedShaderParameters& VP = RHICmdList.GetScratchShaderParameters();
				VP.SetShaderParameter(0, 0, sizeof(VData), &VData);
				VP.SetShaderResourceViewParameter(1, GBonesSRV);
				RHICmdList.SetBatchedShaderParameters(GMainSkinnedVS.GetReference(), VP);

				const FMeshSlice& S = GSkinnedSlices[sm];
				RHICmdList.DrawIndexedPrimitive(GSkinnedIB, int32(S.VertOffset), 0, S.VertCount, S.IndexOffset, S.IndexCount / 3u, NumWalkers);
			}
		}

		// 4b. Static mesh batches (occluders FIRST: Houses, Roofs, Crates, Barrels, Canopies, Trunks, Rocks — and Ground LAST for maximum Early-Z!)
		{
			FGraphicsPipelineStateInitializer Init;
			RHICmdList.ApplyCachedRenderTargets(Init);
			Init.BoundShaderState.VertexDeclarationRHI = GMainStaticDecl;
			Init.BoundShaderState.VertexShaderRHI = GMainStaticVS;
			Init.BoundShaderState.PixelShaderRHI = GMainPS;
			Init.BlendState = TStaticBlendState<>::GetRHI();
			Init.RasterizerState = TStaticRasterizerState<FM_Solid, CM_CW>::GetRHI();
			Init.DepthStencilState = TStaticDepthStencilState<true, CF_LessEqual>::GetRHI();
			Init.PrimitiveType = PT_TriangleList;
			SetGraphicsPipelineState(RHICmdList, Init, 0);

			FMainStaticVSGlobals VData;
			VData.ViewProj = ViewProjM;
			VData.View = ViewM;
			FRHIBatchedShaderParameters& VP = RHICmdList.GetScratchShaderParameters();
			VP.SetShaderParameter(0, 0, sizeof(VData), &VData);
			RHICmdList.SetBatchedShaderParameters(GMainStaticVS.GetReference(), VP);
			BindPS();

			RHICmdList.SetStreamSource(0, GStaticVB, 0);
			// Reverse order: Barrels(7), Crates(6), Roofs(5), Houses(4), Rocks(3), Canopies(2), Trunks(1), Ground(0) LAST!
			for (int32 bi = GStaticBatches.Num() - 1; bi >= 0; --bi)
			{
				const FStaticBatchRange& B = GStaticBatches[bi];
				if (GViewClose && !B.bShowInClose) continue;
				const FMeshSlice& S = GStaticSlices[B.MeshId];
				RHICmdList.SetStreamSource(1, GStaticInstVB, B.InstOffset * sizeof(FStaticInstGpu));
				RHICmdList.DrawIndexedPrimitive(GStaticIB, int32(S.VertOffset), 0, S.VertCount, S.IndexOffset, S.IndexCount / 3u, B.InstCount);
			}
		}

		RHICmdList.EndRenderPass();

#if PLATFORM_WASM
		RHICmdList.EndDrawingViewport(GViewport, FRHIPresentArgs(0, true, false));
		RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread);
#endif
	}
}

#if PLATFORM_WASM
extern "C" EMSCRIPTEN_KEEPALIVE int32 stress_init(int32 Width, int32 Height, int32 ShadowCache, int32 ViewClose)
{
	return InitRenderer(Width, Height, ShadowCache, ViewClose, "#canvas") ? 1 : 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE void stress_frame(float TimeSec)
{
	RenderFrame(TimeSec);
}

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
	return 0;
}
#elif PLATFORM_MAC
static void WritePPM(const char* Path, int32 W, int32 H, const TArray<FColor>& Pixels)
{
	FILE* F = fopen(Path, "wb");
	if (!F) return;
	fprintf(F, "P6\n%d %d\n255\n", W, H);
	TArray<uint8> Row;
	Row.SetNumUninitialized(W * 3);
	for (int32 y = 0; y < H; ++y)
	{
		for (int32 x = 0; x < W; ++x)
		{
			const FColor& C = Pixels[y * W + x];
			Row[x * 3 + 0] = C.R;
			Row[x * 3 + 1] = C.G;
			Row[x * 3 + 2] = C.B;
		}
		fwrite(Row.GetData(), 1, size_t(W * 3), F);
	}
	fclose(F);
}

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
	// Match macOS interactive GUI / Chrome GPU-process QoS so background compiles do not preempt frames
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

	int32 ShadowCache = 1;
	int32 ViewClose = 0;
	int32 NumInFlight = 3;
	double SettleSec = 5.0;
	double ProfileSec = 10.0;
	float FreezeSec = 10.0f;
	bool bCaptureMode = false;
	FString OutPath;

	for (int32 i = 1; i < ArgC; ++i)
	{
		FString A(ArgV[i]);
		if (A == TEXT("--shadow-cache") && i + 1 < ArgC) ShadowCache = FCString::Atoi(ArgV[++i]);
		else if (A == TEXT("--in-flight") && i + 1 < ArgC) NumInFlight = FMath::Clamp(FCString::Atoi(ArgV[++i]), 0, 8);
		else if (A == TEXT("--view") && i + 1 < ArgC) { FString V(ArgV[++i]); ViewClose = V.Equals(TEXT("close"), ESearchCase::IgnoreCase) ? 1 : 0; }
		else if (A == TEXT("--settle") && i + 1 < ArgC) SettleSec = FCString::Atod(ArgV[++i]);
		else if (A == TEXT("--profile") && i + 1 < ArgC) ProfileSec = FCString::Atod(ArgV[++i]);
		else if (A == TEXT("--freeze") && i + 1 < ArgC) FreezeSec = FCString::Atof(ArgV[++i]);
		else if (A == TEXT("--mode") && i + 1 < ArgC) { FString M(ArgV[++i]); bCaptureMode = M.Equals(TEXT("capture"), ESearchCase::IgnoreCase); }
		else if (A == TEXT("--out") && i + 1 < ArgC) OutPath = ArgV[++i];
	}

	if (!InitRenderer(1280, 720, ShadowCache, ViewClose))
	{
		fprintf(stderr, "InitRenderer failed\n");
		return 1;
	}

	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();

	if (bCaptureMode)
	{
		for (int32 f = 0; f < 5; ++f)
		{
			RenderFrame(FreezeSec);
			RHICmdList.EndFrame();
			RHICmdList.ImmediateFlush(EImmediateFlushType::DispatchToRHIThread);
		}
		RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThreadFlushResources);
		TArray<FColor> Pixels;
		RHICmdList.ReadSurfaceData(GOutputColorTex, FIntRect(0, 0, GWidth, GHeight), Pixels, FReadSurfaceDataFlags(RCM_UNorm));
		if (!OutPath.IsEmpty() && Pixels.Num() == GWidth * GHeight)
		{
			WritePPM(TCHAR_TO_UTF8(*OutPath), GWidth, GHeight, Pixels);
		}
		printf("{\"mode\":\"capture\",\"view\":\"%s\",\"shadowCache\":%d,\"pixels\":%d,\"out\":\"%s\"}\n",
			ViewClose ? "close" : "orbit", ShadowCache, Pixels.Num(), TCHAR_TO_UTF8(*OutPath));
		return 0;
	}

	// N-buffered kernel MTLSharedEvent GPU fence ring: Wait() sleeps cleanly in kernel until GPU signals (zero CPU spin!)
	static constexpr int32 MaxInFlight = 8;
	FGPUFenceRHIRef FrameFences[MaxInFlight];
	for (int32 i = 0; i < NumInFlight; ++i)
	{
		FrameFences[i] = RHICreateGPUFence(TEXT("StressFrameFence"));
	}
	uint64 FrameIdx = 0;
	auto WaitAndPrepareFence = [&](int32 Slot)
	{
		if (NumInFlight <= 0) return;
		if (FrameIdx >= uint64(NumInFlight))
		{
			FrameFences[Slot]->Wait(RHICmdList, FRHIGPUMask::All());
		}
		FrameFences[Slot]->Clear();
	};

	// Steady-state uncapped measurement with real MetalRHI frames & kernel-waited GPU pacing
	const double StartT = FPlatformTime::Seconds();
	double SimT = 0.0;
	// Warm-up / settle
	while (FPlatformTime::Seconds() - StartT < SettleSec)
	{
		const int32 Slot = (NumInFlight > 0) ? int32(FrameIdx % uint64(NumInFlight)) : 0;
		WaitAndPrepareFence(Slot);
		RenderFrame(float(SimT));
		if (NumInFlight > 0) RHICmdList.WriteGPUFence(FrameFences[Slot]);
		RHICmdList.EndFrame();
		RHICmdList.ImmediateFlush(EImmediateFlushType::DispatchToRHIThread);
		++FrameIdx;
		SimT = FPlatformTime::Seconds() - StartT;
	}
	RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThreadFlushResources);
	for (int32 i = 0; i < NumInFlight; ++i)
	{
		if (FrameIdx > uint64(i)) FrameFences[i]->Wait(RHICmdList, FRHIGPUMask::All());
		FrameFences[i]->Clear();
	}
	FrameIdx = 0;

	std::vector<double> FrameMs;
	std::vector<double> WaitMs;
	std::vector<double> CpuMs;
	std::vector<double> FlushMs;
	std::vector<double> GpuMs;
	FrameMs.reserve(65536);
	WaitMs.reserve(65536);
	CpuMs.reserve(65536);
	FlushMs.reserve(65536);
	GpuMs.reserve(65536);

	const double ProfStart = FPlatformTime::Seconds();
	double PrevT = ProfStart;
	while (true)
	{
		const double T0 = FPlatformTime::Seconds();
		if (T0 - ProfStart >= ProfileSec) break;
		const int32 Slot = (NumInFlight > 0) ? int32(FrameIdx % uint64(NumInFlight)) : 0;
		WaitAndPrepareFence(Slot);
		const double SubmitStart = FPlatformTime::Seconds();
		RenderFrame(float(T0 - StartT));
		if (NumInFlight > 0) RHICmdList.WriteGPUFence(FrameFences[Slot]);
		const double CpuEnd = FPlatformTime::Seconds();
		RHICmdList.EndFrame();
		RHICmdList.ImmediateFlush(EImmediateFlushType::DispatchToRHIThread);
		const double T1 = FPlatformTime::Seconds();
		++FrameIdx;

		FrameMs.push_back((T1 - PrevT) * 1000.0);
		WaitMs.push_back((SubmitStart - T0) * 1000.0);
		CpuMs.push_back((CpuEnd - SubmitStart) * 1000.0);
		FlushMs.push_back((T1 - CpuEnd) * 1000.0);
		const uint32 GpuCycles = RHIGetGPUFrameCycles(0);
		if (GpuCycles > 0)
		{
			GpuMs.push_back(FPlatformTime::ToMilliseconds(GpuCycles));
		}
		PrevT = T1;
	}
	// Drain final submitted GPU work so wall time includes true GPU completion!
	RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThreadFlushResources);
	for (int32 i = 0; i < NumInFlight; ++i)
	{
		if (FrameIdx > uint64(i))
		{
			FrameFences[i]->Wait(RHICmdList, FRHIGPUMask::All());
		}
		FrameFences[i].SafeRelease();
	}
	const double ProfEnd = FPlatformTime::Seconds();
	const double TotalSec = ProfEnd - ProfStart;
	const double Fps = double(FrameMs.size()) / TotalSec;

	auto Pct = [](std::vector<double>& V, double P) -> double {
		if (V.empty()) return 0.0;
		std::sort(V.begin(), V.end());
		return V[std::min(V.size() - 1, size_t(double(V.size()) * P))];
	};

	const double FrameP50 = Pct(FrameMs, 0.50);
	const double FrameP95 = Pct(FrameMs, 0.95);
	const double WaitP50  = Pct(WaitMs, 0.50);
	const double WaitP95  = Pct(WaitMs, 0.95);
	const double CpuP50   = Pct(CpuMs, 0.50);
	const double CpuP95   = Pct(CpuMs, 0.95);
	const double FlushP50 = Pct(FlushMs, 0.50);
	const double FlushP95 = Pct(FlushMs, 0.95);
	const double GpuP50   = Pct(GpuMs, 0.50);
	const double GpuP95   = Pct(GpuMs, 0.95);

	printf("{\n"
		"  \"arm\": \"ue59-floor0-metal\",\n"
		"  \"adapter\": \"%s\",\n"
		"  \"rhi\": \"%s\",\n"
		"  \"resolution\": \"%dx%d\",\n"
		"  \"msaa\": 4,\n"
		"  \"shadowCache\": %d,\n"
		"  \"inFlight\": %d,\n"
		"  \"frames\": %zu,\n"
		"  \"elapsedSec\": %.3f,\n"
		"  \"fps\": %.2f,\n"
		"  \"frameP50Ms\": %.3f,\n"
		"  \"frameP95Ms\": %.3f,\n"
		"  \"waitP50Ms\": %.3f,\n"
		"  \"waitP95Ms\": %.3f,\n"
		"  \"cpuP50Ms\": %.3f,\n"
		"  \"cpuP95Ms\": %.3f,\n"
		"  \"flushP50Ms\": %.3f,\n"
		"  \"flushP95Ms\": %.3f,\n"
		"  \"gpuP50Ms\": %.3f,\n"
		"  \"gpuP95Ms\": %.3f\n"
		"}\n",
		TCHAR_TO_UTF8(*GRHIAdapterName),
		TCHAR_TO_UTF8(GDynamicRHI->GetName()),
		GWidth, GHeight, ShadowCache, NumInFlight,
		FrameMs.size(), TotalSec, Fps,
		FrameP50, FrameP95, WaitP50, WaitP95, CpuP50, CpuP95, FlushP50, FlushP95, GpuP50, GpuP95);
	fflush(stdout);

	GOutputColorTex.SafeRelease();
	GMsaaColorTex.SafeRelease();
	GMsaaDepthTex.SafeRelease();
	GShadowAtlasTex.SafeRelease();
	GDynShadowTex.SafeRelease();
	GShadowCompareSampler.SafeRelease();
	GAnimCS.SafeRelease();
	GShadowStaticVS.SafeRelease();
	GShadowSkinnedVS.SafeRelease();
	GMainStaticVS.SafeRelease();
	GMainSkinnedVS.SafeRelease();
	GMainPS.SafeRelease();
	GShadowStaticDecl.SafeRelease();
	GShadowSkinnedDecl.SafeRelease();
	GMainStaticDecl.SafeRelease();
	GMainSkinnedDecl.SafeRelease();
	GStaticVB.SafeRelease(); GStaticIB.SafeRelease(); GStaticInstVB.SafeRelease();
	GSkinnedVB.SafeRelease(); GSkinnedIB.SafeRelease();
	GWalkersBuf.SafeRelease(); GParentsBuf.SafeRelease(); GIBMsBuf.SafeRelease();
	GTrackDescsBuf.SafeRelease(); GAnimTimesBuf.SafeRelease(); GAnimValsBuf.SafeRelease(); GBonesBuf.SafeRelease();
	GWalkersSRV.SafeRelease(); GParentsSRV.SafeRelease(); GIBMsSRV.SafeRelease();
	GTrackDescsSRV.SafeRelease(); GAnimTimesSRV.SafeRelease(); GAnimValsSRV.SafeRelease(); GBonesSRV.SafeRelease();
	GBonesUAV.SafeRelease();

	GDynamicRHI->Shutdown();
	delete GDynamicRHI;
	GDynamicRHI = nullptr;
	RequestEngineExit(TEXT("ThreeBloodStressRHI Done"));
	FEngineLoop::AppPreExit();
	FModuleManager::Get().UnloadModulesAtShutdown();
	FEngineLoop::AppExit();
	return 0;
}
#endif
