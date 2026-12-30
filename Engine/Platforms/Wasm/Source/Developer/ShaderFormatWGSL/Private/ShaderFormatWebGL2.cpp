// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The SF_WEBGL2 shader format (WebGL2 / OpenGL ES 3.0 mobile forward fallback).
//
// Compile path: UE preprocessing & parameter parser -> HLSL .Gather() emulation for ES 3.0 ->
// DXC (ShaderConductor) to SPIR-V -> SPIRV-Reflect bindings & UE parameter map/resource table ->
// SPIRV-Cross (ShaderConductor Essl 300, std140 UBOs, combined image samplers, clip-space & Y-flip) ->
// Buffer<T> (samplerBuffer -> 2D texelFetch) rewrite + per-stage UBO/sampler prefixing -> WebGL2ShaderCode container.

#include "CoreMinimal.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "ShaderCore.h"
#include "ShaderCompilerCore.h"
#include "ShaderCompilerDefinitions.h"
#include "ShaderCompilerCommon.h"
#include "ShaderParameterParser.h"
#include "ShaderPreprocessTypes.h"
#include "ShaderConductorContext.h"
#include "SpirvReflectCommon.h"
#include "Serialization/MemoryWriter.h"
#include "WebGL2ShaderCode.h"

namespace WebGL2Compiler
{
	static bool IsIdentChar(TCHAR C)
	{
		return FChar::IsAlnum(C) || C == TEXT('_');
	}

	static int32 FindMatchingBracket(const FString& Text, int32 OpenPos, TCHAR OpenCh, TCHAR CloseCh)
	{
		int32 Depth = 0;
		for (int32 i = OpenPos; i < Text.Len(); ++i)
		{
			if (Text[i] == OpenCh)
			{
				++Depth;
			}
			else if (Text[i] == CloseCh)
			{
				if (--Depth == 0)
				{
					return i;
				}
			}
		}
		return INDEX_NONE;
	}

	static void SplitTopLevelArgs(const FString& ArgList, TArray<FString>& OutArgs)
	{
		OutArgs.Reset();
		int32 Depth = 0;
		int32 Start = 0;
		for (int32 i = 0; i < ArgList.Len(); ++i)
		{
			const TCHAR C = ArgList[i];
			if (C == TEXT('(') || C == TEXT('[') || C == TEXT('{'))
			{
				++Depth;
			}
			else if (C == TEXT(')') || C == TEXT(']') || C == TEXT('}'))
			{
				--Depth;
			}
			else if (C == TEXT(',') && Depth == 0)
			{
				OutArgs.Add(ArgList.Mid(Start, i - Start).TrimStartAndEnd());
				Start = i + 1;
			}
		}
		if (Start <= ArgList.Len())
		{
			FString Tail = ArgList.Mid(Start).TrimStartAndEnd();
			if (!Tail.IsEmpty() || OutArgs.Num() > 0)
			{
				OutArgs.Add(MoveTemp(Tail));
			}
		}
	}

	static FString StubEsslSource(EWebGL2ShaderStage Stage)
	{
		if (Stage == EWebGL2ShaderStage::Pixel)
		{
			return TEXT("#version 300 es\nprecision highp float;\nlayout(location = 0) out vec4 _wgl2_stub_out;\nvoid main() { _wgl2_stub_out = vec4(0.0); }\n");
		}
		return TEXT("#version 300 es\nvoid main() { gl_Position = vec4(0.0); }\n");
	}

	static void FinishWebGL2Stub(
		const FShaderCompilerInput& Input,
		FShaderCompilerOutput& Output,
		EWebGL2ShaderStage Stage,
		int32 FirstError0,
		const TCHAR* Why,
		bool bHasFinalBindings,
		const TArray<uint8>& ResourceTableBytes,
		const FShaderCodePackedResourceCounts& Counts)
	{
		for (int32 i = FirstError0; i < Output.Errors.Num(); ++i)
		{
			Output.Errors[i].StrippedErrorMessage = FString::Printf(TEXT("warning: WebGL2 stub (%s): %s"), Why, *Output.Errors[i].StrippedErrorMessage);
		}
		const FString StubCode = StubEsslSource(Stage);
		if (Input.DumpDebugInfoEnabled())
		{
			FFileHelper::SaveStringToFile(StubCode, *FPaths::Combine(Input.DumpDebugInfoPath, TEXT("Stub.essl")));
		}
		const FTCHARToUTF8 StubUtf8(*StubCode);
		TArray<uint8> Container = WebGL2WriteShaderCode(
			Stage,
			true,
			{},
			{},
			{},
			FAnsiStringView(StubUtf8.Get(), StubUtf8.Length()),
			bHasFinalBindings ? TConstArrayView<uint8>(ResourceTableBytes) : TConstArrayView<uint8>());
		if (!bHasFinalBindings)
		{
			Output.ParameterMap = FShaderParameterMap();
		}
		Output.ShaderCode = FShaderCode();
		Output.ShaderCode.GetWriteAccess().Append(Container);
		Output.ShaderCode.AddOptionalData(bHasFinalBindings ? Counts : FShaderCodePackedResourceCounts{});
		Output.Target = Input.Target;
		Output.bSucceeded = true;
		Output.SerializeShaderCodeValidation();
		Output.Errors.Add(FShaderCompilerError(*FString::Printf(
			TEXT("warning: WebGL2 stub shader %s|%s (%s): %s"),
			*Input.VirtualSourceFilePath, *Input.EntryPointName, *Input.ShaderFormat.ToString(), Why)));
		if (Input.Target.Frequency == SF_Vertex || Input.Target.Frequency == SF_Pixel)
		{
			Output.bForceLogDiagnosticMessages = true;
		}
	}

	/**
	 * WebGL2 / OpenGL ES 3.0 lacks textureGather (added in ES 3.1).
	 * Rewrite HLSL Expr.Gather[Red|Green|Blue|Alpha](Sampler, UV[, Offset]) calls into 4-tap Load() via _Wgl2Gather().
	 */
	static bool RewriteGatherCalls(FString& Source)
	{
		if (!Source.Contains(TEXT(".Gather"), ESearchCase::CaseSensitive))
		{
			return false;
		}
		struct FGatherMethod
		{
			const TCHAR* Name;
			int32 Comp;
		};
		static const FGatherMethod Methods[] = {
			{ TEXT(".GatherRed"), 0 },
			{ TEXT(".GatherGreen"), 1 },
			{ TEXT(".GatherBlue"), 2 },
			{ TEXT(".GatherAlpha"), 3 },
			{ TEXT(".Gather"), 0 },
		};

		bool bAnyReplaced = false;
		int32 SearchPos = 0;
		while (SearchPos < Source.Len())
		{
			const int32 DotPos = Source.Find(TEXT(".Gather"), ESearchCase::CaseSensitive, ESearchDir::FromStart, SearchPos);
			if (DotPos == INDEX_NONE)
			{
				break;
			}
			int32 MatchedMethod = INDEX_NONE;
			int32 AfterMethod = INDEX_NONE;
			for (int32 m = 0; m < UE_ARRAY_COUNT(Methods); ++m)
			{
				const int32 MethodLen = FCString::Strlen(Methods[m].Name);
				if (DotPos + MethodLen <= Source.Len() && FCString::Strncmp(&Source[DotPos], Methods[m].Name, MethodLen) == 0)
				{
					int32 After = DotPos + MethodLen;
					if (After < Source.Len() && IsIdentChar(Source[After]))
					{
						continue;
					}
					while (After < Source.Len() && FChar::IsWhitespace(Source[After]))
					{
						++After;
					}
					if (After < Source.Len() && Source[After] == TEXT('('))
					{
						MatchedMethod = m;
						AfterMethod = After;
						break;
					}
				}
			}
			if (MatchedMethod == INDEX_NONE)
			{
				SearchPos = DotPos + 7;
				continue;
			}
			const int32 CloseParen = FindMatchingBracket(Source, AfterMethod, TEXT('('), TEXT(')'));
			if (CloseParen == INDEX_NONE)
			{
				SearchPos = DotPos + 7;
				continue;
			}

			// Walk backwards from DotPos to extract receiver expression (e.g. Settings.ShadowDepthTexture or InputTexture)
			int32 RecvStart = DotPos;
			while (RecvStart > 0 && FChar::IsWhitespace(Source[RecvStart - 1]))
			{
				--RecvStart;
			}
			while (RecvStart > 0)
			{
				const TCHAR C = Source[RecvStart - 1];
				if (IsIdentChar(C) || C == TEXT('.'))
				{
					--RecvStart;
				}
				else if (C == TEXT(']') || C == TEXT(')'))
				{
					const TCHAR OpenC = (C == TEXT(']')) ? TEXT('[') : TEXT('(');
					int32 Depth = 0;
					int32 j = RecvStart - 1;
					for (; j >= 0; --j)
					{
						if (Source[j] == C) ++Depth;
						else if (Source[j] == OpenC && --Depth == 0) break;
					}
					if (j < 0) break;
					RecvStart = j;
				}
				else
				{
					break;
				}
			}

			const FString Receiver = Source.Mid(RecvStart, DotPos - RecvStart).TrimStartAndEnd();
			const FString ArgsStr = Source.Mid(AfterMethod + 1, CloseParen - AfterMethod - 1);
			TArray<FString> Args;
			SplitTopLevelArgs(ArgsStr, Args);
			if (Receiver.IsEmpty() || (Args.Num() != 2 && Args.Num() != 3))
			{
				SearchPos = CloseParen + 1;
				continue;
			}
			const FString OffsetArg = (Args.Num() == 3) ? Args[2] : TEXT("int2(0, 0)");
			const FString Replacement = FString::Printf(
				TEXT("_Wgl2Gather(%s, %s, %s, %s, %d)"),
				*Receiver, *Args[0], *Args[1], *OffsetArg, Methods[MatchedMethod].Comp);
			Source.RemoveAt(RecvStart, CloseParen + 1 - RecvStart);
			Source.InsertAt(RecvStart, Replacement);
			SearchPos = RecvStart + Replacement.Len();
			bAnyReplaced = true;
		}

		if (bAnyReplaced)
		{
			static const TCHAR* GatherHelpers = TEXT(
				"float4 _Wgl2Gather(Texture2D<float4> T, SamplerState S, float2 UV, int2 Off, int Comp)\n"
				"{\n"
				"    uint W, H; T.GetDimensions(W, H);\n"
				"    int2 MaxC = int2(max(int(W) - 1, 0), max(int(H) - 1, 0));\n"
				"    int2 Base = int2(floor(UV * float2(W, H) - 0.5)) + Off;\n"
				"    float4 A = T.Load(int3(clamp(Base + int2(0, 1), int2(0, 0), MaxC), 0));\n"
				"    float4 B = T.Load(int3(clamp(Base + int2(1, 1), int2(0, 0), MaxC), 0));\n"
				"    float4 C = T.Load(int3(clamp(Base + int2(1, 0), int2(0, 0), MaxC), 0));\n"
				"    float4 D = T.Load(int3(clamp(Base, int2(0, 0), MaxC), 0));\n"
				"    if (Comp == 1) return float4(A.g, B.g, C.g, D.g);\n"
				"    if (Comp == 2) return float4(A.b, B.b, C.b, D.b);\n"
				"    if (Comp == 3) return float4(A.a, B.a, C.a, D.a);\n"
				"    return float4(A.r, B.r, C.r, D.r);\n"
				"}\n"
				"float4 _Wgl2Gather(Texture2D<float> T, SamplerState S, float2 UV, int2 Off, int Comp)\n"
				"{\n"
				"    uint W, H; T.GetDimensions(W, H);\n"
				"    int2 MaxC = int2(max(int(W) - 1, 0), max(int(H) - 1, 0));\n"
				"    int2 Base = int2(floor(UV * float2(W, H) - 0.5)) + Off;\n"
				"    float A = T.Load(int3(clamp(Base + int2(0, 1), int2(0, 0), MaxC), 0));\n"
				"    float B = T.Load(int3(clamp(Base + int2(1, 1), int2(0, 0), MaxC), 0));\n"
				"    float C = T.Load(int3(clamp(Base + int2(1, 0), int2(0, 0), MaxC), 0));\n"
				"    float D = T.Load(int3(clamp(Base, int2(0, 0), MaxC), 0));\n"
				"    return float4(A, B, C, D);\n"
				"}\n");
			Source.InsertAt(0, GatherHelpers);
		}
		return bAnyReplaced;
	}

	/**
	 * WebGL2 / OpenGL ES 3.0 has no SSBOs, so StructuredBuffer<float4> (e.g. PostProcessTonemap's EyeAdaptationBuffer)
	 * would otherwise require a storage buffer. For read-only primitive scalar/vector element types, Buffer<T> has the
	 * exact same HLSL indexing syntax and byte layout and lowers cleanly to our 1024-wide 2D texelFetch buffer-texture!
	 */
	static bool RewriteSimpleStructuredBuffers(FString& Source)
	{
		if (!Source.Contains(TEXT("StructuredBuffer"), ESearchCase::CaseSensitive))
		{
			return false;
		}
		static const TCHAR* Types[] = {
			TEXT("float4"), TEXT("float2"), TEXT("float"),
			TEXT("uint4"),  TEXT("uint2"),  TEXT("uint"),
			TEXT("int4"),   TEXT("int2"),   TEXT("int"),
			TEXT("half4"),
		};
		bool bChanged = false;
		const FString Needle(TEXT("StructuredBuffer"));
		int32 Pos = 0;
		while ((Pos = Source.Find(Needle, ESearchCase::CaseSensitive, ESearchDir::FromStart, Pos)) != INDEX_NONE)
		{
			// Skip RWStructuredBuffer or identifiers containing StructuredBuffer as a suffix
			if (Pos > 0 && IsIdentChar(Source[Pos - 1]))
			{
				Pos += Needle.Len();
				continue;
			}
			int32 Cur = Pos + Needle.Len();
			while (Cur < Source.Len() && FChar::IsWhitespace(Source[Cur])) ++Cur;
			if (Cur >= Source.Len() || Source[Cur] != TEXT('<'))
			{
				Pos = Cur;
				continue;
			}
			int32 TypeStart = Cur + 1;
			while (TypeStart < Source.Len() && FChar::IsWhitespace(Source[TypeStart])) ++TypeStart;
			const int32 Close = Source.Find(TEXT(">"), ESearchCase::CaseSensitive, ESearchDir::FromStart, TypeStart);
			if (Close == INDEX_NONE)
			{
				break;
			}
			const FString ElemType = Source.Mid(TypeStart, Close - TypeStart).TrimStartAndEnd();
			bool bSimple = false;
			for (const TCHAR* T : Types)
			{
				if (ElemType == T)
				{
					bSimple = true;
					break;
				}
			}
			if (bSimple)
			{
				Source.RemoveAt(Pos, 10); // remove "Structured" -> "Buffer<...>"
				bChanged = true;
				Pos += 6;
			}
			else
			{
				Pos = Close + 1;
			}
		}
		return bChanged;
	}

	/** Replace whole-word occurrences of OldWord -> NewWord in Text */
	static void ReplaceWholeWord(FString& Text, const FString& OldWord, const FString& NewWord)
	{
		if (OldWord.IsEmpty() || OldWord == NewWord)
		{
			return;
		}
		int32 Pos = 0;
		while ((Pos = Text.Find(OldWord, ESearchCase::CaseSensitive, ESearchDir::FromStart, Pos)) != INDEX_NONE)
		{
			const bool bLeftOk = (Pos == 0) || !IsIdentChar(Text[Pos - 1]);
			const int32 End = Pos + OldWord.Len();
			const bool bRightOk = (End >= Text.Len()) || !IsIdentChar(Text[End]);
			if (bLeftOk && bRightOk)
			{
				Text.RemoveAt(Pos, OldWord.Len());
				Text.InsertAt(Pos, NewWord);
				Pos += NewWord.Len();
			}
			else
			{
				Pos = End;
			}
		}
	}

	/**
	 * WebGL2 / OpenGL ES 3.0 lacks GL_EXT_texture_buffer (samplerBuffer).
	 * Lower SPIRV-Cross's samplerBuffer / usamplerBuffer / isamplerBuffer to 2D textures (width 1024)
	 * and rewrite 2-argument texelFetch(S, idx) -> texelFetch(S, ivec2((int(idx)) & 1023, (int(idx)) >> 10), 0).
	 */
	static void RewriteBufferTexturesInEssl(FString& Essl)
	{
		// Remove texture_buffer extension directives
		TArray<FString> Lines;
		Essl.ParseIntoArrayLines(Lines, false);
		FString Filtered;
		Filtered.Reserve(Essl.Len());
		for (const FString& Line : Lines)
		{
			if (Line.Contains(TEXT("GL_EXT_texture_buffer")) || Line.Contains(TEXT("GL_OES_texture_buffer")))
			{
				continue;
			}
			Filtered += Line;
			Filtered += TEXT("\n");
		}
		Essl = MoveTemp(Filtered);

		const bool bHasSamplerBuffer = Essl.Contains(TEXT("samplerBuffer"), ESearchCase::CaseSensitive);
		if (!bHasSamplerBuffer)
		{
			return;
		}

		ReplaceWholeWord(Essl, TEXT("usamplerBuffer"), TEXT("usampler2D"));
		ReplaceWholeWord(Essl, TEXT("isamplerBuffer"), TEXT("isampler2D"));
		ReplaceWholeWord(Essl, TEXT("samplerBuffer"), TEXT("sampler2D"));

		// Rewrite every 2-argument texelFetch(S, idx) (in ESSL 300, only samplerBuffer uses 2-arg texelFetch)
		int32 Pos = 0;
		while ((Pos = Essl.Find(TEXT("texelFetch"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Pos)) != INDEX_NONE)
		{
			const bool bLeftOk = (Pos == 0) || !IsIdentChar(Essl[Pos - 1]);
			int32 After = Pos + 10;
			if (!bLeftOk || (After < Essl.Len() && IsIdentChar(Essl[After])))
			{
				Pos = After;
				continue;
			}
			while (After < Essl.Len() && FChar::IsWhitespace(Essl[After])) ++After;
			if (After >= Essl.Len() || Essl[After] != TEXT('('))
			{
				Pos = After;
				continue;
			}
			const int32 Close = FindMatchingBracket(Essl, After, TEXT('('), TEXT(')'));
			if (Close == INDEX_NONE)
			{
				Pos = After + 1;
				continue;
			}
			const FString ArgsStr = Essl.Mid(After + 1, Close - After - 1);
			TArray<FString> Args;
			SplitTopLevelArgs(ArgsStr, Args);
			if (Args.Num() == 2)
			{
				const FString Replacement = FString::Printf(
					TEXT("texelFetch(%s, ivec2((int(%s)) & 1023, (int(%s)) >> 10), 0)"),
					*Args[0], *Args[1], *Args[1]);
				Essl.RemoveAt(Pos, Close + 1 - Pos);
				Essl.InsertAt(Pos, Replacement);
				Pos += Replacement.Len();
			}
			else
			{
				Pos = After + 1;
			}
		}

		// Rewrite 1-argument textureSize(S) -> (textureSize(S, 0).x * textureSize(S, 0).y)
		Pos = 0;
		while ((Pos = Essl.Find(TEXT("textureSize"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Pos)) != INDEX_NONE)
		{
			const bool bLeftOk = (Pos == 0) || !IsIdentChar(Essl[Pos - 1]);
			int32 After = Pos + 11;
			if (!bLeftOk || (After < Essl.Len() && IsIdentChar(Essl[After])))
			{
				Pos = After;
				continue;
			}
			while (After < Essl.Len() && FChar::IsWhitespace(Essl[After])) ++After;
			if (After >= Essl.Len() || Essl[After] != TEXT('('))
			{
				Pos = After;
				continue;
			}
			const int32 Close = FindMatchingBracket(Essl, After, TEXT('('), TEXT(')'));
			if (Close == INDEX_NONE)
			{
				Pos = After + 1;
				continue;
			}
			const FString ArgsStr = Essl.Mid(After + 1, Close - After - 1);
			TArray<FString> Args;
			SplitTopLevelArgs(ArgsStr, Args);
			if (Args.Num() == 1 && !Args[0].IsEmpty())
			{
				const FString Replacement = FString::Printf(TEXT("(textureSize(%s, 0).x * textureSize(%s, 0).y)"), *Args[0], *Args[0]);
				Essl.RemoveAt(Pos, Close + 1 - Pos);
				Essl.InsertAt(Pos, Replacement);
				Pos += Replacement.Len();
			}
			else
			{
				Pos = After + 1;
			}
		}
	}

	static bool CheckUnsupportedEsslConstructs(const FString& Essl, FString& OutReason)
	{
		TArray<FString> Lines;
		Essl.ParseIntoArrayLines(Lines, true);
		for (const FString& RawLine : Lines)
		{
			const FString Line = RawLine.TrimStartAndEnd();
			if (Line.StartsWith(TEXT("#extension")))
			{
				// WebGL2 / ESSL 300 has no GL_EXT_* or GL_ARB_* extensions required in core shaders
				if (Line.Contains(TEXT(": require")))
				{
					OutReason = FString::Printf(TEXT("unsupported extension: %s"), *Line);
					return false;
				}
			}
			if (Line.Contains(TEXT("samplerCubeArray")) || Line.Contains(TEXT("sampler2DMS")))
			{
				OutReason = FString::Printf(TEXT("unsupported sampler type in ES 3.0: %s"), *Line);
				return false;
			}
			if (Line.StartsWith(TEXT("layout(std430)")) || Line.Contains(TEXT(" buffer ")))
			{
				if (Line.StartsWith(TEXT("layout(")) && Line.Contains(TEXT("buffer ")))
				{
					OutReason = TEXT("SSBO (layout buffer) unsupported in WebGL2");
					return false;
				}
			}
		}
		return true;
	}

	static bool ParseSamplerType(const FString& TypeToken, EWebGL2TextureDim& OutDim, EWebGL2SampleType& OutSampleType)
	{
		if (!TypeToken.Contains(TEXT("sampler"), ESearchCase::CaseSensitive))
		{
			return false;
		}
		if (TypeToken.StartsWith(TEXT("isampler")))
		{
			OutSampleType = EWebGL2SampleType::Sint;
		}
		else if (TypeToken.StartsWith(TEXT("usampler")))
		{
			OutSampleType = EWebGL2SampleType::Uint;
		}
		else if (TypeToken.EndsWith(TEXT("Shadow")))
		{
			OutSampleType = EWebGL2SampleType::Shadow;
		}
		else
		{
			OutSampleType = EWebGL2SampleType::Float;
		}

		if (TypeToken.Contains(TEXT("2DArray")))
		{
			OutDim = EWebGL2TextureDim::D2Array;
		}
		else if (TypeToken.Contains(TEXT("Cube")))
		{
			OutDim = EWebGL2TextureDim::Cube;
		}
		else if (TypeToken.Contains(TEXT("3D")))
		{
			OutDim = EWebGL2TextureDim::D3;
		}
		else
		{
			OutDim = EWebGL2TextureDim::D2;
		}
		return true;
	}

	static bool Std140ElemMetrics(const FString& TypeTok, bool bRowMajor, uint32& OutAlign, uint32& OutSize)
	{
		if (TypeTok == TEXT("float") || TypeTok == TEXT("int") || TypeTok == TEXT("uint") || TypeTok == TEXT("bool"))
		{
			OutAlign = 4; OutSize = 4; return true;
		}
		if (TypeTok == TEXT("vec2") || TypeTok == TEXT("ivec2") || TypeTok == TEXT("uvec2") || TypeTok == TEXT("bvec2"))
		{
			OutAlign = 8; OutSize = 8; return true;
		}
		if (TypeTok == TEXT("vec3") || TypeTok == TEXT("ivec3") || TypeTok == TEXT("uvec3") || TypeTok == TEXT("bvec3"))
		{
			OutAlign = 16; OutSize = 12; return true;
		}
		if (TypeTok == TEXT("vec4") || TypeTok == TEXT("ivec4") || TypeTok == TEXT("uvec4") || TypeTok == TEXT("bvec4"))
		{
			OutAlign = 16; OutSize = 16; return true;
		}
		if (TypeTok.StartsWith(TEXT("mat")))
		{
			int32 Cols = 4, Rows = 4;
			if (TypeTok.Len() == 4 && FChar::IsDigit(TypeTok[3]))
			{
				Cols = Rows = TypeTok[3] - TEXT('0');
			}
			else if (TypeTok.Len() == 6 && FChar::IsDigit(TypeTok[3]) && TypeTok[4] == TEXT('x') && FChar::IsDigit(TypeTok[5]))
			{
				Cols = TypeTok[3] - TEXT('0');
				Rows = TypeTok[5] - TEXT('0');
			}
			OutAlign = 16;
			OutSize = uint32((bRowMajor ? Rows : Cols) * 16);
			return true;
		}
		return false;
	}

	// SPIRV-Cross emit_buffer_block_native() ignores options.pad_ubo_blocks on top-level uniform blocks,
	// so ESSL 300 packs only referenced UBO members starting at offset 0 instead of their C++ struct offsets.
	// Use SPIRV-Reflect's exact Member.absolute_offset to sort and pad every layout(std140) uniform block
	// to match UE's exact C++ uniform buffer layout byte-for-byte.
	static bool PadStd140UniformBlockLines(
		TArray<FString>& Lines,
		int32 HeaderLineIdx,
		int32 OpenBraceLine,
		int32 CloseBraceLine,
		const SpvReflectDescriptorBinding* Binding,
		uint32& InOutBlockSize,
		int32& OutNewCloseBraceLine)
	{
		OutNewCloseBraceLine = CloseBraceLine;
		if (!Binding || OpenBraceLine < 0 || CloseBraceLine <= OpenBraceLine + 1)
		{
			return true;
		}

		TMap<FString, const SpvReflectBlockVariable*> MemberMap;
		for (uint32 m = 0; m < Binding->block.member_count; ++m)
		{
			const SpvReflectBlockVariable& M = Binding->block.members[m];
			if (M.name && M.name[0])
			{
				MemberMap.Add(FString(M.name), &M);
			}
		}
		if (MemberMap.Num() == 0)
		{
			return true;
		}

		const bool bBlockRowMajor = Lines[HeaderLineIdx].Contains(TEXT("row_major"));
		struct FMemberRec
		{
			FString OriginalLine;
			uint32 TargetOffset = 0;
			uint32 Align = 4;
			uint32 OccupiedBytes = 4;
			int32 OrigOrder = 0;
		};
		TArray<FMemberRec> Recs;
		bool bAllResolved = true;

		for (int32 i = OpenBraceLine + 1; i < CloseBraceLine; ++i)
		{
			FString Trim = Lines[i].TrimStartAndEnd();
			if (Trim.IsEmpty())
			{
				continue;
			}
			const bool bMemberRowMajor = bBlockRowMajor || Trim.Contains(TEXT("row_major"));
			// Strip leading layout(...) qualifier if present
			FString Work = Trim;
			if (Work.StartsWith(TEXT("layout(")))
			{
				const int32 CloseParen = Work.Find(TEXT(")"));
				if (CloseParen != INDEX_NONE)
				{
					Work = Work.Mid(CloseParen + 1).TrimStartAndEnd();
				}
			}
			if (Work.EndsWith(TEXT(";")))
			{
				Work.LeftChopInline(1);
			}
			TArray<FString> Toks;
			Work.ParseIntoArrayWS(Toks);
			int32 t = 0;
			while (t < Toks.Num() && (Toks[t] == TEXT("highp") || Toks[t] == TEXT("mediump") || Toks[t] == TEXT("lowp")))
			{
				++t;
			}
			if (t + 1 >= Toks.Num())
			{
				bAllResolved = false;
				break;
			}
			const FString& TypeTok = Toks[t];
			FString NameTok = Toks[t + 1];
			uint32 ArrayLen = 0;
			const int32 LBrack = NameTok.Find(TEXT("["));
			if (LBrack != INDEX_NONE)
			{
				const int32 RBrack = NameTok.Find(TEXT("]"), ESearchCase::CaseSensitive, ESearchDir::FromStart, LBrack);
				if (RBrack != INDEX_NONE)
				{
					ArrayLen = uint32(FCString::Atoi(*NameTok.Mid(LBrack + 1, RBrack - LBrack - 1)));
				}
				NameTok.LeftInline(LBrack);
			}
			const SpvReflectBlockVariable* const* Found = MemberMap.Find(NameTok);
			if (!Found || !*Found)
			{
				bAllResolved = false;
				break;
			}
			const SpvReflectBlockVariable* M = *Found;
			uint32 ElemAlign = 16, ElemSize = 16;
			const bool bKnownType = Std140ElemMetrics(TypeTok, bMemberRowMajor, ElemAlign, ElemSize);
			FMemberRec Rec;
			Rec.OriginalLine = Lines[i];
			Rec.TargetOffset = M->absolute_offset;
			Rec.OrigOrder = Recs.Num();
			if (ArrayLen > 0)
			{
				Rec.Align = 16;
				const uint32 Stride = bKnownType ? Align(ElemSize, 16u) : (M->array.stride ? M->array.stride : 16u);
				Rec.OccupiedBytes = ArrayLen * Stride;
			}
			else if (bKnownType)
			{
				Rec.Align = ElemAlign;
				Rec.OccupiedBytes = ElemSize;
			}
			else
			{
				Rec.Align = 16;
				Rec.OccupiedBytes = Align(FMath::Max(M->padded_size, M->size), 16u);
			}
			Recs.Add(MoveTemp(Rec));
		}

		if (!bAllResolved || Recs.Num() == 0)
		{
			return Recs.Num() == 0;
		}

		Recs.Sort([](const FMemberRec& A, const FMemberRec& B)
		{
			return A.TargetOffset != B.TargetOffset ? (A.TargetOffset < B.TargetOffset) : (A.OrigOrder < B.OrigOrder);
		});

		TArray<FString> NewBody;
		NewBody.Reserve(Recs.Num() * 2 + 4);
		uint32 Cursor = 0;
		int32 PadIdx = 0;
		for (const FMemberRec& Rec : Recs)
		{
			const uint32 Natural = Align(Cursor, Rec.Align);
			if (Natural > Rec.TargetOffset)
			{
				return false;
			}
			if (Natural < Rec.TargetOffset)
			{
				while ((Cursor % 16u) != 0 && Cursor + 4u <= Rec.TargetOffset)
				{
					NewBody.Add(FString::Printf(TEXT("    uint _uepad_%d;"), PadIdx++));
					Cursor += 4u;
				}
				if (Rec.TargetOffset >= Cursor + 16u)
				{
					const uint32 Vec4s = (Rec.TargetOffset - Cursor) / 16u;
					if (Vec4s == 1u)
					{
						NewBody.Add(FString::Printf(TEXT("    vec4 _uepad_%d;"), PadIdx++));
					}
					else
					{
						NewBody.Add(FString::Printf(TEXT("    vec4 _uepad_%d[%u];"), PadIdx++, Vec4s));
					}
					Cursor += Vec4s * 16u;
				}
				while (Cursor + 4u <= Rec.TargetOffset)
				{
					NewBody.Add(FString::Printf(TEXT("    uint _uepad_%d;"), PadIdx++));
					Cursor += 4u;
				}
				if (Align(Cursor, Rec.Align) != Rec.TargetOffset)
				{
					return false;
				}
			}
			NewBody.Add(Rec.OriginalLine);
			Cursor = Rec.TargetOffset + Rec.OccupiedBytes;
		}

		const int32 OldCount = CloseBraceLine - (OpenBraceLine + 1);
		Lines.RemoveAt(OpenBraceLine + 1, OldCount, EAllowShrinking::No);
		Lines.Insert(NewBody, OpenBraceLine + 1);
		OutNewCloseBraceLine = OpenBraceLine + 1 + NewBody.Num();
		InOutBlockSize = FMath::Max(InOutBlockSize, Align(Cursor, 16u));
		return true;
	}

	static uint16 AppendBindingName(TArray<ANSICHAR>& NamesBlob, const FString& Name)
	{
		const uint16 Offset = uint16(NamesBlob.Num());
		const FTCHARToUTF8 Utf8(*Name);
		NamesBlob.Append(Utf8.Get(), Utf8.Length());
		NamesBlob.Add('\0');
		return Offset;
	}

	static void ApplyWholeWordRenames(FString& Essl, const TMap<FString, FString>& Renames)
	{
		if (Renames.Num() == 0)
		{
			return;
		}
		FString Out;
		Out.Reserve(Essl.Len() + Renames.Num() * 64);
		int32 i = 0;
		const int32 Len = Essl.Len();
		while (i < Len)
		{
			// Preserve preprocessor lines untouched
			if (Essl[i] == TEXT('#') && (i == 0 || Essl[i - 1] == TEXT('\n')))
			{
				const int32 LineEnd = Essl.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, i);
				const int32 Stop = (LineEnd == INDEX_NONE) ? Len : LineEnd + 1;
				Out.Append(&Essl[i], Stop - i);
				i = Stop;
				continue;
			}
			// Preserve // line comments
			if (Essl[i] == TEXT('/') && i + 1 < Len && Essl[i + 1] == TEXT('/'))
			{
				const int32 LineEnd = Essl.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, i);
				const int32 Stop = (LineEnd == INDEX_NONE) ? Len : LineEnd + 1;
				Out.Append(&Essl[i], Stop - i);
				i = Stop;
				continue;
			}
			if (FChar::IsAlpha(Essl[i]) || Essl[i] == TEXT('_'))
			{
				const int32 Start = i;
				while (i < Len && IsIdentChar(Essl[i])) ++i;
				const FString Word = Essl.Mid(Start, i - Start);
				if (const FString* Mapped = Renames.Find(Word))
				{
					Out.Append(*Mapped);
				}
				else
				{
					Out.Append(&Essl[Start], i - Start);
				}
			}
			else
			{
				Out.AppendChar(Essl[i++]);
			}
		}
		Essl = MoveTemp(Out);
	}

	static void VertexInputOf(const SpvReflectInterfaceVariable& Attribute, FWebGL2VertexInput& Out)
	{
		Out.Location = uint8(Attribute.location);
		Out.NumComponents = uint8(FMath::Clamp<uint32>(Attribute.numeric.vector.component_count, 1, 4));
		const SpvReflectTypeFlags Flags = Attribute.type_description ? Attribute.type_description->type_flags : 0;
		if (Flags & SPV_REFLECT_TYPE_FLAG_FLOAT)
		{
			Out.ComponentType = 0;
		}
		else
		{
			Out.ComponentType = Attribute.numeric.scalar.signedness ? 1 : 2;
		}
	}
}

void CompileWebGL2Shader(const FShaderCompilerInput& Input, const FShaderPreprocessOutput& PreprocessOutput, FShaderCompilerOutput& Output)
{
	using namespace WebGL2Compiler;

	const EShaderFrequency Frequency = static_cast<EShaderFrequency>(Input.Target.Frequency);
	const int32 PriorErrorCount = Output.Errors.Num();
	TArray<uint8> KeptResourceTable;
	FShaderCodePackedResourceCounts KeptCounts{};
	bool bHasFinalBindings = false;

	const bool bSupportedStage = (Frequency == SF_Vertex || Frequency == SF_Pixel);
	const EWebGL2ShaderStage Stage = (Frequency == SF_Pixel) ? EWebGL2ShaderStage::Pixel : EWebGL2ShaderStage::Vertex;
	const FString StagePrefix = (Frequency == SF_Pixel) ? TEXT("ps_") : TEXT("vs_");
	FString Source(PreprocessOutput.GetSourceViewWide());

	// 1. Parse UE shader parameters (run for all stages so compute/unsupported stubs still satisfy SPF_Mandatory bindings)
	FShaderParameterParser::FPlatformConfiguration ParserConfig;
	FShaderParameterParser Parser(ParserConfig);
	if (!Parser.ParseAndModify(Input, Output.Errors, Source))
	{
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, TEXT("parameter parser failed"), false, KeptResourceTable, KeptCounts);
		return;
	}

	// 2. Pre-DXC HLSL preparation for WebGL2 (strip [earlydepthstencil], emulate .Gather() via 4-tap Load(), lower primitive StructuredBuffer<T> -> Buffer<T>)
	const bool bRemovedEarlyDepth = Source.ReplaceInline(TEXT("[earlydepthstencil]"), TEXT(""), ESearchCase::CaseSensitive) > 0;
	const bool bRewroteGather = bSupportedStage && RewriteGatherCalls(Source);
	const bool bRewroteStructBuf = bSupportedStage && RewriteSimpleStructuredBuffers(Source);
	if (Parser.DidModifyShader() || bRemovedEarlyDepth || bRewroteGather || bRewroteStructBuf)
	{
		Output.ModifiedShaderSource = Source;
	}

	// 3. Compile HLSL -> SPIR-V via DXC
	CrossCompiler::FShaderConductorContext Compiler;
	const FShaderSource::FStringType Ansi(Source);
	TArray<FString> ExtraDxcArgs;
	ExtraDxcArgs.Add(TEXT("-fspv-use-legacy-buffer-matrix-order"));
	if (!Compiler.LoadSource(Ansi, Input.VirtualSourceFilePath, Input.EntryPointName, Frequency, nullptr, &ExtraDxcArgs))
	{
		Compiler.FlushErrors(Output.Errors);
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, TEXT("DXC load failed"), false, KeptResourceTable, KeptCounts);
		return;
	}

	CrossCompiler::FShaderConductorOptions DxcOptions(Input.Environment.CompilerFlags);
	DxcOptions.TargetEnvironment = CrossCompiler::FShaderConductorOptions::ETargetEnvironment::Vulkan_1_1;
	DxcOptions.bDisableScalarBlockLayout = true;
	DxcOptions.bEnable16bitTypes = false;
	DxcOptions.bForceStorageImageFormat = true;

	TArray<uint32> Spirv;
	if (!Compiler.CompileHlslToSpirv(DxcOptions, Spirv))
	{
		Compiler.FlushErrors(Output.Errors);
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, TEXT("DXC SPIR-V compile failed"), false, KeptResourceTable, KeptCounts);
		return;
	}

	// 4. SPIRV-Reflect bindings, UE ParameterMap, ResourceTable, and Vertex Inputs
	spv_reflect::ShaderModule Reflection(Spirv.Num() * sizeof(uint32), Spirv.GetData(), SPV_REFLECT_MODULE_FLAG_SAMPLER_IMAGE_USAGE);
	if (Reflection.GetResult() != SPV_REFLECT_RESULT_SUCCESS)
	{
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, TEXT("SPIRV-Reflect failed"), false, KeptResourceTable, KeptCounts);
		return;
	}

	FSpirvReflectBindings Bindings;
	Bindings.GatherInputAttributes(Reflection);
	Bindings.GatherOutputAttributes(Reflection);
	Bindings.GatherDescriptorBindings(Reflection);
	if (Frequency == SF_Vertex)
	{
		Bindings.AssignInputAttributeLocationsBySemanticIndex(Reflection, CrossCompiler::FShaderConductorContext::GetIdentifierTable().InputAttribute);
	}

	const FString GlobalsName(CrossCompiler::FShaderConductorContext::GetIdentifierTable().GlobalsUniformBuffer);
	TBitArray<> UsedUniformBufferSlots;
	UsedUniformBufferSlots.Init(false, 64);

	struct FUboInfo
	{
		uint16 Slot = 0;
		uint32 Size = 0;
		bool bPackedGlobals = false;
		const SpvReflectDescriptorBinding* Binding = nullptr;
	};
	TMap<FString, FUboInfo> UboNameToInfo;
	TMap<FString, uint16> TextureNameToSlot;
	TMap<FString, uint16> TBufferNameToSlot;
	TMap<FString, uint16> SamplerNameToSlot;

	int32 NumCBs = 0;
	uint32 PackedGlobalsSize = 0;
	for (const SpvReflectDescriptorBinding* Binding : Bindings.UniformBuffers)
	{
		if (GlobalsName != Binding->name)
		{
			continue;
		}
		for (uint32 MemberIndex = 0; MemberIndex < Binding->block.member_count; ++MemberIndex)
		{
			const SpvReflectBlockVariable& Member = Binding->block.members[MemberIndex];
			HandleReflectedGlobalConstantBufferMember(Input, Parser, FString(Member.name), 0, Member.absolute_offset, Member.size, Output);
			PackedGlobalsSize = FMath::Max<uint32>(PackedGlobalsSize, Member.absolute_offset + Member.size);
		}
		const uint32 AlignedSize = Align(FMath::Max<uint32>(PackedGlobalsSize, Binding->block.padded_size), 16u);
		UboNameToInfo.Add(GlobalsName, { 0, AlignedSize, true, Binding });
		UboNameToInfo.Add(TEXT("_Globals"), { 0, AlignedSize, true, Binding });
		UboNameToInfo.Add(TEXT("Globals"), { 0, AlignedSize, true, Binding });
		UsedUniformBufferSlots[0] = true;
		NumCBs = 1;
	}
	for (const SpvReflectDescriptorBinding* Binding : Bindings.UniformBuffers)
	{
		if (GlobalsName == Binding->name)
		{
			continue;
		}
		const FString Name(Binding->name);
		const int32 Slot = NumCBs++;
		HandleReflectedUniformBuffer(Input, Name, Slot, Output);
		AddShaderValidationUBSize(uint16(Slot), Binding->block.padded_size, Output);
		const EUniformBufferMemberReflectionReason Reason = ShouldReflectUniformBufferMembers(Input, Name);
		if (Reason != EUniformBufferMemberReflectionReason::None)
		{
			for (uint32 MemberIndex = 0; MemberIndex < Binding->block.member_count; ++MemberIndex)
			{
				const SpvReflectBlockVariable& Member = Binding->block.members[MemberIndex];
				if ((Member.flags & SPV_REFLECT_VARIABLE_FLAGS_UNUSED) == 0)
				{
					HandleReflectedUniformBufferConstantBufferMember(Input, Reason, Name, Slot, FString(Member.name), Member.absolute_offset, Member.size, Output);
				}
			}
		}
		if (Slot < UsedUniformBufferSlots.Num())
		{
			UsedUniformBufferSlots[Slot] = true;
		}
		UboNameToInfo.Add(Name, { uint16(Slot), Align(Binding->block.padded_size, 16u), false, Binding });
	}

	// Textures & Buffer<T> share UE's SRV index space
	int32 NumSRVs = 0;
	for (const SpvReflectDescriptorBinding* Binding : Bindings.TextureSRVs)
	{
		const FString Name(Binding->name);
		HandleReflectedShaderResource(Name, NumSRVs, Output);
		TextureNameToSlot.Add(Name, uint16(NumSRVs++));
	}
	for (const SpvReflectDescriptorBinding* Binding : Bindings.TBufferSRVs)
	{
		const FString Name(Binding->name);
		HandleReflectedShaderResource(Name, NumSRVs, Output);
		TBufferNameToSlot.Add(Name, uint16(NumSRVs++));
	}
	for (const SpvReflectDescriptorBinding* Binding : Bindings.SBufferSRVs)
	{
		const FString Name(Binding->name);
		HandleReflectedShaderResource(Name, NumSRVs++, Output);
	}
	int32 NumUAVs = 0;
	for (const SpvReflectDescriptorBinding* Binding : Bindings.TextureUAVs)
	{
		HandleReflectedShaderUAV(FString(Binding->name), NumUAVs++, Output);
	}
	for (const SpvReflectDescriptorBinding* Binding : Bindings.TBufferUAVs)
	{
		HandleReflectedShaderUAV(FString(Binding->name), NumUAVs++, Output);
	}
	for (const SpvReflectDescriptorBinding* Binding : Bindings.SBufferUAVs)
	{
		HandleReflectedShaderUAV(FString(Binding->name), NumUAVs++, Output);
	}

	int32 NumSamplers = 0;
	for (const SpvReflectDescriptorBinding* Binding : Bindings.Samplers)
	{
		const FString Name(Binding->name);
		HandleReflectedShaderSampler(Name, NumSamplers, Output);
		SamplerNameToSlot.Add(Name, uint16(NumSamplers++));
	}
	Output.NumTextureSamplers = NumSamplers;

	FShaderCompilerResourceTable CompilerSRT;
	bool bSupportsUniformBufferObjects = true;
	Input.Environment.GetCompileArgument(TEXT("PLATFORM_SUPPORTS_UNIFORM_BUFFER_OBJECTS"), bSupportsUniformBufferObjects);
	if (!BuildResourceTableMapping(Input.Environment.ResourceTableMap, Input.Environment.UniformBufferMap, UsedUniformBufferSlots, Output.ParameterMap, CompilerSRT, bSupportsUniformBufferObjects))
	{
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, TEXT("BuildResourceTableMapping failed"), false, KeptResourceTable, KeptCounts);
		return;
	}
	FShaderResourceTable ResourceTable;
	UE::ShaderCompilerCommon::BuildShaderResourceTable(CompilerSRT, ResourceTable);
	CullGlobalUniformBuffers(Input.Environment.UniformBufferMap, Output.ParameterMap);
	{
		FMemoryWriter Ar(KeptResourceTable);
		Ar << ResourceTable;
		KeptCounts.NumSamplers = uint8(NumSamplers);
		KeptCounts.NumSRVs = uint8(NumSRVs);
		KeptCounts.NumCBs = uint8(NumCBs);
		KeptCounts.NumUAVs = uint8(NumUAVs);
		bHasFinalBindings = true;
	}

	// Stub stages and constructs that WebGL2 / OpenGL ES 3.0 cannot execute, AFTER ParameterMap & ResourceTable are finalized
	// so UE's SPF_Mandatory parameter verification always succeeds cleanly during cook.
	if (!bSupportedStage)
	{
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, TEXT("stage unsupported in WebGL2 (ES 3.0)"), bHasFinalBindings, KeptResourceTable, KeptCounts);
		return;
	}
	if (Bindings.SBufferSRVs.Num() > 0 || Bindings.SBufferUAVs.Num() > 0 || Bindings.TextureUAVs.Num() > 0 || Bindings.TBufferUAVs.Num() > 0
		|| Bindings.InputAttachments.Num() > 0 || Bindings.AccelerationStructures.Num() > 0)
	{
		const char* FirstName = Bindings.SBufferSRVs.Num() ? Bindings.SBufferSRVs[0]->name
			: Bindings.SBufferUAVs.Num() ? Bindings.SBufferUAVs[0]->name
			: Bindings.TextureUAVs.Num() ? Bindings.TextureUAVs[0]->name
			: Bindings.TBufferUAVs.Num() ? Bindings.TBufferUAVs[0]->name
			: "unsupported";
		const FString Why = FString::Printf(TEXT("storage buffer/UAV/subpass unsupported in WebGL2 (%hs)"), FirstName ? FirstName : "");
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, *Why, bHasFinalBindings, KeptResourceTable, KeptCounts);
		return;
	}

	TArray<FWebGL2VertexInput> VertexInputs;
	if (Frequency == SF_Vertex)
	{
		for (const SpvReflectInterfaceVariable* Attribute : Bindings.InputAttributes)
		{
			if ((Attribute->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN) != 0)
			{
				continue;
			}
			VertexInputOf(*Attribute, VertexInputs.AddDefaulted_GetRef());
		}
	}

	// Grab SPIR-V with patched vertex input locations
	TArray<uint32> PatchedSpirv(Reflection.GetCode(), Reflection.GetCodeSize() / sizeof(uint32));

	// 5. Cross-compile SPIR-V -> #version 300 es via ShaderConductor / SPIRV-Cross
	CrossCompiler::FShaderConductorTarget TargetDesc;
	TargetDesc.Language = CrossCompiler::EShaderConductorLanguage::Essl;
	TargetDesc.Version = 300;
	TargetDesc.CompileFlags->SetDefine(TEXT("disable_explicit_binding"), 1);
	TargetDesc.CompileFlags->SetDefine(TEXT("force_ubo_std140_layout"), 1);
	TargetDesc.CompileFlags->SetDefine(TEXT("pad_ubo_blocks"), 1);
	TargetDesc.CompileFlags->SetDefine(TEXT("force_flattened_io_blocks"), 1);
	TargetDesc.CompileFlags->SetDefine(TEXT("relax_nan_checks"), 1);

	FString Essl;
	const bool bSpirvCrossOk = Compiler.CompileSpirvToSourceBuffer(
		DxcOptions,
		TargetDesc,
		PatchedSpirv.GetData(),
		uint32(PatchedSpirv.Num() * sizeof(uint32)),
		[&Essl](const void* Data, uint32 Size)
		{
			const FUTF8ToTCHAR Conv(reinterpret_cast<const ANSICHAR*>(Data), int32(Size));
			Essl = FString(Conv.Length(), Conv.Get());
		});

	if (!bSpirvCrossOk || Essl.IsEmpty())
	{
		Compiler.FlushErrors(Output.Errors);
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, TEXT("SPIRV-Cross ESSL 300 failed"), bHasFinalBindings, KeptResourceTable, KeptCounts);
		return;
	}

	// 6. Lower samplerBuffer -> 2D texelFetch & check for unsupported ES 3.1/3.2 extensions
	RewriteBufferTexturesInEssl(Essl);
	FString BadConstructReason;
	if (!CheckUnsupportedEsslConstructs(Essl, BadConstructReason))
	{
		FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount, *BadConstructReason, bHasFinalBindings, KeptResourceTable, KeptCounts);
		return;
	}

	// 7. Parse UBOs and combined/buffer samplers, prefix per-stage names to avoid VS/PS link collisions
	TArray<FWebGL2ShaderBinding> ShaderBindings;
	TArray<ANSICHAR> NamesBlob;
	TMap<FString, FString> SamplerRenames;

	// Build sorted texture/buffer name keys (longest first) for unambiguous SPIRV_Cross_Combined splitting
	TArray<FString> TextureNamesSorted;
	TextureNameToSlot.GetKeys(TextureNamesSorted);
	TextureNamesSorted.Sort([](const FString& A, const FString& B) { return A.Len() > B.Len(); });

	TArray<FString> TBufferNamesSorted;
	TBufferNameToSlot.GetKeys(TBufferNamesSorted);
	TBufferNamesSorted.Sort([](const FString& A, const FString& B) { return A.Len() > B.Len(); });

	TArray<FString> Lines;
	Essl.ParseIntoArrayLines(Lines, false);

	for (int32 LineIdx = 0; LineIdx < Lines.Num(); ++LineIdx)
	{
		FString Trimmed = Lines[LineIdx].TrimStartAndEnd();

		// A. UBO block: `layout(std140) uniform <BlockName>`
		if (Trimmed.StartsWith(TEXT("layout(")) && Trimmed.Contains(TEXT("std140")) && Trimmed.Contains(TEXT("uniform ")))
		{
			const int32 UniformPos = Lines[LineIdx].Find(TEXT("uniform "), ESearchCase::CaseSensitive);
			if (UniformPos != INDEX_NONE)
			{
				int32 NameStart = UniformPos + 8;
				while (NameStart < Lines[LineIdx].Len() && FChar::IsWhitespace(Lines[LineIdx][NameStart])) ++NameStart;
				int32 NameEnd = NameStart;
				while (NameEnd < Lines[LineIdx].Len() && IsIdentChar(Lines[LineIdx][NameEnd])) ++NameEnd;
				const FString BlockName = Lines[LineIdx].Mid(NameStart, NameEnd - NameStart);

				// Find opening `{` and closing `} <InstName>;`
				FString InstName;
				int32 BraceDepth = 0;
				int32 OpenBraceLine = -1;
				int32 CloseBraceLine = -1;
				bool bSawOpenBrace = false;
				for (int32 Scan = LineIdx; Scan < Lines.Num(); ++Scan)
				{
					const FString& L = Lines[Scan];
					for (int32 c = 0; c < L.Len(); ++c)
					{
						if (L[c] == TEXT('{'))
						{
							if (!bSawOpenBrace) OpenBraceLine = Scan;
							++BraceDepth;
							bSawOpenBrace = true;
						}
						else if (L[c] == TEXT('}'))
						{
							if (--BraceDepth == 0 && bSawOpenBrace)
							{
								CloseBraceLine = Scan;
								FString After = L.Mid(c + 1).TrimStartAndEnd();
								const int32 Semi = After.Find(TEXT(";"));
								if (Semi != INDEX_NONE) After.LeftInline(Semi);
								InstName = After.TrimStartAndEnd();
								Scan = Lines.Num();
								break;
							}
						}
					}
				}

				const FUboInfo* Info = nullptr;
				if (!InstName.IsEmpty())
				{
					Info = UboNameToInfo.Find(InstName);
				}
				if (!Info)
				{
					Info = UboNameToInfo.Find(BlockName);
				}
				if (!Info && BlockName.StartsWith(TEXT("type_")))
				{
					Info = UboNameToInfo.Find(BlockName.RightChop(5));
				}
				if (!Info && (InstName == TEXT("_Globals") || BlockName == TEXT("type__Globals") || BlockName == TEXT("type_Globals")))
				{
					Info = UboNameToInfo.Find(GlobalsName);
				}

				if (Info)
				{
					const FString PrefixedBlock = StagePrefix + BlockName;
					Lines[LineIdx].RemoveAt(NameStart, NameEnd - NameStart);
					Lines[LineIdx].InsertAt(NameStart, PrefixedBlock);

					uint32 PaddedBlockSize = Info->Size;
					int32 NewCloseBraceLine = CloseBraceLine;
					if (!PadStd140UniformBlockLines(Lines, LineIdx, OpenBraceLine, CloseBraceLine, Info->Binding, PaddedBlockSize, NewCloseBraceLine))
					{
						FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount,
							*FString::Printf(TEXT("UBO std140 padding unresolved for '%s'"), *BlockName),
							bHasFinalBindings, KeptResourceTable, KeptCounts);
						return;
					}

					FWebGL2ShaderBinding& Entry = ShaderBindings.AddDefaulted_GetRef();
					Entry.Kind = EWebGL2BindingKind::UniformBuffer;
					Entry.bPackedGlobals = Info->bPackedGlobals ? 1 : 0;
					Entry.UEIndex = Info->Slot;
					Entry.SamplerUEIndex = 0xFFFF;
					Entry.NameOffset = AppendBindingName(NamesBlob, PrefixedBlock);
					Entry.UniformSize = PaddedBlockSize;

					if (NewCloseBraceLine > LineIdx)
					{
						LineIdx = NewCloseBraceLine;
					}
				}
				else
				{
					FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount,
						*FString::Printf(TEXT("unresolved UBO '%s' (inst '%s')"), *BlockName, *InstName),
						bHasFinalBindings, KeptResourceTable, KeptCounts);
					return;
				}
			}
			continue;
		}

		// B. Sampler / buffer texture uniform: `uniform [highp|mediump|lowp] <samplerType> <VarName>;`
		if (Trimmed.StartsWith(TEXT("uniform ")) && Trimmed.EndsWith(TEXT(";")) && !Trimmed.Contains(TEXT("{")))
		{
			FString Body = Trimmed.Mid(8, Trimmed.Len() - 9).TrimStartAndEnd();
			TArray<FString> Tokens;
			Body.ParseIntoArrayWS(Tokens);
			// Strip optional precision qualifier
			int32 TokIdx = 0;
			while (TokIdx < Tokens.Num() && (Tokens[TokIdx] == TEXT("highp") || Tokens[TokIdx] == TEXT("mediump") || Tokens[TokIdx] == TEXT("lowp")))
			{
				++TokIdx;
			}
			if (TokIdx + 1 >= Tokens.Num())
			{
				continue;
			}
			const FString& TypeTok = Tokens[TokIdx];
			FString VarName = Tokens[TokIdx + 1];
			const int32 Bracket = VarName.Find(TEXT("["));
			if (Bracket != INDEX_NONE)
			{
				VarName.LeftInline(Bracket);
			}

			EWebGL2TextureDim TexDim = EWebGL2TextureDim::D2;
			EWebGL2SampleType SampleType = EWebGL2SampleType::Float;
			if (!ParseSamplerType(TypeTok, TexDim, SampleType))
			{
				// Plain uniform (e.g. SPIRV_Cross_BaseInstance): keep as-is
				continue;
			}

			bool bResolved = false;
			EWebGL2BindingKind Kind = EWebGL2BindingKind::CombinedSampler;
			uint16 TexSlot = 0;
			uint16 SampSlot = 0xFFFF;

			if (const uint16* FoundTBuf = TBufferNameToSlot.Find(VarName))
			{
				Kind = EWebGL2BindingKind::BufferTexture;
				TexSlot = *FoundTBuf;
				SampSlot = 0xFFFF;
				bResolved = true;
			}
			else if (const uint16* FoundTex = TextureNameToSlot.Find(VarName))
			{
				Kind = EWebGL2BindingKind::CombinedSampler;
				TexSlot = *FoundTex;
				SampSlot = 0xFFFF;
				bResolved = true;
			}
			else if (VarName.StartsWith(TEXT("SPIRV_Cross_Combined")))
			{
				const FString Rest = VarName.RightChop(20);
				for (const FString& TexName : TextureNamesSorted)
				{
					if (Rest.StartsWith(TexName))
					{
						const FString Suffix = Rest.RightChop(TexName.Len());
						if (Suffix == TEXT("SPIRV_Cross_DummySampler"))
						{
							Kind = EWebGL2BindingKind::CombinedSampler;
							TexSlot = TextureNameToSlot[TexName];
							SampSlot = 0xFFFF;
							bResolved = true;
							break;
						}
						if (const uint16* FoundSamp = SamplerNameToSlot.Find(Suffix))
						{
							Kind = EWebGL2BindingKind::CombinedSampler;
							TexSlot = TextureNameToSlot[TexName];
							SampSlot = *FoundSamp;
							bResolved = true;
							break;
						}
					}
				}
				if (!bResolved)
				{
					for (const FString& TBufName : TBufferNamesSorted)
					{
						if (Rest.StartsWith(TBufName))
						{
							const FString Suffix = Rest.RightChop(TBufName.Len());
							if (Suffix == TEXT("SPIRV_Cross_DummySampler") || SamplerNameToSlot.Contains(Suffix))
							{
								Kind = EWebGL2BindingKind::BufferTexture;
								TexSlot = TBufferNameToSlot[TBufName];
								SampSlot = 0xFFFF;
								bResolved = true;
								break;
							}
						}
					}
				}
			}

			if (!bResolved)
			{
				FinishWebGL2Stub(Input, Output, Stage, PriorErrorCount,
					*FString::Printf(TEXT("unresolved sampler uniform '%s' (%s)"), *VarName, *TypeTok),
					bHasFinalBindings, KeptResourceTable, KeptCounts);
				return;
			}

			const FString PrefixedVar = StagePrefix + VarName;
			SamplerRenames.Add(VarName, PrefixedVar);

			FWebGL2ShaderBinding& Entry = ShaderBindings.AddDefaulted_GetRef();
			Entry.Kind = Kind;
			Entry.TextureDim = TexDim;
			Entry.SampleType = SampleType;
			Entry.UEIndex = TexSlot;
			Entry.SamplerUEIndex = SampSlot;
			Entry.NameOffset = AppendBindingName(NamesBlob, PrefixedVar);
		}
	}

	// Reassemble modified lines and apply whole-word sampler renames
	Essl.Reset();
	for (const FString& L : Lines)
	{
		Essl += L;
		Essl += TEXT("\n");
	}
	ApplyWholeWordRenames(Essl, SamplerRenames);

	// ES 3.10 bitfieldReverse() is not in WebGL2 / ESSL 300; inject a pure-ES3.00 helper when referenced (e.g. CubeMapFilter)
	if (Essl.Contains(TEXT("bitfieldReverse(")) && !Essl.Contains(TEXT("uint bitfieldReverse(")))
	{
		static const TCHAR* BitfieldReversePolyfill =
			TEXT("\nuint bitfieldReverse(uint x) {\n")
			TEXT("    x = ((x & 0x55555555u) << 1u) | ((x & 0xAAAAAAAAu) >> 1u);\n")
			TEXT("    x = ((x & 0x33333333u) << 2u) | ((x & 0xCCCCCCCCu) >> 2u);\n")
			TEXT("    x = ((x & 0x0F0F0F0Fu) << 4u) | ((x & 0xF0F0F0F0u) >> 4u);\n")
			TEXT("    x = ((x & 0x00FF00FFu) << 8u) | ((x & 0xFF00FF00u) >> 8u);\n")
			TEXT("    return (x << 16u) | (x >> 16u);\n")
			TEXT("}\n")
			TEXT("int bitfieldReverse(int x) { return int(bitfieldReverse(uint(x))); }\n");
		const int32 AnchorIdx = Essl.Find(TEXT("precision highp int;\n"));
		if (AnchorIdx != INDEX_NONE)
		{
			Essl.InsertAt(AnchorIdx + 21, BitfieldReversePolyfill);
		}
		else
		{
			const int32 VerEnd = Essl.Find(TEXT("\n"));
			if (VerEnd != INDEX_NONE)
			{
				Essl.InsertAt(VerEnd + 1, BitfieldReversePolyfill);
			}
		}
	}

	if (Input.DumpDebugInfoEnabled())
	{
		FFileHelper::SaveStringToFile(Essl, *FPaths::Combine(Input.DumpDebugInfoPath, TEXT("Output.essl")));
	}

	const FTCHARToUTF8 EsslUtf8(*Essl);
	TArray<uint8> Container = WebGL2WriteShaderCode(
		Stage,
		false,
		ShaderBindings,
		VertexInputs,
		NamesBlob,
		FAnsiStringView(EsslUtf8.Get(), EsslUtf8.Length()),
		KeptResourceTable);

	Output.ShaderCode.GetWriteAccess().Append(Container);
	Output.ShaderCode.AddOptionalData(KeptCounts);
	if (Input.Environment.CompilerFlags.Contains(CFLAG_ExtraShaderData))
	{
		Output.ShaderCode.AddOptionalData(FShaderCodeName::Key, TCHAR_TO_UTF8(*Input.GenerateShaderName()));
	}
	Output.Target = Input.Target;
	Output.bSucceeded = true;
	Output.SerializeShaderCodeValidation();
	Parser.ValidateShaderParameterTypes(Input, true, Output);
	Compiler.FlushErrors(Output.Errors);
}
