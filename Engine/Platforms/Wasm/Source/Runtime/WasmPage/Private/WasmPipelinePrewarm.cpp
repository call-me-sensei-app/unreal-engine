// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// UE 5.9 Wasm: record and prewarm the web RHI's render and compute pipelines.
// The web RHI compiles a render pipeline asynchronously at its first draw and skips that draw until the browser has compiled
// it (r.WebGPU.AsyncPipelines), so whatever appears for the first time (a menu, a HUD element, an effect) is missing for a few
// frames: the UI flickers. The RHI can record every pipeline it creates (-WebGPUPipelineRecord) and compile one from such a
// record before it is drawn (WebGPUPipelinePrewarm.h); this file is the driver between the two, for every Wasm game.
//
// Record: run with -WebGPUPipelineRecord. Each new pipeline is logged as "UE_PIPELINE <shader format> <json>", so a harness
//   run's console log holds the list; Engine/Platforms/Wasm/Build/Tools/web/pipeline_list.py merges such logs into
//   <Project>/Build/Wasm/PipelinePrewarm/PipelinePrewarm-<shader format>.jsonl. Once the game is ready the run also logs
//   "UE_PIPELINE_READY <seconds>" on the clock of the records' "t", so the tool can tell how soon after it a use that could
//   not wait for a pipeline came (a record with "sync"), and "UE_PIPELINE_MAP <seconds>" when a map change (a map load or
//   a seamless travel) starts after that.
// Replay: UAT stages those lists loose as <Project>/Content/PipelinePrewarm-<shader format>.jsonl, one per renderer tier (the
//   desktop tier's is fetched only by a desktop-tier player). At the end of engine init, before the startup map loads, the
//   running tier's list is read and each pipeline is rebuilt (shaders from the shader library by hash, states from the
//   recorded values) and handed to the RHI, which compiles it asynchronously during the load.
// PSO cache: the engine's PSO cache files for the running shader format (<Project>/Content/PipelineCaches/<platform>/
//   *_<shader format>*.upipelinecache: the cook's .stable.upipelinecache built from Build/<platform>/PipelineCaches/*.spc, or a
//   recorded cache) are read too and replayed after the list. They name the same shaders and states, but no bind-group
//   layouts, so each such pipeline is built with the layouts its shaders give with nothing bound (FWebGPUPrewarmDesc::
//   bUnboundLayouts); an entry the list already holds is left to the list, whose recorded layouts are exact.
//   -WasmPipelineListToPSOCache writes the list's render pipelines as a PSO cache (<Project>/Saved/PipelineCaches/
//   <Project>_<shader format>.list.upipelinecache), to seed a project's PSO cache from a recorded list.
// Report: every few seconds, the draws skipped because their pipeline was still compiling ("Wasm pipelines: ...").

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "PipelineFileCache.h"
#include "PipelineStateCache.h"
#include "RHI.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "RHIShaderFormatDefinitions.inl"
#include "RenderingThread.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "ShaderCodeLibrary.h"
#include "Engine/World.h"
#include "UObject/UObjectGlobals.h"
#include <atomic>

#if PLATFORM_WASM

#include "WasmPageBridge.h"
#include "WebGPUPipelinePrewarm.h"

DEFINE_LOG_CATEGORY_STATIC(LogWasmPipelines, Log, All);

namespace UE::WasmPage::PipelinePrewarm
{
	static int32 GPrewarm = 1;
	static FAutoConsoleVariableRef CVarPrewarm(
		TEXT("Wasm.PipelinePrewarm"),
		GPrewarm,
		TEXT("1 (default): at the end of engine init, compile the pipelines of the running tier's staged list ")
		TEXT("(<Project>/Content/PipelinePrewarm-<shader format>.jsonl) before their first draw. 0: no prewarm (set it on the command line: ")
		TEXT("-ini:Engine:[ConsoleVariables]:Wasm.PipelinePrewarm=0)"));

	static int32 GPrewarmSplit = 1;
	static FAutoConsoleVariableRef CVarPrewarmSplit(
		TEXT("Wasm.PipelinePrewarmSplit"),
		GPrewarmSplit,
		TEXT("1 (default): the pipelines after a list's {\"after\":\"ready\"} line (the after-ready part pipeline_list.py writes; ")
		TEXT("its docstring has the rule) are ")
		TEXT("queued at the game's ready signal, so they do not compete with the start-up pipelines for the browser's compile ")
		TEXT("threads. 0: the whole list is queued at the end of engine init"));

	static int32 GPrewarmPSOCache = 1;
	static FAutoConsoleVariableRef CVarPrewarmPSOCache(
		TEXT("Wasm.PipelinePrewarmPSOCache"),
		GPrewarmPSOCache,
		TEXT("Which sources the pipeline prewarm reads (with Wasm.PipelinePrewarm=1). 1 (default): the staged list, then the ")
		TEXT("engine's PSO cache files for the running shader format (<Project>/Content/PipelineCaches/<platform>/*.upipelinecache), ")
		TEXT("leaving out the entries the list holds. 0: the list only. 2: the PSO cache only (to measure what it covers by itself)"));

	static int32 GPrewarmBackBuffer = 1;
	static FAutoConsoleVariableRef CVarPrewarmBackBuffer(
		TEXT("Wasm.PipelinePrewarmBackBuffer"),
		GPrewarmBackBuffer,
		TEXT("1 (default): a list line's targets that were the back buffer when it was recorded (\"bb\", a mask by target) take this ")
		TEXT("device's back-buffer format (the browser's canvas format: rgba8unorm on Chrome on Linux and Android, bgra8unorm on ")
		TEXT("Chrome on Windows and macOS, Safari and Firefox), so a list recorded in one format prewarms the pipelines a draw of ")
		TEXT("the other asks for. 0: the recorded formats as they are (the A/B arm and the rollback)"),
		ECVF_RenderThreadSafe);   // read by the replay on the render thread

	static float GReportSeconds = 5.0f;
	static FAutoConsoleVariableRef CVarReportSeconds(
		TEXT("Wasm.PipelineReportSeconds"),
		GReportSeconds,
		TEXT("How often to log draws skipped because their pipeline was still compiling, when that count changed (default 5 s; 0: never)"));

	static FString ShaderFormatName()
	{
		return LegacyShaderPlatformToShaderFormat(GMaxRHIShaderPlatform).ToString();
	}

	static FString ListPath(const FString& ShaderFormat)
	{
		return FPaths::ProjectContentDir() / FString::Printf(TEXT("PipelinePrewarm-%s.jsonl"), *ShaderFormat);
	}

	/** The record's shader hash: the hash's bytes as hex (WebGPUPipelines.cpp HashText) */
	static bool ParseShaderHash(const FString& Hex, FShaderHash& Out)
	{
		if (Hex.Len() != int32(sizeof(FShaderHash)) * 2)
		{
			return false;
		}
		return HexToBytes(Hex, reinterpret_cast<uint8*>(&Out)) == int32(sizeof(FShaderHash));
	}

	static TArray<uint32> Words(const TSharedPtr<FJsonObject>& Line, const TCHAR* Field)
	{
		TArray<uint32> Out;
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (Line->TryGetArrayField(Field, Values))
		{
			for (const TSharedPtr<FJsonValue>& Value : *Values)
			{
				Out.Add(uint32(Value->AsNumber()));
			}
		}
		return Out;
	}

	/** A field holding one array per stage ("layouts", "storage"): stage Stage's numbers */
	static TArray<uint32> StageWords(const TSharedPtr<FJsonObject>& Line, const TCHAR* Field, int32 Stage)
	{
		TArray<uint32> Out;
		const TArray<TSharedPtr<FJsonValue>>* Stages = nullptr;
		if (Line->TryGetArrayField(Field, Stages) && Stages->IsValidIndex(Stage))
		{
			for (const TSharedPtr<FJsonValue>& Value : (*Stages)[Stage]->AsArray())
			{
				Out.Add(uint32(Value->AsNumber()));
			}
		}
		return Out;
	}

	static void AddStoragePairs(const TArray<uint32>& Flat, TArray<TPair<uint32, uint32>>& Out)
	{
		for (int32 Index = 0; Index + 1 < Flat.Num(); Index += 2)
		{
			Out.Add({ Flat[Index], Flat[Index + 1] });
		}
	}

	struct FCounts
	{
		int32 Render = 0, Compute = 0, MissingShader = 0, Unusable = 0;
		/** PSO cache entries: queued, already in the list, shaders not in this build, and left out (compute, or stages and
		 *  states the web RHI has no pipeline for) */
		int32 PSORender = 0, PSODuplicate = 0, PSOMissingShader = 0, PSOUnusable = 0;
		/** The list's pipelines by content (DescKey), so the PSO cache leaves those to the list's exact layouts */
		TSet<uint32> Keys;
		/** -WasmPipelineListToPSOCache: the list's render pipelines as PSO cache entries, written after the replay */
		TSet<FPipelineCacheFileFormatPSO> Exported;
		/** The running back buffer's WGPUTextureFormat (WebGPUBackBufferFormat), read once per part; and the render lines whose
		 *  back-buffer targets ("bb") were recorded in another format and were mapped to it, those recorded in this format, and
		 *  those with no "bb" (a list recorded before it: replayed with the recorded formats) */
		uint32 BackBufferFormat = 0;
		int32 BackBufferMapped = 0, BackBufferSame = 0, BackBufferUnmarked = 0;
	};

	/** A recorded color target's format on this device: a target the record marks as the back buffer (bit Target of its "bb")
	 *  takes the device's back-buffer format (0: unknown, the recorded one stays); every other target keeps its recorded format */
	constexpr uint32 ReplayTargetFormat(uint32 Recorded, uint32 BackBufferTargets, int32 Target, uint32 DeviceBackBuffer)
	{
		return Target >= 0 && Target < 32 && (BackBufferTargets & (1u << Target)) != 0 && DeviceBackBuffer != 0 ? DeviceBackBuffer : Recorded;
	}
	// WGPUTextureFormat_RGBA8Unorm 0x16 (Chrome on Linux and Android), WGPUTextureFormat_BGRA8Unorm 0x1B (Windows, macOS, Safari,
	// Firefox), WGPUTextureFormat_RGBA16Float 0x28 (an off-screen target): only the marked target is mapped, in either direction
	static_assert(ReplayTargetFormat(0x16, 1u, 0, 0x1B) == 0x1B && ReplayTargetFormat(0x1B, 1u, 0, 0x16) == 0x16
		&& ReplayTargetFormat(0x16, 1u, 0, 0x16) == 0x16 && ReplayTargetFormat(0x16, 0u, 0, 0x1B) == 0x16
		&& ReplayTargetFormat(0x28, 2u, 0, 0x1B) == 0x28 && ReplayTargetFormat(0x16, 2u, 1, 0x1B) == 0x1B
		&& ReplayTargetFormat(0x16, 1u, 0, 0) == 0x16 && ReplayTargetFormat(0x16, ~0u, 40, 0x1B) == 0x16,
		"a replayed target takes the device's back-buffer format only where the record marks it as the back buffer (UE-413628)");

	/** A WGPUTextureFormat back to a pixel format (and the sRGB flag) that the RHI gives it: the first in EPixelFormat order,
	 *  which WebGPUTextureFormatFor maps to the same format again */
	static bool PixelFormatFor(uint32 Format, EPixelFormat& OutFormat, ETextureCreateFlags& OutFlags)
	{
		static const TMap<uint32, TPair<EPixelFormat, ETextureCreateFlags>> Inverse = []()
		{
			TMap<uint32, TPair<EPixelFormat, ETextureCreateFlags>> Map;
			for (int32 Pixel = 1; Pixel < PF_MAX; ++Pixel)
			{
				for (const ETextureCreateFlags Flags : { TexCreate_None, TexCreate_SRGB })
				{
					const uint32 Mapped = WebGPUTextureFormatFor(EPixelFormat(Pixel), Flags);
					if (Mapped != 0 && !Map.Contains(Mapped))
					{
						Map.Add(Mapped, { EPixelFormat(Pixel), Flags });
					}
				}
			}
			return Map;
		}();
		if (Format == 0)
		{
			OutFormat = PF_Unknown;
			OutFlags = TexCreate_None;
			return true;
		}
		const TPair<EPixelFormat, ETextureCreateFlags>* Found = Inverse.Find(Format);
		if (Found)
		{
			OutFormat = Found->Key;
			OutFlags = Found->Value;
		}
		return Found != nullptr;
	}

	/** -WasmPipelineListToPSOCache: one of the list's render pipelines as the engine's PSO cache holds it (the layouts are lost:
	 *  the PSO cache has none), so the list can seed a project's PSO cache and the PSO cache path can be measured against it */
	static void ExportToPSOCache(const FShaderHash& VS, const FShaderHash& PS, EPrimitiveType PrimitiveType, const FVertexDeclarationElementList& Elements,
		const FBlendStateInitializerRHI& Blend, const FRasterizerStateInitializerRHI& Raster, const FDepthStencilStateInitializerRHI& Depth,
		const FWebGPUPrewarmDesc& Desc, FCounts& Counts)
	{
		FPipelineCacheFileFormatPSO PSO;
		PSO.Type = FPipelineCacheFileFormatPSO::DescriptorType::Graphics;
		FPipelineCacheFileFormatPSO::GraphicsDescriptor& G = PSO.GraphicsDesc;
		G.VertexShader = VS;
		G.FragmentShader = PS;
		G.GeometryShader = FShaderHash();
		G.MeshShader = FShaderHash();
		G.AmplificationShader = FShaderHash();
		G.VertexDescriptor = Elements;
		FPipelineCacheFileFormatPSO::SortVertexElements(G.VertexDescriptor);   // as the engine stores them
		G.BlendState = Blend;
		G.RasterizerState = Raster;
		G.DepthStencilState = Depth;
		for (int32 Target = 0; Target < MaxSimultaneousRenderTargets; ++Target)
		{
			G.RenderTargetFormats[Target] = PF_Unknown;
			G.RenderTargetFlags[Target] = TexCreate_None;
			if (Desc.ColorFormats.IsValidIndex(Target) && !PixelFormatFor(Desc.ColorFormats[Target], G.RenderTargetFormats[Target], G.RenderTargetFlags[Target]))
			{
				return;   // a format with no pixel format: not exported
			}
		}
		G.RenderTargetsActive = uint32(FMath::Min(Desc.ColorFormats.Num(), int32(MaxSimultaneousRenderTargets)));
		G.MSAASamples = Desc.SampleCount;
		if (!PixelFormatFor(Desc.DepthFormat, G.DepthStencilFormat, G.DepthStencilFlags))
		{
			return;
		}
		G.DepthLoad = ERenderTargetLoadAction::ENoAction;
		G.StencilLoad = ERenderTargetLoadAction::ENoAction;
		G.DepthStore = ERenderTargetStoreAction::ENoAction;
		G.StencilStore = ERenderTargetStoreAction::ENoAction;
		G.PrimitiveType = PrimitiveType;
		G.SubpassHint = 0;
		G.SubpassIndex = 0;
		G.MultiViewCount = 0;
		G.bHasFragmentDensityAttachment = false;
		G.bAllowVariableRateShading = false;
		G.ShadingRate = EVRSShadingRate::VRSSR_1x1;
		G.bDepthBounds = false;
		Counts.Exported.Add(PSO);
	}

	/** A pipeline's content as the RHI keys it, less the layouts (which the PSO cache does not hold): the shaders, the states,
	 *  the vertex elements (in the RHI's hash order: stream, offset, attribute), the primitive type and the pass formats */
	static uint32 DescKey(const FShaderHash& VS, const FShaderHash& PS, EPrimitiveType PrimitiveType, const FVertexDeclarationElementList& Elements,
		const FBlendStateInitializerRHI& Blend, const FRasterizerStateInitializerRHI& Raster, const FDepthStencilStateInitializerRHI& Depth,
		const FWebGPUPrewarmDesc& Desc)
	{
		uint32 Key = FCrc::MemCrc32(&VS, sizeof(VS));
		Key = FCrc::MemCrc32(&PS, sizeof(PS), Key);
		const uint32 Words[6] = { uint32(PrimitiveType), GetTypeHash(Blend), GetTypeHash(Raster), GetTypeHash(Depth), Desc.DepthFormat, Desc.SampleCount };
		Key = FCrc::MemCrc32(Words, sizeof(Words), Key);
		Key = FCrc::MemCrc32(Desc.ColorFormats.GetData(), Desc.ColorFormats.Num() * sizeof(uint32), Key);
		FVertexDeclarationElementList Sorted = Elements;
		Sorted.Sort([](const FVertexElement& A, const FVertexElement& B)
		{
			if (A.StreamIndex != B.StreamIndex) { return A.StreamIndex < B.StreamIndex; }
			if (A.Offset != B.Offset) { return A.Offset < B.Offset; }
			return A.AttributeIndex < B.AttributeIndex;
		});
		for (const FVertexElement& E : Sorted)
		{
			const uint32 Element[6] = { E.StreamIndex, E.Offset, uint32(E.Type), E.AttributeIndex, E.Stride, E.bUseInstanceIndex };
			Key = FCrc::MemCrc32(Element, sizeof(Element), Key);
		}
		return Key;
	}

	/** Render thread: one recorded render pipeline rebuilt and handed to the RHI */
	static void PrewarmRender(const TSharedPtr<FJsonObject>& Line, FCounts& Counts)
	{
		FShaderHash VSHash, PSHash;
		if (!ParseShaderHash(Line->GetStringField(TEXT("vs")), VSHash))
		{
			++Counts.Unusable;
			return;
		}
		FWebGPUPrewarmDesc Desc;
		FVertexShaderRHIRef VS = FShaderCodeLibrary::CreateVertexShader(GMaxRHIShaderPlatform, VSHash);
		FPixelShaderRHIRef PS;
		const FString PSHex = Line->GetStringField(TEXT("ps"));
		if (!PSHex.IsEmpty())
		{
			if (!ParseShaderHash(PSHex, PSHash))
			{
				++Counts.Unusable;
				return;
			}
			PS = FShaderCodeLibrary::CreatePixelShader(GMaxRHIShaderPlatform, PSHash);
		}
		if (!VS || (!PSHex.IsEmpty() && !PS))
		{
			++Counts.MissingShader;   // not in this build's shader library (the list is from an older cook)
			return;
		}

		FVertexDeclarationElementList Elements;
		const TArray<TSharedPtr<FJsonValue>>* ElementValues = nullptr;
		if (Line->TryGetArrayField(TEXT("elements"), ElementValues))
		{
			for (const TSharedPtr<FJsonValue>& Value : *ElementValues)
			{
				const TArray<TSharedPtr<FJsonValue>>& E = Value->AsArray();
				if (E.Num() >= 6)
				{
					Elements.Add(FVertexElement(uint8(E[0]->AsNumber()), uint8(E[1]->AsNumber()), EVertexElementType(int32(E[2]->AsNumber())),
						uint8(E[3]->AsNumber()), uint16(E[4]->AsNumber()), E[5]->AsNumber() != 0));
				}
			}
		}

		FGraphicsPipelineStateInitializer& Init = Desc.Init;
		Init.BoundShaderState.VertexDeclarationRHI = PipelineStateCache::GetOrCreateVertexDeclaration(Elements);
		Init.BoundShaderState.VertexShaderRHI = VS;
		Init.BoundShaderState.PixelShaderRHI = PS;
		Init.PrimitiveType = EPrimitiveType(int32(Line->GetNumberField(TEXT("prim"))));

		// The states from the recorded values (the RHI keys pipelines by state content, so equal states meet the draw's)
		const TArray<uint32> Blend = Words(Line, TEXT("blend"));
		FBlendStateInitializerRHI BlendInit;
		if (Blend.Num() >= 2 + 7 * MaxSimultaneousRenderTargets)
		{
			BlendInit.bUseIndependentRenderTargetBlendStates = Blend[0] != 0;
			BlendInit.bUseAlphaToCoverage = Blend[1] != 0;
			for (int32 Target = 0; Target < MaxSimultaneousRenderTargets; ++Target)
			{
				const uint32* T = &Blend[2 + 7 * Target];
				FBlendStateInitializerRHI::FRenderTarget& RT = BlendInit.RenderTargets[Target];
				RT.ColorBlendOp = EBlendOperation(T[0]);
				RT.ColorSrcBlend = EBlendFactor(T[1]);
				RT.ColorDestBlend = EBlendFactor(T[2]);
				RT.AlphaBlendOp = EBlendOperation(T[3]);
				RT.AlphaSrcBlend = EBlendFactor(T[4]);
				RT.AlphaDestBlend = EBlendFactor(T[5]);
				RT.ColorWriteMask = EColorWriteMask(T[6]);
			}
		}
		FBlendStateRHIRef BlendState = RHICreateBlendState(BlendInit);

		FRasterizerStateInitializerRHI RasterInit;
		const TArray<TSharedPtr<FJsonValue>>* Raster = nullptr;
		if (Line->TryGetArrayField(TEXT("raster"), Raster) && Raster->Num() >= 6)
		{
			RasterInit.FillMode = ERasterizerFillMode(int32((*Raster)[0]->AsNumber()));
			RasterInit.CullMode = ERasterizerCullMode(int32((*Raster)[1]->AsNumber()));
			RasterInit.DepthClipMode = ERasterizerDepthClipMode(int32((*Raster)[2]->AsNumber()));
			RasterInit.bAllowMSAA = (*Raster)[3]->AsNumber() != 0;
			RasterInit.DepthBias = float((*Raster)[4]->AsNumber());
			RasterInit.SlopeScaleDepthBias = float((*Raster)[5]->AsNumber());
		}
		FRasterizerStateRHIRef RasterState = RHICreateRasterizerState(RasterInit);

		FDepthStencilStateInitializerRHI DepthInit;
		const TArray<uint32> DS = Words(Line, TEXT("ds"));
		if (DS.Num() >= 14)
		{
			DepthInit.bEnableDepthWrite = DS[0] != 0;
			DepthInit.DepthTest = ECompareFunction(DS[1]);
			DepthInit.bEnableFrontFaceStencil = DS[2] != 0;
			DepthInit.FrontFaceStencilTest = ECompareFunction(DS[3]);
			DepthInit.FrontFaceStencilFailStencilOp = EStencilOp(DS[4]);
			DepthInit.FrontFaceDepthFailStencilOp = EStencilOp(DS[5]);
			DepthInit.FrontFacePassStencilOp = EStencilOp(DS[6]);
			DepthInit.bEnableBackFaceStencil = DS[7] != 0;
			DepthInit.BackFaceStencilTest = ECompareFunction(DS[8]);
			DepthInit.BackFaceStencilFailStencilOp = EStencilOp(DS[9]);
			DepthInit.BackFaceDepthFailStencilOp = EStencilOp(DS[10]);
			DepthInit.BackFacePassStencilOp = EStencilOp(DS[11]);
			DepthInit.StencilReadMask = uint8(DS[12]);
			DepthInit.StencilWriteMask = uint8(DS[13]);
		}
		FDepthStencilStateRHIRef DepthState = RHICreateDepthStencilState(DepthInit);

		Init.BlendState = BlendState;
		Init.RasterizerState = RasterState;
		Init.DepthStencilState = DepthState;

		for (const uint32 Format : Words(Line, TEXT("colors")))
		{
			Desc.ColorFormats.Add(Format);
		}
		// The targets that were the back buffer take this device's back-buffer format: the recording drew them in its browser's
		// canvas format, and a draw here asks for its own (UE-413628). Before the key, so the PSO cache's dedup sees the same
		int32 BackBufferTargets = 0;
		bool bMapped = false;
		const TArray<uint32, TInlineAllocator<8>> RecordedColors = Desc.ColorFormats;
		if (!Line->TryGetNumberField(TEXT("bb"), BackBufferTargets))
		{
			++Counts.BackBufferUnmarked;
		}
		else if (GPrewarmBackBuffer != 0 && Counts.BackBufferFormat != 0)
		{
			for (int32 Target = 0; Target < Desc.ColorFormats.Num(); ++Target)
			{
				const uint32 Format = ReplayTargetFormat(Desc.ColorFormats[Target], uint32(BackBufferTargets), Target, Counts.BackBufferFormat);
				bMapped |= Format != Desc.ColorFormats[Target];
				Desc.ColorFormats[Target] = Format;
			}
			++(bMapped ? Counts.BackBufferMapped : Counts.BackBufferSame);
		}
		Desc.DepthFormat = uint32(Line->GetNumberField(TEXT("depth")));
		Desc.SampleCount = FMath::Max(1u, uint32(Line->GetNumberField(TEXT("samples"))));
		const TArray<uint32> Signatures = Words(Line, TEXT("sig"));
		for (int32 Stage = 0; Stage < 2; ++Stage)
		{
			Desc.Signatures[Stage] = Signatures.IsValidIndex(Stage) ? Signatures[Stage] : 0u;
			Desc.LayoutWords[Stage] = StageWords(Line, TEXT("layouts"), Stage);
			AddStoragePairs(StageWords(Line, TEXT("storage"), Stage), Desc.StorageFormats[Stage]);
		}
		Counts.Keys.Add(DescKey(VSHash, PSHash, Init.PrimitiveType, Elements, BlendInit, RasterInit, DepthInit, Desc));
		static const bool bExport = FParse::Param(FCommandLine::Get(), TEXT("WasmPipelineListToPSOCache"));
		if (bExport)
		{
			ExportToPSOCache(VSHash, PSHash, Init.PrimitiveType, Elements, BlendInit, RasterInit, DepthInit, Desc, Counts);
		}
		// The prewarm keeps the shaders and states alive until the RHI's executor has run it
		WebGPUPrewarmRenderPipeline(Desc);
		++Counts.Render;
		if (bMapped)
		{
			// The same pipeline may also draw with only some of the marked targets on the back buffer, or none (a key does not say
			// which target is the back buffer, and a list keeps one line per key with its records' masks combined): each such
			// combination is prewarmed too, the recorded formats included. Up to 3 marked targets (8 combinations); past that,
			// only the recorded formats
			const uint32 Marked = uint32(BackBufferTargets);
			const bool bEachCombination = FMath::CountBits(Marked) <= 3;
			TArray<TArray<uint32, TInlineAllocator<8>>, TInlineAllocator<8>> Made;
			Made.Add(Desc.ColorFormats);
			uint32 Sub = Marked;
			do
			{
				Sub = (Sub - 1) & Marked;   // the next smaller combination of the marked targets, down to none
				if (!bEachCombination && Sub != 0)
				{
					continue;
				}
				for (int32 Target = 0; Target < RecordedColors.Num(); ++Target)
				{
					Desc.ColorFormats[Target] = ReplayTargetFormat(RecordedColors[Target], Sub, Target, Counts.BackBufferFormat);
				}
				if (!Made.Contains(Desc.ColorFormats))
				{
					Made.Add(Desc.ColorFormats);
					Counts.Keys.Add(DescKey(VSHash, PSHash, Init.PrimitiveType, Elements, BlendInit, RasterInit, DepthInit, Desc));
					WebGPUPrewarmRenderPipeline(Desc);
					++Counts.Render;
				}
			}
			while (Sub != 0);
		}
	}

	/** Render thread: one graphics entry of the engine's PSO cache handed to the RHI with unbound layouts, unless the list
	 *  holds the same pipeline */
	static void PrewarmFromPSOCache(const FPipelineCacheFileFormatPSO& PSO, FCounts& Counts)
	{
		const FPipelineCacheFileFormatPSO::GraphicsDescriptor& G = PSO.GraphicsDesc;
		// The web RHI makes render pipelines of a vertex and an optional pixel shader, without multiview or variable rate shading
		if (PSO.Type != FPipelineCacheFileFormatPSO::DescriptorType::Graphics || G.VertexShader.IsZero() || !G.GeometryShader.IsZero()
			|| !G.MeshShader.IsZero() || !G.AmplificationShader.IsZero() || G.MultiViewCount > 1 || G.RenderTargetsActive > uint32(MaxSimultaneousRenderTargets))
		{
			++Counts.PSOUnusable;
			return;
		}
		FWebGPUPrewarmDesc Desc;
		Desc.bUnboundLayouts = true;
		for (uint32 Target = 0; Target < G.RenderTargetsActive; ++Target)
		{
			const uint32 Format = WebGPUTextureFormatFor(G.RenderTargetFormats[Target], G.RenderTargetFlags[Target]);
			if (Format == 0)
			{
				++Counts.PSOUnusable;   // a target format the device has no texture format for: no draw has this pass
				return;
			}
			Desc.ColorFormats.Add(Format);
		}
		Desc.DepthFormat = WebGPUTextureFormatFor(G.DepthStencilFormat, G.DepthStencilFlags);
		Desc.SampleCount = FMath::Max(1u, G.MSAASamples);
		const FBlendStateInitializerRHI& BlendInit = G.BlendState;
		const FRasterizerStateInitializerRHI RasterInit = G.RasterizerState;
		const FDepthStencilStateInitializerRHI& DepthInit = G.DepthStencilState;
		bool bAlreadySet = false;
		Counts.Keys.Add(DescKey(G.VertexShader, G.FragmentShader, G.PrimitiveType, G.VertexDescriptor, BlendInit, RasterInit, DepthInit, Desc), &bAlreadySet);
		if (bAlreadySet)
		{
			++Counts.PSODuplicate;   // the list's line has the recorded layouts
			return;
		}

		FVertexShaderRHIRef VS = FShaderCodeLibrary::CreateVertexShader(GMaxRHIShaderPlatform, G.VertexShader);
		FPixelShaderRHIRef PS = G.FragmentShader.IsZero() ? FPixelShaderRHIRef() : FShaderCodeLibrary::CreatePixelShader(GMaxRHIShaderPlatform, G.FragmentShader);
		if (!VS || (!G.FragmentShader.IsZero() && !PS))
		{
			++Counts.PSOMissingShader;   // not in this build's shader library (a cache from another cook)
			return;
		}
		FGraphicsPipelineStateInitializer& Init = Desc.Init;
		Init.BoundShaderState.VertexDeclarationRHI = PipelineStateCache::GetOrCreateVertexDeclaration(G.VertexDescriptor);
		Init.BoundShaderState.VertexShaderRHI = VS;
		Init.BoundShaderState.PixelShaderRHI = PS;
		Init.PrimitiveType = G.PrimitiveType;
		Init.BlendState = RHICreateBlendState(BlendInit);
		Init.RasterizerState = RHICreateRasterizerState(RasterInit);
		Init.DepthStencilState = RHICreateDepthStencilState(DepthInit);
		WebGPUPrewarmRenderPipeline(Desc);
		++Counts.PSORender;
	}

	/** Render thread: one recorded compute pipeline rebuilt and handed to the RHI */
	static void PrewarmCompute(const TSharedPtr<FJsonObject>& Line, FCounts& Counts)
	{
		FShaderHash CSHash;
		if (!ParseShaderHash(Line->GetStringField(TEXT("cs")), CSHash))
		{
			++Counts.Unusable;
			return;
		}
		FWebGPUComputePrewarmDesc Desc;
		Desc.Shader = FShaderCodeLibrary::CreateComputeShader(GMaxRHIShaderPlatform, CSHash);
		if (!Desc.Shader)
		{
			++Counts.MissingShader;
			return;
		}
		Desc.Signature = uint32(Line->GetNumberField(TEXT("sig")));
		Desc.LayoutWords = Words(Line, TEXT("layout"));
		AddStoragePairs(Words(Line, TEXT("storage")), Desc.StorageFormats);
		WebGPUPrewarmComputePipeline(Desc);
		++Counts.Compute;
	}

	/** The list being replayed: parsed at the end of engine init, its shaders preloaded, built a few frames later */
	struct FReplay
	{
		FString ShaderFormat;
		TArray<TSharedPtr<FJsonObject>> Lines;
		TArray<FShaderHash> Preloaded;   // each holds a preload reference until the pipelines are built
		int32 OtherLevers = 0;
		double StartSeconds = 0.0;
		TArray<FPipelineCacheFileFormatPSO> PSOs;   // the PSO cache files' graphics entries, replayed after the list
		int32 PSOFiles = 0;
	};
	/** The parts queued, each counted by its render command once its lines are handed over: the RHI's prewarm statistics are
	 *  logged once every prewarm handed over has run and none is compiling, and again for a part counted since. A count, not a
	 *  flag, so a part handed over while the game thread logs the statistics gets its own later line */
	static std::atomic<int32> GPrewarmPartsQueued{0};
	static int32 GPrewarmPartsSummarized = 0;   // game thread
	/** Set when PSO cache entries were queued: the statistics are logged once more later, with how many a draw has used */
	static std::atomic<bool> GPSOCacheQueued{false};
	static double GPSOStatsAt = 0.0;   // game thread
	static int32 GFramesSinceQueued = 0;   // game thread
	/** The list's lines after its {"after":"ready"} line, queued at the ready signal (Wasm.PipelinePrewarmSplit); game thread */
	static TArray<FString> GAfterReady;
	/** The list is split, even with nothing after its {"after":"ready"} line: the PSO cache and the -WasmPipelineListToPSOCache
	 *  export go with the after-ready part, at the ready signal; game thread */
	static bool GSplitPending = false;
	static double GListStartSeconds = 0.0;
	/** Render thread, across the start-up and after-ready parts: the keys queued so far (a PSO cache entry the list holds is
	 *  left to the list) and the pipelines -WasmPipelineListToPSOCache exports (written once, with the last part) */
	static TSet<uint32> GQueuedKeys;
	static TSet<FPipelineCacheFileFormatPSO> GExported;

	static void PreloadShaderHash(const FShaderHash& Hash, FReplay& Replay, TSet<FShaderHash>& Seen)
	{
		if (!Hash.IsZero() && !Seen.Contains(Hash))
		{
			Seen.Add(Hash);
			// The shader library creates a shader only from a preloaded group (FIoStoreShaderCodeArchive::CreateShader); a
			// material's shader map preloads its groups, a pipeline rebuilt by hash has to do it itself
			if (FShaderCodeLibrary::ContainsShaderCode(Hash) && FShaderCodeLibrary::PreloadShader(Hash, nullptr))
			{
				Replay.Preloaded.Add(Hash);
			}
		}
	}

	static void PreloadHash(const FString& Hex, FReplay& Replay, TSet<FShaderHash>& Seen)
	{
		FShaderHash Hash;
		if (!Hex.IsEmpty() && ParseShaderHash(Hex, Hash))
		{
			PreloadShaderHash(Hash, Replay, Seen);
		}
	}

	/** The engine's PSO cache files for this shader format: the cook's stable caches and recorded ones, as UAT stages them */
	static void LoadPSOCaches(FReplay& Replay, TSet<FShaderHash>& Seen)
	{
		const FString Dir = FPaths::ProjectContentDir() / TEXT("PipelineCaches") / ANSI_TO_TCHAR(FPlatformProperties::IniPlatformName());
		TArray<FString> Files;
		IFileManager::Get().FindFiles(Files, *(Dir / TEXT("*.upipelinecache")), true, false);
		// The names the cook and this driver write, also opened directly: a loose file served by the page's fetch backend may be
		// missing from a directory listing
		for (const TCHAR* Library : { FApp::GetProjectName(), TEXT("Global") })
		{
			for (const TCHAR* Kind : { TEXT("stable"), TEXT("list") })
			{
				const FString Name = FString::Printf(TEXT("%s_%s.%s.upipelinecache"), Library, *Replay.ShaderFormat, Kind);
				if (!Files.Contains(Name) && IFileManager::Get().FileExists(*(Dir / Name)))
				{
					Files.Add(Name);
				}
			}
		}
		Files.Sort();
		const FString FormatTag = TEXT("_") + Replay.ShaderFormat;
		TSet<FPipelineCacheFileFormatPSO> PSOs;
		for (const FString& File : Files)
		{
			// <library>_<shader format>.stable.upipelinecache (the cook), or a recorded cache named for its shader format
			const int32 At = File.Find(FormatTag, ESearchCase::CaseSensitive);
			const TCHAR After = At != INDEX_NONE && At + FormatTag.Len() < File.Len() ? File[At + FormatTag.Len()] : TCHAR('_');
			if (At == INDEX_NONE || FChar::IsAlnum(After) || After == TCHAR('_'))
			{
				continue;   // another shader format (SF_WEBGPU_ES3_1 against SF_WEBGPU_SM5 and so on)
			}
			if (FPipelineFileCacheManager::LoadPipelineFileCacheInto(Dir / File, PSOs))
			{
				++Replay.PSOFiles;
			}
		}
		Replay.PSOs.Reserve(PSOs.Num());
		for (const FPipelineCacheFileFormatPSO& PSO : PSOs)
		{
			if (PSO.Type == FPipelineCacheFileFormatPSO::DescriptorType::Graphics)
			{
				PreloadShaderHash(PSO.GraphicsDesc.VertexShader, Replay, Seen);
				PreloadShaderHash(PSO.GraphicsDesc.FragmentShader, Replay, Seen);
			}
			Replay.PSOs.Add(PSO);
		}
	}

	static bool IsAfterReadyLine(const FString& Text)
	{
		return Text.Contains(TEXT("\"after\":\"ready\""));
	}

	/** Parses the list's lines into the replay and starts reading their shaders */
	static void AddListLines(const TArray<FString>& Texts, FReplay& Replay, TSet<FShaderHash>& Seen)
	{
		for (const FString& Text : Texts)
		{
			TSharedPtr<FJsonObject> Line;
			if (Text.IsEmpty() || IsAfterReadyLine(Text) || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Line) || !Line.IsValid())
			{
				continue;
			}
			// A line recorded under other submit levers has other layouts (WebGPUPipelines.cpp LeverSet); the default set is ""
			FString Levers;
			if (Line->TryGetStringField(TEXT("levers"), Levers) && !Levers.IsEmpty())
			{
				++Replay.OtherLevers;
				continue;
			}
			PreloadHash(Line->GetStringField(Line->HasField(TEXT("cs")) ? TEXT("cs") : TEXT("vs")), Replay, Seen);
			if (!Line->HasField(TEXT("cs")))
			{
				PreloadHash(Line->GetStringField(TEXT("ps")), Replay, Seen);
			}
			Replay.Lines.Add(MoveTemp(Line));
		}
	}

	/** Has the render thread queue the replay's pipelines. Part ("start-up" or "after-ready") names them in the log; bLast: no
	 *  part follows, so the -WasmPipelineListToPSOCache export is written now */
	static void QueueReplay(TUniquePtr<FReplay> Replay, const TCHAR* Part, bool bLast)
	{
		GFramesSinceQueued = 0;
		// Built on the render thread right away: the startup map loads on the game thread next, with no frame in between, so
		// the render thread waits for the shader reads while the game thread loads the map, and the browser compiles the
		// pipelines during the load
		ENQUEUE_RENDER_COMMAND(WasmPipelinePrewarm)([Replay = MoveTemp(Replay), Part, bLast](FRHICommandListImmediate&)
		{
			const double Start = FPlatformTime::Seconds();
			FCounts Counts;
			Counts.BackBufferFormat = WebGPUBackBufferFormat();
			Counts.Keys = MoveTemp(GQueuedKeys);
			Counts.Exported = MoveTemp(GExported);
			for (const TSharedPtr<FJsonObject>& Line : Replay->Lines)
			{
				if (Line->HasField(TEXT("cs")))
				{
					PrewarmCompute(Line, Counts);
				}
				else
				{
					PrewarmRender(Line, Counts);
				}
			}
			for (const FPipelineCacheFileFormatPSO& PSO : Replay->PSOs)
			{
				PrewarmFromPSOCache(PSO, Counts);
			}
			if (bLast && Counts.Exported.Num() > 0)
			{
				// <Project>/Saved/PipelineCaches/<Project>_<shader format>.list.upipelinecache: staged in Content/PipelineCaches/<platform>/
				// it is read as a PSO cache; ShaderPipelineCacheTools expands it with the cook's stable keys into a .spc
				const FString Out = FPaths::ProjectSavedDir() / TEXT("PipelineCaches") / FString::Printf(TEXT("%s_%s.list.upipelinecache"), FApp::GetProjectName(), *Replay->ShaderFormat);
				const bool bSaved = FPipelineFileCacheManager::SavePipelineFileCacheFrom(FEngineVersion::Current().GetChangelist(), GMaxRHIShaderPlatform, Out, Counts.Exported);
				UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipeline prewarm: %d of the list's render pipelines written as a PSO cache to %s%s"),
					Counts.Exported.Num(), *Out, bSaved ? TEXT("") : TEXT(" (failed)"));
			}
			GQueuedKeys = MoveTemp(Counts.Keys);
			if (!bLast)
			{
				GExported = MoveTemp(Counts.Exported);
			}
			// The pipelines hold their shaders now; the library keeps them as long as something does
			for (const FShaderHash& Hash : Replay->Preloaded)
			{
				FShaderCodeLibrary::ReleasePreloadedShader(Hash);
			}
			UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipeline prewarm: %s: %d render and %d compute %s pipelines queued in %.1f ms, %.2f s after engine init (%d shaders not in this build, %d unusable lines, %d lines under other levers)"),
				*Replay->ShaderFormat, Counts.Render, Counts.Compute, Part, (FPlatformTime::Seconds() - Start) * 1000.0, FPlatformTime::Seconds() - Replay->StartSeconds,
				Counts.MissingShader, Counts.Unusable, Replay->OtherLevers);
			if (Counts.Render > 0)
			{
				UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipeline prewarm: %s: %s back buffer: %d render lines drawing to the back buffer mapped to its format %u, %d recorded in it, %d lines without a back-buffer mask (replayed as recorded)%s"),
					*Replay->ShaderFormat, Part, Counts.BackBufferMapped, Counts.BackBufferFormat, Counts.BackBufferSame, Counts.BackBufferUnmarked,
					GPrewarmBackBuffer != 0 ? TEXT("") : TEXT(" (Wasm.PipelinePrewarmBackBuffer 0: not mapped)"));
			}
			if (Replay->PSOs.Num() > 0)
			{
				UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipeline prewarm: %s: %d render pipelines queued from the PSO cache with unbound layouts (%d already in the list, %d shaders not in this build, %d entries left out: compute, or stages the web RHI has no pipeline for)"),
					*Replay->ShaderFormat, Counts.PSORender, Counts.PSODuplicate, Counts.PSOMissingShader, Counts.PSOUnusable);
				GPSOCacheQueued = Counts.PSORender > 0;
			}
			++GPrewarmPartsQueued;
		});
	}

	/** End of engine init (the shader library is open, the startup map not loaded yet): read the running tier's list and
	 *  queue its start-up part, and the PSO cache unless the list is split (it has an {"after":"ready"} line, even with
	 *  nothing after it; then the PSO cache goes with the after-ready part) */
	static void Replay()
	{
		if (IsWebGL2ShaderPlatform(GMaxRHIShaderPlatform) || GPrewarm == 0 || FParse::Param(FCommandLine::Get(), TEXT("WebGPUPipelineRecord")))
		{
			return;   // WebGL2 fallback does not use WebGPU pipeline prewarm; a recording run starts cold
		}
		TUniquePtr<FReplay> Replay = MakeUnique<FReplay>();
		Replay->ShaderFormat = ShaderFormatName();
		Replay->StartSeconds = GListStartSeconds = FPlatformTime::Seconds();
		const FString Path = ListPath(Replay->ShaderFormat);
		TArray<FString> Texts;
		if (GPrewarmPSOCache != 2 && !FFileHelper::LoadFileToStringArray(Texts, *Path))
		{
			UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipeline prewarm: no list for %s (%s)"), *Replay->ShaderFormat, *Path);
		}
		const int32 Split = GPrewarmSplit != 0 ? Texts.IndexOfByPredicate(&IsAfterReadyLine) : INDEX_NONE;
		if (Split != INDEX_NONE)
		{
			GSplitPending = true;
			GAfterReady.Append(Texts.GetData() + Split + 1, Texts.Num() - Split - 1);
			Texts.SetNum(Split);
		}
		TSet<FShaderHash> Seen;
		AddListLines(Texts, *Replay, Seen);
		// With a split, the PSO cache's entries are queued after the list's after-ready part: queued here, any of them that the
		// after-ready part holds would compile twice (once with unbound layouts) and compete with the start-up pipelines
		const bool bLast = !GSplitPending;
		if (GPrewarmPSOCache != 0 && bLast)
		{
			LoadPSOCaches(*Replay, Seen);
		}
		if (Replay->Lines.Num() == 0 && Replay->PSOs.Num() == 0)
		{
			return;
		}
		UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipeline prewarm: %s: %d start-up pipelines in the list (%d more at the ready signal), %d shaders preloading"),
			*Replay->ShaderFormat, Replay->Lines.Num(), GAfterReady.Num(), Replay->Preloaded.Num());
		if (GPrewarmPSOCache != 0 && bLast)
		{
			UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipeline prewarm: %s: %d PSO cache entries in %d files"),
				*Replay->ShaderFormat, Replay->PSOs.Num(), Replay->PSOFiles);
		}
		QueueReplay(MoveTemp(Replay), TEXT("start-up"), bLast);
	}

	/** Game thread, at the ready signal: the list's after-ready part */
	static void QueueAfterReady()
	{
		TUniquePtr<FReplay> Replay = MakeUnique<FReplay>();
		Replay->ShaderFormat = ShaderFormatName();
		Replay->StartSeconds = GListStartSeconds;
		TSet<FShaderHash> Seen;
		AddListLines(GAfterReady, *Replay, Seen);
		GAfterReady.Empty();
		if (GPrewarmPSOCache != 0)
		{
			LoadPSOCaches(*Replay, Seen);
		}
		UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipeline prewarm: %s: %d after-ready pipelines in the list, %d PSO cache entries in %d files, %d shaders preloading"),
			*Replay->ShaderFormat, Replay->Lines.Num(), Replay->PSOs.Num(), Replay->PSOFiles, Replay->Preloaded.Num());
		// Queued even when empty: as the last part, it writes the -WasmPipelineListToPSOCache export
		QueueReplay(MoveTemp(Replay), TEXT("after-ready"), true);
	}

	/** Game thread: once every prewarm handed to the RHI has run and none of its pipelines is compiling, the RHI's statistics
	 *  (created, skipped and why) */
	static void TickReplay()
	{
		if (GSplitPending && FWasmPageBridge::IsReady())
		{
			GSplitPending = false;
			QueueAfterReady();
		}
		// The RHI's executor takes the queued prewarms over the next frames, compute ones first, so render ones can wait in its
		// backlog while no render pipeline compiles: the statistics wait for every prewarm not run yet and for both kinds
		// compiling, after at least 60 frames as before. The parts are read before those counts, so a part counted after this
		// read (its prewarms handed over too late for these counts) is still owed a line, which a later tick logs
		const int32 PartsQueued = GPrewarmPartsQueued.load();
		if (PartsQueued != GPrewarmPartsSummarized && ++GFramesSinceQueued >= 60 && WebGPUPendingPrewarms() == 0
			&& WebGPUPendingRenderPipelines() == 0 && WebGPUPendingComputePipelines() == 0)
		{
			GPrewarmPartsSummarized = PartsQueued;
			int32 Queued = 0, Created = 0, Skipped = 0;
			WebGPUPrewarmStats(Queued, Created, Skipped);   // logs "WebGPU prewarm: ..."
			GPSOStatsAt = FPlatformTime::Seconds() + 30.0;
		}
		// How many of the prewarmed pipelines (the list's and the PSO cache's) draws have used, 30 s after they compiled (the rest
		// compiled for nothing, or for a draw later than that)
		if (GPSOStatsAt > 0.0 && FPlatformTime::Seconds() >= GPSOStatsAt)
		{
			GPSOStatsAt = 0.0;
			int32 Queued = 0, Created = 0, Skipped = 0;
			WebGPUPrewarmStats(Queued, Created, Skipped);
		}
	}

	/** -WebGPUPipelineRecord: the RHI's new lines into the log, one "UE_PIPELINE <shader format> <json>" each, and once the game
	 *  is ready, when that happened on the lines' clock ("t", seconds since the engine started), so pipeline_list.py can tell
	 *  how soon after it each use that could not wait came (a line with "sync") */
	static void FlushRecorded()
	{
		TArray<FString> Lines;
		WebGPUTakeRecordedPipelines(Lines);
		if (Lines.Num() > 0)
		{
			const FString ShaderFormat = ShaderFormatName();
			for (const FString& Line : Lines)
			{
				UE_LOG(LogWasmPipelines, Display, TEXT("UE_PIPELINE %s %s"), *ShaderFormat, *Line);
			}
		}
		static bool bReadyLogged = false;
		if (!bReadyLogged && FWasmPageBridge::IsReady())
		{
			bReadyLogged = true;
			// Not "UE_PIPELINE <shader format>": a tool that reads records takes "UE_PIPELINE" as a word and this for one
			UE_LOG(LogWasmPipelines, Display, TEXT("UE_PIPELINE_READY %.3f"), FWasmPageBridge::ReadySeconds() - GStartTime);
		}
	}

	/** Game thread, each frame: the record's flush and the skipped-draw report */
	static void OnEndFrame()
	{
		if (IsWebGL2ShaderPlatform(GMaxRHIShaderPlatform))
		{
			return;
		}
		static const bool bRecord = FParse::Param(FCommandLine::Get(), TEXT("WebGPUPipelineRecord"));
		if (bRecord)
		{
			FlushRecorded();
		}
		TickReplay();
		static double LastReport = 0.0;
		static int32 LastSkipped = 0;
		const double Now = FPlatformTime::Seconds();
		if (GReportSeconds > 0.0f && Now - LastReport >= GReportSeconds)
		{
			LastReport = Now;
			const int32 Skipped = WebGPUDrawsSkippedPending();
			if (Skipped != LastSkipped)
			{
				UE_LOG(LogWasmPipelines, Display, TEXT("Wasm pipelines: %d draws skipped while their pipeline compiled (%d since the last report); %d render pipelines compiling, %d of them wanted by a draw"),
					Skipped, Skipped - LastSkipped, WebGPUPendingRenderPipelines(), WebGPUWantedRenderPipelines());
				LastSkipped = Skipped;
			}
		}
	}

	/** -WebGPUPipelineRecord: a map change (a map load or a seamless travel) that starts after the game was ready ends the time in
	 *  which pipeline_list.py counts a use that could not wait as soon after READY (that time is for the map the game was on at
	 *  READY). Stamped when the change starts on the game thread: draws of that map in the frames after it fall outside the
	 *  window, so the cut errs toward the after-ready part, where those pipelines went before the window */
	static void LogMapChange()
	{
		static const bool bRecord = FParse::Param(FCommandLine::Get(), TEXT("WebGPUPipelineRecord"));
		if (bRecord && FWasmPageBridge::IsReady())
		{
			UE_LOG(LogWasmPipelines, Display, TEXT("UE_PIPELINE_MAP %.3f"), FPlatformTime::Seconds() - GStartTime);
		}
	}

	static FDelayedAutoRegisterHelper GRegister(EDelayedRegisterRunPhase::ObjectSystemReady, []()
	{
		FCoreDelegates::GetOnPostEngineInit().AddStatic(&Replay);
		FCoreDelegates::OnEndFrame.AddStatic(&OnEndFrame);
		FCoreUObjectDelegates::PreLoadMap.AddLambda([](const FString&) { LogMapChange(); });
		FWorldDelegates::OnSeamlessTravelStart.AddLambda([](UWorld*, const FString&) { LogMapChange(); });
	});
}

#endif // PLATFORM_WASM
