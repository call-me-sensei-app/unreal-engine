// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// WebGL2 RHI command context: program link cache, FBO cache, render passes, SRT/UB/sampler binding, vertex setup, and draws.

#include "WebGL2Private.h"
#include "Misc/Crc.h"
#include "PipelineStateCache.h"
#include "RHICommandList.h"
#include "RHICoreStats.h"
#include "RHIStaticStates.h"

namespace
{
	// ------------------------------------------------------------------------------------------------------------------
	// Executor-side GL state & caches

	struct FWebGL2LinkedUbo
	{
		uint8 Stage = 0; // 0=VS, 1=PS
		uint8 bPackedGlobals = 0;
		uint16 UEIndex = 0;
		uint32 BindingPoint = 0;
		uint32 UniformSize = 0;
	};

	struct FWebGL2LinkedTex
	{
		uint8 Stage = 0;
		EWebGL2BindingKind Kind = EWebGL2BindingKind::CombinedSampler;
		EWebGL2TextureDim Dim = EWebGL2TextureDim::D2;
		EWebGL2SampleType SampleType = EWebGL2SampleType::Float;
		uint16 UEIndex = 0;
		uint16 SamplerUEIndex = 0xFFFF;
		uint32 Unit = 0;
	};

	struct FWebGL2Program
	{
		GLuint Program = 0;
		bool bValid = false;
		GLint BaseInstanceLoc = -1;
		TArray<FWebGL2LinkedUbo> Ubos;
		TArray<FWebGL2LinkedTex> Textures;
	};

	struct FProgramKey
	{
		uint64 VSId = 0;
		uint64 PSId = 0;
		bool operator==(const FProgramKey& O) const { return VSId == O.VSId && PSId == O.PSId; }
		friend uint32 GetTypeHash(const FProgramKey& K) { return HashCombine(GetTypeHash(K.VSId), GetTypeHash(K.PSId)); }
	};

	struct FFboKey
	{
		static constexpr int32 MaxColors = 8;
		GLuint ColorTex[MaxColors] = {};
		uint8 ColorMip[MaxColors] = {};
		uint16 ColorSlice[MaxColors] = {};
		uint8 NumColors = 0;
		GLuint DepthTex = 0;
		uint8 DepthMip = 0;
		uint16 DepthSlice = 0;
		bool bHasStencil = false;
		bool operator==(const FFboKey& O) const
		{
			if (NumColors != O.NumColors || DepthTex != O.DepthTex || DepthMip != O.DepthMip
				|| DepthSlice != O.DepthSlice || bHasStencil != O.bHasStencil)
			{
				return false;
			}
			for (uint8 i = 0; i < NumColors; ++i)
			{
				if (ColorTex[i] != O.ColorTex[i] || ColorMip[i] != O.ColorMip[i] || ColorSlice[i] != O.ColorSlice[i])
				{
					return false;
				}
			}
			return true;
		}
		friend uint32 GetTypeHash(const FFboKey& K)
		{
			uint32 H = HashCombine(GetTypeHash(K.NumColors), GetTypeHash(K.DepthTex));
			H = HashCombine(H, HashCombine(GetTypeHash(K.DepthMip), HashCombine(GetTypeHash(K.DepthSlice), GetTypeHash(K.bHasStencil))));
			for (uint8 i = 0; i < K.NumColors; ++i)
			{
				H = HashCombine(H, GetTypeHash(K.ColorTex[i]));
				H = HashCombine(H, HashCombine(GetTypeHash(K.ColorMip[i]), GetTypeHash(K.ColorSlice[i])));
			}
			return H;
		}
	};

	struct FStageBindings
	{
		TArray<uint8> Globals;
		TArray<TRefCountPtr<FRHIUniformBuffer>> UniformBuffers;
		TArray<TRefCountPtr<FRHIShaderResourceView>> UniformBlocks;
		TArray<TRefCountPtr<FRHIResource>> Textures;
		TArray<TRefCountPtr<FRHISamplerState>> Samplers;
	};

	struct FStreamSource
	{
		TRefCountPtr<FWebGL2Buffer> Buffer;
		uint32 Offset = 0;
	};

	struct FWebGL2ExecState
	{
		TMap<FProgramKey, FWebGL2Program> ProgramCache;
		TMap<FFboKey, GLuint> FboCache;
		TMap<uint32, GLuint> DummyTextures;
		GLuint SharedVao = 0;
		GLuint NearestClampSampler = 0;
		GLuint ShadowCompareSampler = 0;
		GLuint GlobalsUbo[2] = { 0, 0 }; // VS & PS loose packed globals UBOs
		uint32 GlobalsUboSize[2] = { 0, 0 };
		GLuint ZeroUbo = 0;
		GLuint EmptyFS = 0;

		// Current render pass
		bool bInRenderPass = false;
		GLuint ActiveFbo = 0;
		GLuint ActiveColorTex[8] = {};
		GLuint ActiveDepthTex = 0;
		int32 ActivePassWidth = 0;
		int32 ActivePassHeight = 0;
		int32 ActiveNumColors = 0;
		bool bActiveHasDepth = false;
		bool bActiveHasStencil = false;
		TArray<TRefCountPtr<FWebGL2Texture>, TInlineAllocator<9>> PassTextures;
		TRefCountPtr<FWebGL2Texture> ResolveSrc[8];
		TRefCountPtr<FWebGL2Texture> ResolveDst[8];

		// Pipeline & draw state
		TRefCountPtr<FWebGL2GraphicsPipelineState> PSO;
		uint32 StencilRef = 0;
		FLinearColor BlendFactor = FLinearColor::White;
		FStreamSource Streams[16];
		uint32 EnabledAttribMask = 0;
		FStageBindings Stage[2]; // 0=VS, 1=PS
		TArray<TRefCountPtr<FRHIUniformBuffer>> StaticUniformBuffers;

		// Viewport & scissor
		int32 ViewX = 0, ViewY = 0, ViewW = 1, ViewH = 1;
		float ViewMinZ = 0.0f, ViewMaxZ = 1.0f;
		bool bScissorEnabled = false;
		int32 ScissorX = 0, ScissorY = 0, ScissorW = 0, ScissorH = 0;
	};

	FWebGL2ExecState& Exec()
	{
		static FWebGL2ExecState State;
		return State;
	}

	void EnsureCommonGLObjects()
	{
#if PLATFORM_WASM
		FWebGL2ExecState& S = Exec();
		if (!S.SharedVao)
		{
			glGenVertexArrays(1, &S.SharedVao);
			glBindVertexArray(S.SharedVao);
		}
		if (!S.NearestClampSampler)
		{
			glGenSamplers(1, &S.NearestClampSampler);
			glSamplerParameteri(S.NearestClampSampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glSamplerParameteri(S.NearestClampSampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
			glSamplerParameteri(S.NearestClampSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glSamplerParameteri(S.NearestClampSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glSamplerParameteri(S.NearestClampSampler, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
		}
		if (!S.ShadowCompareSampler)
		{
			glGenSamplers(1, &S.ShadowCompareSampler);
			glSamplerParameteri(S.ShadowCompareSampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glSamplerParameteri(S.ShadowCompareSampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glSamplerParameteri(S.ShadowCompareSampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
			glSamplerParameteri(S.ShadowCompareSampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
			glSamplerParameteri(S.ShadowCompareSampler, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
			glSamplerParameteri(S.ShadowCompareSampler, GL_TEXTURE_COMPARE_FUNC, GL_LESS);
		}
		if (!S.ZeroUbo)
		{
			glGenBuffers(1, &S.ZeroUbo);
			glBindBuffer(GL_UNIFORM_BUFFER, S.ZeroUbo);
			TArray<uint8> Zeros;
			Zeros.SetNumZeroed(262144);
			glBufferData(GL_UNIFORM_BUFFER, GLsizeiptr(Zeros.Num()), Zeros.GetData(), GL_STATIC_DRAW);
			glBindBuffer(GL_UNIFORM_BUFFER, 0);
		}
#endif
	}

	GLenum GLTargetForDim(EWebGL2TextureDim Dim)
	{
#if PLATFORM_WASM
		switch (Dim)
		{
		case EWebGL2TextureDim::D2Array: return GL_TEXTURE_2D_ARRAY;
		case EWebGL2TextureDim::Cube: return GL_TEXTURE_CUBE_MAP;
		case EWebGL2TextureDim::D3: return GL_TEXTURE_3D;
		default: return GL_TEXTURE_2D;
		}
#else
		return 0;
#endif
	}

	GLuint GetDummyTexture(EWebGL2TextureDim Dim, EWebGL2SampleType Type)
	{
#if PLATFORM_WASM
		FWebGL2ExecState& S = Exec();
		const uint32 Key = uint32(Dim) | (uint32(Type) << 8);
		if (GLuint* Found = S.DummyTextures.Find(Key))
		{
			return *Found;
		}
		GLuint Tex = 0;
		glGenTextures(1, &Tex);
		const GLenum Target = GLTargetForDim(Dim);
		glBindTexture(Target, Tex);

		GLenum InternalFmt = GL_RGBA8;
		GLenum UploadFmt = GL_RGBA;
		GLenum UploadType = GL_UNSIGNED_BYTE;
		if (Type == EWebGL2SampleType::Shadow)
		{
			InternalFmt = GL_DEPTH_COMPONENT32F; UploadFmt = GL_DEPTH_COMPONENT; UploadType = GL_FLOAT;
		}
		else if (Type == EWebGL2SampleType::Sint)
		{
			InternalFmt = GL_RGBA32I; UploadFmt = GL_RGBA_INTEGER; UploadType = GL_INT;
		}
		else if (Type == EWebGL2SampleType::Uint)
		{
			InternalFmt = GL_RGBA32UI; UploadFmt = GL_RGBA_INTEGER; UploadType = GL_UNSIGNED_INT;
		}

		static const uint8 Zero[64] = {};
		if (Target == GL_TEXTURE_2D)
		{
			glTexStorage2D(GL_TEXTURE_2D, 1, InternalFmt, 1, 1);
			if (Type != EWebGL2SampleType::Shadow) glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, UploadFmt, UploadType, Zero);
		}
		else if (Target == GL_TEXTURE_CUBE_MAP)
		{
			glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, InternalFmt, 1, 1);
			if (Type != EWebGL2SampleType::Shadow)
			{
				for (int f = 0; f < 6; ++f) glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 1, 1, UploadFmt, UploadType, Zero);
			}
		}
		else
		{
			glTexStorage3D(Target, 1, InternalFmt, 1, 1, 1);
			if (Type != EWebGL2SampleType::Shadow) glTexSubImage3D(Target, 0, 0, 0, 0, 1, 1, 1, UploadFmt, UploadType, Zero);
		}
		glTexParameteri(Target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(Target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(Target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(Target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindTexture(Target, 0);
		S.DummyTextures.Add(Key, Tex);
		return Tex;
#else
		return 0;
#endif
	}

	// ------------------------------------------------------------------------------------------------------------------
	// Shader program cache

	FWebGL2Program* GetOrLinkProgram(FWebGL2VertexShader* VS, FWebGL2PixelShader* PS)
	{
#if PLATFORM_WASM
		if (!VS)
		{
			return nullptr;
		}
		FWebGL2ExecState& S = Exec();
		FProgramKey Key{ VS->ShaderId, PS ? PS->ShaderId : 0ull };
		if (FWebGL2Program* Found = S.ProgramCache.Find(Key))
		{
			return Found->bValid ? Found : nullptr;
		}
		FWebGL2Program& Entry = S.ProgramCache.Add(Key);
		if (VS->bIsStub || (PS && PS->bIsStub))
		{
			return nullptr;
		}
		GLuint VsObj = VS->EnsureCompiled();
		GLuint PsObj = 0;
		if (PS)
		{
			PsObj = PS->EnsureCompiled();
			if (!PsObj) return nullptr;
		}
		else
		{
			// Depth-only pass without a pixel shader: use a minimal empty ES 3.0 fragment shader
			if (!S.EmptyFS)
			{
				S.EmptyFS = glCreateShader(GL_FRAGMENT_SHADER);
				const char* EmptySrc = "#version 300 es\nprecision highp float;\nvoid main(){}\n";
				glShaderSource(S.EmptyFS, 1, &EmptySrc, nullptr);
				glCompileShader(S.EmptyFS);
			}
			PsObj = S.EmptyFS;
		}
		if (!VsObj || !PsObj)
		{
			return nullptr;
		}

		GLuint Prog = glCreateProgram();
		glAttachShader(Prog, VsObj);
		glAttachShader(Prog, PsObj);
		glLinkProgram(Prog);
		GLint Linked = GL_FALSE;
		glGetProgramiv(Prog, GL_LINK_STATUS, &Linked);
		if (!Linked)
		{
			GLint LogLen = 0;
			glGetProgramiv(Prog, GL_INFO_LOG_LENGTH, &LogLen);
			TArray<char> Log;
			Log.SetNumZeroed(FMath::Max(LogLen + 1, 256));
			glGetProgramInfoLog(Prog, Log.Num(), nullptr, Log.GetData());
			const int32 ErrNum = GWebGL2ErrorCount.fetch_add(1) + 1;
			if (ErrNum <= 24)
			{
				WebGL2PrintErrorLine(FString::Printf(TEXT("WebGL2 program link failed (#%d): %s"), ErrNum, UTF8_TO_TCHAR(Log.GetData())));
			}
			glDeleteProgram(Prog);
			return nullptr;
		}

		Entry.Program = Prog;
		Entry.bValid = true;
		Entry.BaseInstanceLoc = glGetUniformLocation(Prog, "SPIRV_Cross_BaseInstance");

		glUseProgram(Prog);
		uint32 NextUboPoint = 0;
		uint32 NextTexUnit = 0;
		auto BindStage = [&](FWebGL2ShaderData* Shader, uint8 StageIdx)
		{
			if (!Shader) return;
			for (const FWebGL2ShaderBinding& B : Shader->Bindings)
			{
				const char* Name = Shader->BindingName(B);
				if (!Name || !Name[0]) continue;
				if (B.Kind == EWebGL2BindingKind::UniformBuffer)
				{
					const GLuint BlockIdx = glGetUniformBlockIndex(Prog, Name);
					if (BlockIdx != GL_INVALID_INDEX && int32(NextUboPoint) < GWebGL2.MaxUniformBufferBindings)
					{
						GLint BlockSize = 0;
						glGetActiveUniformBlockiv(Prog, BlockIdx, GL_UNIFORM_BLOCK_DATA_SIZE, &BlockSize);
						const uint32 ReqSize = Align(FMath::Max<uint32>(B.UniformSize, uint32(FMath::Max(BlockSize, 16))), 16u);
						glUniformBlockBinding(Prog, BlockIdx, NextUboPoint);
						Entry.Ubos.Add({ StageIdx, B.bPackedGlobals, B.UEIndex, NextUboPoint++, ReqSize });
					}
				}
				else
				{
					const GLint Loc = glGetUniformLocation(Prog, Name);
					if (Loc >= 0 && int32(NextTexUnit) < GWebGL2.MaxCombinedTextureUnits)
					{
						glUniform1i(Loc, GLint(NextTexUnit));
						Entry.Textures.Add({ StageIdx, B.Kind, B.TextureDim, B.SampleType, B.UEIndex, B.SamplerUEIndex, NextTexUnit++ });
					}
				}
			}
		};
		BindStage(VS, 0);
		BindStage(PS, 1);
		return &Entry;
#else
		return nullptr;
#endif
	}

	// ------------------------------------------------------------------------------------------------------------------
	// Shader resource table expansion (identical to WebGPUBindGroups.cpp)

	enum class ESlotKind : uint64 { Texture = 0, Sampler = 1, UniformBlock = 2 };

	void BuildResourceSlots(FWebGL2ShaderData* Shader)
	{
		Shader->bResourceSlotsBuilt = true;
		Shader->ResourceSlots.Reset();
		if (!Shader->RHIShader) return;
		const FShaderResourceTable& SRT = Shader->RHIShader->GetShaderResourceTable();
		uint32 Bits = SRT.ResourceTableBits;
		while (Bits)
		{
			const int32 BufferIndex = FMath::CountTrailingZeros(Bits);
			Bits &= Bits - 1;
			auto Add = [&](const TArray<uint32>& Map, ESlotKind Kind)
			{
				if (!Map.IsValidIndex(BufferIndex) || Map[BufferIndex] == 0) return;
				for (int32 Off = Map[BufferIndex]; Map.IsValidIndex(Off) && int32(FRHIResourceTableEntry::GetUniformBufferIndex(Map[Off])) == BufferIndex; ++Off)
				{
					Shader->ResourceSlots.Add((uint64(Kind) << 60)
						| (uint64(FRHIResourceTableEntry::GetBindIndex(Map[Off]) & 0xFFFF) << 32)
						| (uint64(BufferIndex & 0xFFFF) << 16)
						| uint64(FRHIResourceTableEntry::GetResourceIndex(Map[Off]) & 0xFFFF));
				}
			};
			Add(SRT.TextureMap, ESlotKind::Texture);
			Add(SRT.ShaderResourceViewMap, ESlotKind::Texture);
			Add(SRT.SamplerMap, ESlotKind::Sampler);
			Add(SRT.UniformBlockMap, ESlotKind::UniformBlock);
		}
	}

	FRHIUniformBuffer* ResolveStageUB(FWebGL2ShaderData* Shader, FStageBindings& Bindings, uint16 BufferIndex)
	{
		FWebGL2ExecState& S = Exec();
		if (Shader && Shader->RHIShader)
		{
			const TArray<FUniformBufferStaticSlot>& Slots = Shader->RHIShader->GetStaticSlots();
			if (Slots.IsValidIndex(BufferIndex))
			{
				const FUniformBufferStaticSlot Slot = Slots[BufferIndex];
				if (IsUniformBufferStaticSlotValid(Slot) && S.StaticUniformBuffers.IsValidIndex(Slot) && S.StaticUniformBuffers[Slot])
				{
					return S.StaticUniformBuffers[Slot].GetReference();
				}
			}
		}
		return Bindings.UniformBuffers.IsValidIndex(BufferIndex) ? Bindings.UniformBuffers[BufferIndex].GetReference() : nullptr;
	}

	template <typename TPtr>
	void SetSlot(TArray<TRefCountPtr<TPtr>>& Array, uint16 Index, TPtr* Value)
	{
		if (Array.Num() <= int32(Index)) { Array.SetNum(int32(Index) + 1); }
		Array[Index] = Value;
	}

	void ExpandResourceTable(FWebGL2ShaderData* Shader, FStageBindings& Bindings)
	{
		if (!Shader) return;
		if (!Shader->bResourceSlotsBuilt)
		{
			BuildResourceSlots(Shader);
		}
		for (uint64 Packed : Shader->ResourceSlots)
		{
			const ESlotKind Kind = ESlotKind(Packed >> 60);
			const uint16 BindIndex = uint16((Packed >> 32) & 0xFFFF);
			const uint16 BufferIndex = uint16((Packed >> 16) & 0xFFFF);
			const uint16 ResIndex = uint16(Packed & 0xFFFF);
			FWebGL2UniformBuffer* UB = static_cast<FWebGL2UniformBuffer*>(ResolveStageUB(Shader, Bindings, BufferIndex));
			if (!UB || !UB->ExecutorResourceTable.IsValidIndex(ResIndex)) continue;
			FRHIResource* Res = UB->ExecutorResourceTable[ResIndex].GetReference();
			if (Kind == ESlotKind::Texture)
			{
				SetSlot(Bindings.Textures, BindIndex, Res);
			}
			else if (Kind == ESlotKind::Sampler)
			{
				SetSlot(Bindings.Samplers, BindIndex, Res ? static_cast<FRHISamplerState*>(Res) : nullptr);
			}
			else if (Kind == ESlotKind::UniformBlock)
			{
				FRHIShaderResourceView* SRV = (Res && Res->GetType() == RRT_ShaderResourceView) ? static_cast<FRHIShaderResourceView*>(Res) : nullptr;
				SetSlot(Bindings.UniformBlocks, BindIndex, SRV);
			}
		}
	}

	FWebGL2Texture* UnwrapTexture(FRHIResource* Res)
	{
		if (!Res) return nullptr;
		if (Res->GetType() == RRT_TextureReference)
		{
			FRHITexture* Inner = static_cast<FWebGL2TextureReference*>(Res)->ExecutorTexture.GetReference();
			return Inner ? static_cast<FWebGL2Texture*>(Inner->GetTextureBaseRHI()) : nullptr;
		}
		if (Res->GetType() == RRT_Texture)
		{
			return static_cast<FWebGL2Texture*>(static_cast<FRHITexture*>(Res)->GetTextureBaseRHI());
		}
		return nullptr;
	}

	// ------------------------------------------------------------------------------------------------------------------
	// GL state translation helpers

	GLenum GLCompare(ECompareFunction F)
	{
#if PLATFORM_WASM
		switch (F)
		{
		case CF_Less: return GL_LESS;
		case CF_LessEqual: return GL_LEQUAL;
		case CF_Greater: return GL_GREATER;
		case CF_GreaterEqual: return GL_GEQUAL;
		case CF_Equal: return GL_EQUAL;
		case CF_NotEqual: return GL_NOTEQUAL;
		case CF_Never: return GL_NEVER;
		default: return GL_ALWAYS;
		}
#else
		return 0;
#endif
	}

	GLenum GLBlendFactor(EBlendFactor F)
	{
#if PLATFORM_WASM
		switch (F)
		{
		case BF_Zero: return GL_ZERO;
		case BF_One: return GL_ONE;
		case BF_SourceColor: return GL_SRC_COLOR;
		case BF_InverseSourceColor: return GL_ONE_MINUS_SRC_COLOR;
		case BF_SourceAlpha: return GL_SRC_ALPHA;
		case BF_InverseSourceAlpha: return GL_ONE_MINUS_SRC_ALPHA;
		case BF_DestAlpha: return GL_DST_ALPHA;
		case BF_InverseDestAlpha: return GL_ONE_MINUS_DST_ALPHA;
		case BF_DestColor: return GL_DST_COLOR;
		case BF_InverseDestColor: return GL_ONE_MINUS_DST_COLOR;
		case BF_ConstantBlendFactor: return GL_CONSTANT_COLOR;
		case BF_InverseConstantBlendFactor: return GL_ONE_MINUS_CONSTANT_COLOR;
		default: return GL_ONE;
		}
#else
		return 0;
#endif
	}

	GLenum GLBlendOp(EBlendOperation Op)
	{
#if PLATFORM_WASM
		switch (Op)
		{
		case BO_Subtract: return GL_FUNC_SUBTRACT;
		case BO_Min: return GL_MIN;
		case BO_Max: return GL_MAX;
		case BO_ReverseSubtract: return GL_FUNC_REVERSE_SUBTRACT;
		default: return GL_FUNC_ADD;
		}
#else
		return 0;
#endif
	}

	GLenum GLStencilOp(EStencilOp Op)
	{
#if PLATFORM_WASM
		switch (Op)
		{
		case SO_Zero: return GL_ZERO;
		case SO_Replace: return GL_REPLACE;
		case SO_SaturatedIncrement: return GL_INCR;
		case SO_SaturatedDecrement: return GL_DECR;
		case SO_Invert: return GL_INVERT;
		case SO_Increment: return GL_INCR_WRAP;
		case SO_Decrement: return GL_DECR_WRAP;
		default: return GL_KEEP;
		}
#else
		return 0;
#endif
	}

	GLenum GLPrimitiveMode(EPrimitiveType Type)
	{
#if PLATFORM_WASM
		switch (Type)
		{
		case PT_TriangleStrip: return GL_TRIANGLE_STRIP;
		case PT_LineList: return GL_LINES;
		case PT_PointList: return GL_POINTS;
		default: return GL_TRIANGLES;
		}
#else
		return 0;
#endif
	}

	uint32 VertexCountForPrimitives(EPrimitiveType Type, uint32 NumPrimitives)
	{
		switch (Type)
		{
		case PT_TriangleList: return NumPrimitives * 3;
		case PT_TriangleStrip: return NumPrimitives + 2;
		case PT_LineList: return NumPrimitives * 2;
		case PT_PointList: return NumPrimitives;
		default: return NumPrimitives * 3;
		}
	}

	// Apply blend, rasterizer, depth-stencil, viewport, scissor, UBOs, textures, and vertex attributes before draw
	bool PrepareDraw(FWebGL2Program*& OutProg, int32 BaseVertexIndex, uint32 FirstInstance)
	{
#if PLATFORM_WASM
		FWebGL2ExecState& S = Exec();
		if (!S.bInRenderPass || !S.PSO || !S.PSO->VertexShader)
		{
			return false;
		}
		EnsureCommonGLObjects();

		OutProg = GetOrLinkProgram(S.PSO->VertexShader.GetReference(), S.PSO->PixelShader.GetReference());
		if (!OutProg || !OutProg->bValid)
		{
			GWebGL2RejectedDrawCount.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		glUseProgram(OutProg->Program);

		// 1. Viewport & Scissor (offscreen FBOs have top-down Y matching UE because ShaderConductor flip_vert_y = true)
		glViewport(S.ViewX, S.ViewY, S.ViewW, S.ViewH);
		glDepthRangef(S.ViewMinZ, S.ViewMaxZ);
		if (S.bScissorEnabled)
		{
			glEnable(GL_SCISSOR_TEST);
			glScissor(S.ScissorX, S.ScissorY, S.ScissorW, S.ScissorH);
		}
		else
		{
			glDisable(GL_SCISSOR_TEST);
		}

		// 2. Rasterizer state (flip_vert_y = true flips CCW <-> CW, so FrontFace = GL_CW restores UE's winding & gl_FrontFacing!)
		glFrontFace(GL_CW);
		if (S.PSO->RasterizerState)
		{
			const FRasterizerStateInitializerRHI& R = S.PSO->RasterizerState->Initializer;
			if (R.CullMode == CM_None)
			{
				glDisable(GL_CULL_FACE);
			}
			else
			{
				glEnable(GL_CULL_FACE);
				glCullFace(R.CullMode == CM_CW ? GL_BACK : GL_FRONT);
			}
			if (R.DepthBias != 0.0f || R.SlopeScaleDepthBias != 0.0f)
			{
				glEnable(GL_POLYGON_OFFSET_FILL);
				glPolygonOffset(R.SlopeScaleDepthBias, R.DepthBias * 65536.0f);
			}
			else
			{
				glDisable(GL_POLYGON_OFFSET_FILL);
			}
		}
		else
		{
			glDisable(GL_CULL_FACE);
			glDisable(GL_POLYGON_OFFSET_FILL);
		}

		// 3. Depth & Stencil state
		if (S.PSO->DepthStencilState)
		{
			const FDepthStencilStateInitializerRHI& D = S.PSO->DepthStencilState->Initializer;
			const bool bDepthTest = S.bActiveHasDepth && (D.bEnableDepthWrite || D.DepthTest != CF_Always);
			if (bDepthTest)
			{
				glEnable(GL_DEPTH_TEST);
				glDepthFunc(GLCompare(D.DepthTest));
			}
			else
			{
				glDisable(GL_DEPTH_TEST);
			}
			glDepthMask((S.bActiveHasDepth && D.bEnableDepthWrite) ? GL_TRUE : GL_FALSE);

			if (S.bActiveHasStencil && (D.bEnableFrontFaceStencil || D.bEnableBackFaceStencil))
			{
				glEnable(GL_STENCIL_TEST);
				glStencilFuncSeparate(GL_FRONT, GLCompare(D.FrontFaceStencilTest), GLint(S.StencilRef), D.StencilReadMask);
				glStencilOpSeparate(GL_FRONT, GLStencilOp(D.FrontFaceStencilFailStencilOp), GLStencilOp(D.FrontFaceDepthFailStencilOp), GLStencilOp(D.FrontFacePassStencilOp));
				glStencilFuncSeparate(GL_BACK, GLCompare(D.BackFaceStencilTest), GLint(S.StencilRef), D.StencilReadMask);
				glStencilOpSeparate(GL_BACK, GLStencilOp(D.BackFaceStencilFailStencilOp), GLStencilOp(D.BackFaceDepthFailStencilOp), GLStencilOp(D.BackFacePassStencilOp));
				glStencilMask(D.StencilWriteMask);
			}
			else
			{
				glDisable(GL_STENCIL_TEST);
				glStencilMask(0);
			}
		}
		else
		{
			glDisable(GL_DEPTH_TEST);
			glDepthMask(GL_FALSE);
			glDisable(GL_STENCIL_TEST);
		}

		// 4. Blend state (RT0; WebGL2 core applies blend state globally across draw buffers)
		if (S.PSO->BlendState)
		{
			const FBlendStateInitializerRHI::FRenderTarget& RT = S.PSO->BlendState->Initializer.RenderTargets[0];
			const bool bBlend = (RT.ColorBlendOp != BO_Add || RT.ColorSrcBlend != BF_One || RT.ColorDestBlend != BF_Zero
				|| RT.AlphaBlendOp != BO_Add || RT.AlphaSrcBlend != BF_One || RT.AlphaDestBlend != BF_Zero);
			if (bBlend)
			{
				glEnable(GL_BLEND);
				glBlendEquationSeparate(GLBlendOp(RT.ColorBlendOp), GLBlendOp(RT.AlphaBlendOp));
				glBlendFuncSeparate(GLBlendFactor(RT.ColorSrcBlend), GLBlendFactor(RT.ColorDestBlend),
					GLBlendFactor(RT.AlphaSrcBlend), GLBlendFactor(RT.AlphaDestBlend));
				glBlendColor(S.BlendFactor.R, S.BlendFactor.G, S.BlendFactor.B, S.BlendFactor.A);
			}
			else
			{
				glDisable(GL_BLEND);
			}
			const EColorWriteMask M = RT.ColorWriteMask;
			glColorMask((M & CW_RED) != 0, (M & CW_GREEN) != 0, (M & CW_BLUE) != 0, (M & CW_ALPHA) != 0);
		}
		else
		{
			glDisable(GL_BLEND);
			glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		}

		// 5. Expand Shader Resource Tables (textures/samplers/uniform-blocks inside UniformBuffers)
		S.Stage[0].UniformBlocks.Reset();
		S.Stage[1].UniformBlocks.Reset();
		ExpandResourceTable(S.PSO->VertexShader.GetReference(), S.Stage[0]);
		if (S.PSO->PixelShader)
		{
			ExpandResourceTable(S.PSO->PixelShader.GetReference(), S.Stage[1]);
		}

		// 6. Bind Uniform Buffers (including packed loose _Globals and SRV-backed UniformBlocks like UBO_InstanceCulling_BatchedPrimitiveData)
		for (const FWebGL2LinkedUbo& U : OutProg->Ubos)
		{
			FStageBindings& StageB = S.Stage[U.Stage];
			if (U.bPackedGlobals)
			{
				const uint32 Needed = FMath::Max<uint32>(Align(uint32(StageB.Globals.Num()), 16u), FMath::Max(U.UniformSize, 16u));
				if (StageB.Globals.Num() < int32(Needed))
				{
					StageB.Globals.SetNumZeroed(int32(Needed));
				}
				if (!S.GlobalsUbo[U.Stage])
				{
					glGenBuffers(1, &S.GlobalsUbo[U.Stage]);
				}
				glBindBuffer(GL_UNIFORM_BUFFER, S.GlobalsUbo[U.Stage]);
				glBufferData(GL_UNIFORM_BUFFER, GLsizeiptr(Needed), StageB.Globals.GetData(), GL_STREAM_DRAW);
				glBindBufferRange(GL_UNIFORM_BUFFER, U.BindingPoint, S.GlobalsUbo[U.Stage], 0, GLsizeiptr(Needed));
			}
			else if (StageB.UniformBlocks.IsValidIndex(U.UEIndex) && StageB.UniformBlocks[U.UEIndex])
			{
				FWebGL2ShaderResourceView* BlockSRV = static_cast<FWebGL2ShaderResourceView*>(StageB.UniformBlocks[U.UEIndex].GetReference());
				FWebGL2Buffer* Buf = BlockSRV->GetBuffer() ? static_cast<FWebGL2Buffer*>(BlockSRV->GetBuffer()) : nullptr;
				if (Buf)
				{
					Buf->EnsureGLBuffer();
				}
				const uint64 RawOffset = uint64(BlockSRV->GetDesc().Buffer.SRV.OffsetInBytes) + uint64(BlockSRV->UniformBlockDynamicOffset);
				const uint64 AlignMask = uint64(FMath::Max(1, GWebGL2.UniformBufferOffsetAlignment));
				const bool bOffsetAligned = (RawOffset % AlignMask) == 0;
				if (Buf && Buf->Buffer && bOffsetAligned)
				{
					const uint64 MinEnd = RawOffset + uint64(U.UniformSize);
					if (Buf->AllocatedSize < MinEnd)
					{
						const uint64 OldSize = Buf->StatsSize;
						const uint64 NewSize = Align(MinEnd, 256ull);
						GLuint NewBuf = 0;
						glGenBuffers(1, &NewBuf);
						TArray<uint8> Zeros;
						Zeros.SetNumZeroed(int32(NewSize));
						glBindBuffer(GL_COPY_WRITE_BUFFER, NewBuf);
						glBufferData(GL_COPY_WRITE_BUFFER, GLsizeiptr(NewSize), Zeros.GetData(), GL_DYNAMIC_DRAW);
						if (Buf->AllocatedSize > 0)
						{
							glBindBuffer(GL_COPY_READ_BUFFER, Buf->Buffer);
							glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, GLsizeiptr(Buf->AllocatedSize));
							glBindBuffer(GL_COPY_READ_BUFFER, 0);
						}
						glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
						glDeleteBuffers(1, &Buf->Buffer);
						Buf->Buffer = NewBuf;
						Buf->AllocatedSize = NewSize;
						if (OldSize != NewSize)
						{
							if (OldSize) { UE::RHICore::UpdateGlobalBufferStats(Buf->GetDesc(), OldSize, false); }
							Buf->StatsSize = NewSize;
							UE::RHICore::UpdateGlobalBufferStats(Buf->GetDesc(), NewSize, true);
						}
					}
					glBindBufferRange(GL_UNIFORM_BUFFER, U.BindingPoint, Buf->Buffer, GLintptr(RawOffset), GLsizeiptr(U.UniformSize));
				}
				else
				{
					glBindBufferRange(GL_UNIFORM_BUFFER, U.BindingPoint, S.ZeroUbo, 0, GLsizeiptr(FMath::Clamp<uint32>(U.UniformSize, 16u, 262144u)));
				}
			}
			else
			{
				FWebGL2ShaderData* ShaderData = (U.Stage == 0) ? static_cast<FWebGL2ShaderData*>(S.PSO->VertexShader.GetReference())
				                                               : static_cast<FWebGL2ShaderData*>(S.PSO->PixelShader.GetReference());
				FWebGL2UniformBuffer* UB = static_cast<FWebGL2UniformBuffer*>(ResolveStageUB(ShaderData, StageB, U.UEIndex));
				if (UB && UB->Ubo)
				{
					// WebGL2 requires the bound UBO to be at least GL_UNIFORM_BLOCK_DATA_SIZE bytes (std140 trailing padding)
					if (UB->AllocatedSize < U.UniformSize)
					{
						const uint32 NewSize = Align(U.UniformSize, 16u);
						GLuint NewBuf = 0;
						glGenBuffers(1, &NewBuf);
						TArray<uint8> Zeros;
						Zeros.SetNumZeroed(int32(NewSize));
						glBindBuffer(GL_COPY_WRITE_BUFFER, NewBuf);
						glBufferData(GL_COPY_WRITE_BUFFER, GLsizeiptr(NewSize), Zeros.GetData(), GL_DYNAMIC_DRAW);
						if (UB->AllocatedSize > 0)
						{
							glBindBuffer(GL_COPY_READ_BUFFER, UB->Ubo);
							glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, GLsizeiptr(UB->AllocatedSize));
							glBindBuffer(GL_COPY_READ_BUFFER, 0);
						}
						glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
						glDeleteBuffers(1, &UB->Ubo);
						UB->Ubo = NewBuf;
						UB->AllocatedSize = NewSize;
					}
					glBindBufferBase(GL_UNIFORM_BUFFER, U.BindingPoint, UB->Ubo);
				}
				else
				{
					glBindBufferRange(GL_UNIFORM_BUFFER, U.BindingPoint, S.ZeroUbo, 0, GLsizeiptr(FMath::Clamp<uint32>(U.UniformSize, 16u, 262144u)));
				}
			}
		}

		// 7. Bind Textures, BufferTextures (2D BoneMatrices etc.), and Samplers
		for (const FWebGL2LinkedTex& T : OutProg->Textures)
		{
			FStageBindings& StageB = S.Stage[T.Stage];
			glActiveTexture(GL_TEXTURE0 + T.Unit);
			const GLenum Target = GLTargetForDim(T.Dim);
			FRHIResource* Res = StageB.Textures.IsValidIndex(T.UEIndex) ? StageB.Textures[T.UEIndex].GetReference() : nullptr;

			if (T.Kind == EWebGL2BindingKind::BufferTexture)
			{
				GLuint BufTex = 0;
				if (Res && Res->GetType() == RRT_ShaderResourceView)
				{
					FRHIShaderResourceView* SRV = static_cast<FRHIShaderResourceView*>(Res);
					if (SRV->GetDesc().IsBuffer() && SRV->GetBuffer())
					{
						FWebGL2Buffer* Buf = static_cast<FWebGL2Buffer*>(SRV->GetBuffer());
						const FRHIViewDesc::FBufferSRV::FViewInfo Info = SRV->GetDesc().Buffer.SRV.GetViewInfo(Buf);
						BufTex = Buf->EnsureBufferTexture(Info.Format, Info.OffsetInBytes, Info.SizeInBytes);
					}
				}
				glBindTexture(GL_TEXTURE_2D, BufTex ? BufTex : GetDummyTexture(EWebGL2TextureDim::D2, T.SampleType));
				glBindSampler(T.Unit, S.NearestClampSampler);
				continue;
			}

			FWebGL2Texture* Tex = nullptr;
			if (Res && Res->GetType() == RRT_ShaderResourceView)
			{
				FRHIShaderResourceView* SRV = static_cast<FRHIShaderResourceView*>(Res);
				if (SRV->GetDesc().IsTexture() && SRV->GetTexture())
				{
					Tex = static_cast<FWebGL2Texture*>(SRV->GetTexture()->GetTextureBaseRHI());
				}
			}
			else
			{
				Tex = UnwrapTexture(Res);
			}

			const bool bTargetMatch = Tex && (WebGL2TextureTarget(Tex->GetDesc()) == Target);
			GLuint GLTex = bTargetMatch ? Tex->EnsureGLTexture() : 0;
			// Prevent WebGL2 framebuffer-texture feedback loops (e.g. SceneColor/SceneDepth in MobileSceneTextures UB during BasePass)
			bool bFeedbackLoop = (GLTex != 0 && GLTex == S.ActiveDepthTex);
			for (int32 c = 0; !bFeedbackLoop && GLTex != 0 && c < S.ActiveNumColors; ++c)
			{
				if (GLTex == S.ActiveColorTex[c]) bFeedbackLoop = true;
			}
			if (!GLTex || bFeedbackLoop)
			{
				glBindTexture(Target, GetDummyTexture(T.Dim, T.SampleType));
				glBindSampler(T.Unit, T.SampleType == EWebGL2SampleType::Shadow ? S.ShadowCompareSampler : S.NearestClampSampler);
				continue;
			}
			glBindTexture(Target, GLTex);

			const FWebGL2FormatInfo& Fmt = WebGL2GetFormat(Tex->GetDesc().Format);
			const bool bAllowFilter = !Fmt.bInteger && (!Fmt.bFloat32 || GWebGL2.bFloatLinear) && (!Fmt.bDepth || T.SampleType == EWebGL2SampleType::Shadow);
			const bool bShadowCompare = (T.SampleType == EWebGL2SampleType::Shadow);
			if (T.SamplerUEIndex != 0xFFFF && StageB.Samplers.IsValidIndex(T.SamplerUEIndex) && StageB.Samplers[T.SamplerUEIndex])
			{
				FWebGL2SamplerState* Samp = static_cast<FWebGL2SamplerState*>(StageB.Samplers[T.SamplerUEIndex].GetReference());
				glBindSampler(T.Unit, Samp->GetSampler(bAllowFilter, bShadowCompare));
			}
			else
			{
				glBindSampler(T.Unit, bShadowCompare ? S.ShadowCompareSampler : S.NearestClampSampler);
			}
		}

		// 8. BaseInstance uniform (when vertex shader uses SV_InstanceID)
		if (OutProg->BaseInstanceLoc >= 0)
		{
			glUniform1i(OutProg->BaseInstanceLoc, GLint(FirstInstance));
		}

		// 9. Vertex Attributes (handles BaseVertexIndex via byte offset since ES 3.0 has no glDrawElementsBaseVertex!)
		glBindVertexArray(S.SharedVao);
		uint32 NewAttribMask = 0;
		if (S.PSO->VertexDeclaration)
		{
			FWebGL2VertexShader* VS = S.PSO->VertexShader.GetReference();
			for (const FVertexElement& El : S.PSO->VertexDeclaration->Elements)
			{
				if (El.AttributeIndex >= 16 || El.StreamIndex >= 16) continue;
				const FStreamSource& Stream = S.Streams[El.StreamIndex];
				if (!Stream.Buffer) continue;
				Stream.Buffer->EnsureGLBuffer();
				if (!Stream.Buffer->Buffer) continue;

				GLenum GLType = GL_FLOAT;
				GLint Comps = 4;
				GLboolean bNorm = GL_FALSE;
				bool bIsIntFormat = false;
				switch (El.Type)
				{
				case VET_Float1: GLType = GL_FLOAT; Comps = 1; break;
				case VET_Float2: GLType = GL_FLOAT; Comps = 2; break;
				case VET_Float3: GLType = GL_FLOAT; Comps = 3; break;
				case VET_Float4: GLType = GL_FLOAT; Comps = 4; break;
				case VET_PackedNormal: GLType = GL_BYTE; Comps = 4; bNorm = GL_TRUE; break;
				case VET_UByte4: GLType = GL_UNSIGNED_BYTE; Comps = 4; bIsIntFormat = true; break;
				case VET_UByte4N: GLType = GL_UNSIGNED_BYTE; Comps = 4; bNorm = GL_TRUE; break;
				case VET_Color: GLType = GL_UNSIGNED_BYTE; Comps = 4; bNorm = GL_TRUE; break;
				case VET_Short2: GLType = GL_SHORT; Comps = 2; bIsIntFormat = true; break;
				case VET_Short4: GLType = GL_SHORT; Comps = 4; bIsIntFormat = true; break;
				case VET_Short2N: GLType = GL_SHORT; Comps = 2; bNorm = GL_TRUE; break;
				case VET_Short4N: GLType = GL_SHORT; Comps = 4; bNorm = GL_TRUE; break;
				case VET_Half2: GLType = GL_HALF_FLOAT; Comps = 2; break;
				case VET_Half4: GLType = GL_HALF_FLOAT; Comps = 4; break;
				case VET_UShort2: GLType = GL_UNSIGNED_SHORT; Comps = 2; bIsIntFormat = true; break;
				case VET_UShort4: GLType = GL_UNSIGNED_SHORT; Comps = 4; bIsIntFormat = true; break;
				case VET_UShort2N: GLType = GL_UNSIGNED_SHORT; Comps = 2; bNorm = GL_TRUE; break;
				case VET_UShort4N: GLType = GL_UNSIGNED_SHORT; Comps = 4; bNorm = GL_TRUE; break;
				case VET_URGB10A2N: GLType = GL_UNSIGNED_INT_2_10_10_10_REV; Comps = 4; bNorm = GL_TRUE; break;
				case VET_UInt: GLType = GL_UNSIGNED_INT; Comps = 1; bIsIntFormat = true; break;
				default: GLType = GL_FLOAT; Comps = 4; break;
				}

				const uint64 InstanceOrVertexByteOffset = El.bUseInstanceIndex
					? (uint64(FirstInstance) * uint64(El.Stride))
					: (BaseVertexIndex > 0 ? uint64(BaseVertexIndex) * uint64(El.Stride) : 0ull);
				const UPTRINT ByteOffset = UPTRINT(Stream.Offset) + UPTRINT(El.Offset) + UPTRINT(InstanceOrVertexByteOffset);

				glBindBuffer(GL_ARRAY_BUFFER, Stream.Buffer->Buffer);
				if (!(S.EnabledAttribMask & (1u << El.AttributeIndex)))
				{
					glEnableVertexAttribArray(El.AttributeIndex);
				}
				const bool bShaderWantsInt = (VS->InputComponentType[El.AttributeIndex] != 0);
				if (bShaderWantsInt && bIsIntFormat)
				{
					glVertexAttribIPointer(El.AttributeIndex, Comps, GLType, El.Stride, reinterpret_cast<const void*>(ByteOffset));
				}
				else
				{
					glVertexAttribPointer(El.AttributeIndex, Comps, GLType, bNorm, El.Stride, reinterpret_cast<const void*>(ByteOffset));
				}
				glVertexAttribDivisor(El.AttributeIndex, El.bUseInstanceIndex ? 1u : 0u);
				NewAttribMask |= (1u << El.AttributeIndex);
			}
		}
		// Disable attributes that were enabled on a previous draw but not this one
		uint32 DisableMask = S.EnabledAttribMask & ~NewAttribMask;
		while (DisableMask)
		{
			const uint32 Loc = FMath::CountTrailingZeros(DisableMask);
			DisableMask &= DisableMask - 1;
			glDisableVertexAttribArray(Loc);
		}
		S.EnabledAttribMask = NewAttribMask;
		return true;
#else
		return false;
#endif
	}
}

// ----------------------------------------------------------------------------------------------------------------------
// Cache invalidation hooks (called on executor thread from destructors)

void WebGL2ForgetTextureInFboCache(GLuint Texture)
{
#if PLATFORM_WASM
	FWebGL2ExecState& S = Exec();
	for (auto It = S.FboCache.CreateIterator(); It; ++It)
	{
		const FFboKey& K = It.Key();
		bool bUses = (K.DepthTex == Texture);
		for (int32 i = 0; !bUses && i < K.NumColors; ++i)
		{
			if (K.ColorTex[i] == Texture) bUses = true;
		}
		if (bUses)
		{
			glDeleteFramebuffers(1, &It.Value());
			It.RemoveCurrent();
		}
	}
#endif
}

void WebGL2ForgetShaderInProgramCache(uint64 ShaderId)
{
#if PLATFORM_WASM
	FWebGL2ExecState& S = Exec();
	for (auto It = S.ProgramCache.CreateIterator(); It; ++It)
	{
		if (It.Key().VSId == ShaderId || It.Key().PSId == ShaderId)
		{
			if (It.Value().Program)
			{
				glDeleteProgram(It.Value().Program);
			}
			It.RemoveCurrent();
		}
	}
#endif
}

void WebGL2RestoreActiveFbo()
{
#if PLATFORM_WASM
	FWebGL2ExecState& S = Exec();
	glBindFramebuffer(GL_FRAMEBUFFER, (S.bInRenderPass && S.ActiveFbo) ? S.ActiveFbo : 0);
#endif
}

void WebGL2ShutdownExecState()
{
	FWebGL2ExecState& S = Exec();
#if PLATFORM_WASM
	if (GWebGL2.Context > 0)
	{
		for (auto& Pair : S.ProgramCache)
		{
			if (Pair.Value.Program) { glDeleteProgram(Pair.Value.Program); }
		}
		for (auto& Pair : S.FboCache)
		{
			if (Pair.Value) { glDeleteFramebuffers(1, &Pair.Value); }
		}
		for (auto& Pair : S.DummyTextures)
		{
			if (Pair.Value) { glDeleteTextures(1, &Pair.Value); }
		}
		if (S.SharedVao) { glDeleteVertexArrays(1, &S.SharedVao); }
		if (S.NearestClampSampler) { glDeleteSamplers(1, &S.NearestClampSampler); }
		if (S.ShadowCompareSampler) { glDeleteSamplers(1, &S.ShadowCompareSampler); }
		for (int32 i = 0; i < 2; ++i)
		{
			if (S.GlobalsUbo[i]) { glDeleteBuffers(1, &S.GlobalsUbo[i]); }
		}
		if (S.ZeroUbo) { glDeleteBuffers(1, &S.ZeroUbo); }
		if (S.EmptyFS) { glDeleteShader(S.EmptyFS); }
	}
#endif
	S = FWebGL2ExecState{};
}

// ----------------------------------------------------------------------------------------------------------------------
// IRHICommandContext methods

void FWebGL2CommandContext::RHISetStaticUniformBuffers(const FUniformBufferStaticBindings& InUniformBuffers)
{
	TArray<TPair<int32, TRefCountPtr<FRHIUniformBuffer>>> Slots;
	for (int32 i = 0; i < InUniformBuffers.GetUniformBufferCount(); ++i)
	{
		Slots.Add({ int32(InUniformBuffers.GetSlot(i)), InUniformBuffers.GetUniformBuffer(i) });
	}
	GWebGL2Executor.Enqueue([Slots = MoveTemp(Slots)]() mutable
	{
		FWebGL2ExecState& S = Exec();
		S.StaticUniformBuffers.Reset();
		for (auto& Pair : Slots)
		{
			if (S.StaticUniformBuffers.Num() <= Pair.Key) { S.StaticUniformBuffers.SetNum(Pair.Key + 1); }
			S.StaticUniformBuffers[Pair.Key] = MoveTemp(Pair.Value);
		}
	});
}

void FWebGL2CommandContext::RHISetStaticUniformBuffer(FUniformBufferStaticSlot Slot, FRHIUniformBuffer* UniformBuffer)
{
	GWebGL2Executor.Enqueue([SlotIdx = int32(Slot), UB = TRefCountPtr<FRHIUniformBuffer>(UniformBuffer)]() mutable
	{
		FWebGL2ExecState& S = Exec();
		if (S.StaticUniformBuffers.Num() <= SlotIdx) { S.StaticUniformBuffers.SetNum(SlotIdx + 1); }
		S.StaticUniformBuffers[SlotIdx] = MoveTemp(UB);
	});
}

void FWebGL2CommandContext::RHISetUniformBlockOffset(FRHIShaderResourceView* SRV, uint32 Offset)
{
	if (!SRV) return;
	TRefCountPtr<FWebGL2ShaderResourceView> View = static_cast<FWebGL2ShaderResourceView*>(SRV);
	GWebGL2Executor.Enqueue([View, Offset]()
	{
		View->UniformBlockDynamicOffset = Offset;
	});
}

void FWebGL2CommandContext::RHISetMultipleViewports(uint32 Count, const FViewportBounds* Data)
{
	if (Count > 0 && Data)
	{
		RHISetViewport(Data[0].TopLeftX, Data[0].TopLeftY, Data[0].MinDepth,
			Data[0].TopLeftX + Data[0].Width, Data[0].TopLeftY + Data[0].Height, Data[0].MaxDepth);
	}
}

void FWebGL2CommandContext::RHISetStreamSource(uint32 StreamIndex, FRHIBuffer* VertexBuffer, uint32 Offset)
{
	if (StreamIndex >= 16) return;
	GWebGL2Executor.Enqueue([StreamIndex, Buf = TRefCountPtr<FWebGL2Buffer>(static_cast<FWebGL2Buffer*>(VertexBuffer)), Offset]() mutable
	{
		Exec().Streams[StreamIndex] = { MoveTemp(Buf), Offset };
	});
}

void FWebGL2CommandContext::RHISetViewport(float MinX, float MinY, float MinZ, float MaxX, float MaxY, float MaxZ)
{
	GWebGL2Executor.Enqueue([MinX, MinY, MinZ, MaxX, MaxY, MaxZ]()
	{
		FWebGL2ExecState& S = Exec();
		S.ViewX = FMath::RoundToInt(MinX);
		S.ViewY = FMath::RoundToInt(MinY);
		S.ViewW = FMath::Max(1, FMath::RoundToInt(MaxX - MinX));
		S.ViewH = FMath::Max(1, FMath::RoundToInt(MaxY - MinY));
		S.ViewMinZ = MinZ;
		S.ViewMaxZ = MaxZ;
	});
}

void FWebGL2CommandContext::RHISetScissorRect(bool bEnable, uint32 MinX, uint32 MinY, uint32 MaxX, uint32 MaxY)
{
	GWebGL2Executor.Enqueue([bEnable, MinX, MinY, MaxX, MaxY]()
	{
		FWebGL2ExecState& S = Exec();
		S.bScissorEnabled = bEnable;
		S.ScissorX = int32(MinX);
		S.ScissorY = int32(MinY);
		S.ScissorW = MaxX > MinX ? int32(MaxX - MinX) : 0;
		S.ScissorH = MaxY > MinY ? int32(MaxY - MinY) : 0;
	});
}

void FWebGL2CommandContext::RHISetGraphicsPipelineState(FRHIGraphicsPipelineState* GraphicsState, uint32 StencilRef, bool bApplyAdditionalState)
{
	GWebGL2Executor.Enqueue([PSO = TRefCountPtr<FWebGL2GraphicsPipelineState>(static_cast<FWebGL2GraphicsPipelineState*>(GraphicsState)), StencilRef]() mutable
	{
		FWebGL2ExecState& S = Exec();
		S.PSO = MoveTemp(PSO);
		S.StencilRef = StencilRef;
	});
}

#if PLATFORM_USE_FALLBACK_PSO
void FWebGL2CommandContext::RHISetGraphicsPipelineState(const FGraphicsPipelineStateInitializer& PsoInit, uint32 StencilRef, bool bApplyAdditionalState)
{
	FGraphicsPipelineStateRHIRef PSO = GWebGL2RHI->RHICreateGraphicsPipelineState(PsoInit);
	RHISetGraphicsPipelineState(PSO.GetReference(), StencilRef, bApplyAdditionalState);
}
#endif

void FWebGL2CommandContext::RHISetShaderParameters(FRHIGraphicsShader* Shader, TConstArrayView<uint8> InParametersData, TConstArrayView<FRHIShaderParameter> InParameters, TConstArrayView<FRHIShaderParameterResource> InResourceParameters, TConstArrayView<FRHIShaderParameterResource> InBindlessParameters)
{
	if (!Shader) return;
	const int32 StageIdx = (Shader->GetFrequency() == SF_Pixel) ? 1 : 0;
	TArray<uint8> Data(InParametersData.GetData(), InParametersData.Num());
	TArray<FRHIShaderParameter> Params(InParameters.GetData(), InParameters.Num());
	struct FResItem
	{
		FRHIShaderParameterResource::EType Type;
		uint16 Index;
		TRefCountPtr<FRHIResource> Resource;
	};
	TArray<FResItem> Resources;
	Resources.Reserve(InResourceParameters.Num());
	for (const FRHIShaderParameterResource& P : InResourceParameters)
	{
		Resources.Add({ P.Type, P.Index, P.Resource });
	}
	GWebGL2Executor.Enqueue([StageIdx, Data = MoveTemp(Data), Params = MoveTemp(Params), Resources = MoveTemp(Resources)]() mutable
	{
		FStageBindings& B = Exec().Stage[StageIdx];
		for (const FRHIShaderParameter& Param : Params)
		{
			if (Param.BufferIndex != 0 || Param.ByteSize == 0) continue;
			const int32 End = int32(Param.BaseIndex) + int32(Param.ByteSize);
			if (B.Globals.Num() < End)
			{
				B.Globals.SetNumZeroed(Align(End, 16));
			}
			if (int32(Param.ByteOffset + Param.ByteSize) <= Data.Num())
			{
				FMemory::Memcpy(B.Globals.GetData() + Param.BaseIndex, Data.GetData() + Param.ByteOffset, Param.ByteSize);
			}
		}
		for (FResItem& R : Resources)
		{
			switch (R.Type)
			{
			case FRHIShaderParameterResource::EType::Texture:
			case FRHIShaderParameterResource::EType::ResourceView:
				SetSlot(B.Textures, R.Index, R.Resource.GetReference());
				break;
			case FRHIShaderParameterResource::EType::Sampler:
				SetSlot(B.Samplers, R.Index, static_cast<FRHISamplerState*>(R.Resource.GetReference()));
				break;
			case FRHIShaderParameterResource::EType::UniformBuffer:
				SetSlot(B.UniformBuffers, R.Index, static_cast<FRHIUniformBuffer*>(R.Resource.GetReference()));
				break;
			default:
				break;
			}
		}
	});
}

void FWebGL2CommandContext::RHISetStencilRef(uint32 StencilRef)
{
	GWebGL2Executor.Enqueue([StencilRef]() { Exec().StencilRef = StencilRef; });
}

void FWebGL2CommandContext::RHISetBlendFactor(const FLinearColor& BlendFactor)
{
	GWebGL2Executor.Enqueue([BlendFactor]() { Exec().BlendFactor = BlendFactor; });
}

void FWebGL2CommandContext::RHIBeginRenderPass(const FRHIRenderPassInfo& InInfo, const TCHAR* InName)
{
	struct FColorAttach
	{
		TRefCountPtr<FWebGL2Texture> Tex;
		TRefCountPtr<FWebGL2Texture> Resolve;
		uint8 Mip = 0;
		int32 Slice = 0;
		ERenderTargetLoadAction Load = ERenderTargetLoadAction::ELoad;
		FLinearColor ClearColor = FLinearColor::Black;
	};
	TArray<FColorAttach, TInlineAllocator<8>> Colors;
	const int32 NumColors = InInfo.GetNumColorRenderTargets();
	for (int32 i = 0; i < NumColors; ++i)
	{
		const FRHIRenderPassInfo::FColorEntry& E = InInfo.ColorRenderTargets[i];
		if (!E.RenderTarget) continue;
		FWebGL2Texture* ColorTex = static_cast<FWebGL2Texture*>(E.RenderTarget->GetTextureBaseRHI());
		if (!ColorTex) continue;
		FColorAttach& A = Colors.AddDefaulted_GetRef();
		A.Tex = ColorTex;
		A.Resolve = E.ResolveTarget ? static_cast<FWebGL2Texture*>(E.ResolveTarget->GetTextureBaseRHI()) : nullptr;
		A.Mip = E.MipIndex;
		A.Slice = FMath::Max(0, int32(E.ArraySlice));
		A.Load = GetLoadAction(E.Action);
		A.ClearColor = E.RenderTarget->GetClearColor();
	}

	TRefCountPtr<FWebGL2Texture> DepthTex = InInfo.DepthStencilRenderTarget.DepthStencilTarget
		? static_cast<FWebGL2Texture*>(InInfo.DepthStencilRenderTarget.DepthStencilTarget->GetTextureBaseRHI()) : nullptr;
	ERenderTargetLoadAction DepthLoad = GetLoadAction(GetDepthActions(InInfo.DepthStencilRenderTarget.Action));
	ERenderTargetLoadAction StencilLoad = GetLoadAction(GetStencilActions(InInfo.DepthStencilRenderTarget.Action));
	float ClearDepth = 0.0f;
	uint32 ClearStencil = 0;
	if (InInfo.DepthStencilRenderTarget.DepthStencilTarget)
	{
		InInfo.DepthStencilRenderTarget.DepthStencilTarget->GetDepthStencilClearValue(ClearDepth, ClearStencil);
	}

	GWebGL2Executor.Enqueue([Colors = MoveTemp(Colors), DepthTex, DepthLoad, StencilLoad, ClearDepth, ClearStencil]() mutable
	{
#if PLATFORM_WASM
		FWebGL2ExecState& S = Exec();
		S.PassTextures.Reset();
		for (int32 i = 0; i < 8; ++i) { S.ResolveSrc[i] = nullptr; S.ResolveDst[i] = nullptr; }

		FFboKey Key{};
		int32 PassW = 0, PassH = 0;
		const int32 MaxC = FMath::Min(Colors.Num(), FMath::Min(FFboKey::MaxColors, GWebGL2.MaxColorAttachments));
		if (MaxC == 0 && !DepthTex)
		{
			S.bInRenderPass = false;
			S.ActiveFbo = 0;
			return;
		}
		Key.NumColors = uint8(MaxC);
		for (int32 i = 0; i < MaxC; ++i)
		{
			GLuint Handle = Colors[i].Tex->EnsureGLTexture();
			Key.ColorTex[i] = Handle;
			Key.ColorMip[i] = Colors[i].Mip;
			Key.ColorSlice[i] = uint16(Colors[i].Slice);
			S.PassTextures.Add(Colors[i].Tex);
			if (Colors[i].Resolve && Colors[i].Resolve != Colors[i].Tex)
			{
				S.ResolveSrc[i] = Colors[i].Tex;
				S.ResolveDst[i] = Colors[i].Resolve;
			}
			if (PassW == 0)
			{
				PassW = FMath::Max(1, Colors[i].Tex->GetDesc().Extent.X >> Colors[i].Mip);
				PassH = FMath::Max(1, Colors[i].Tex->GetDesc().Extent.Y >> Colors[i].Mip);
			}
		}

		bool bHasDepth = false, bHasStencil = false;
		if (DepthTex)
		{
			const FWebGL2FormatInfo& DFmt = WebGL2GetFormat(DepthTex->GetDesc().Format);
			Key.DepthTex = DepthTex->EnsureGLTexture();
			Key.DepthMip = 0;
			Key.DepthSlice = 0;
			Key.bHasStencil = DFmt.bStencil;
			bHasDepth = DFmt.bDepth;
			bHasStencil = DFmt.bStencil;
			S.PassTextures.Add(DepthTex);
			if (PassW == 0)
			{
				PassW = FMath::Max(1, DepthTex->GetDesc().Extent.X);
				PassH = FMath::Max(1, DepthTex->GetDesc().Extent.Y);
			}
		}

		GLuint Fbo = 0;
		if (GLuint* Found = S.FboCache.Find(Key))
		{
			Fbo = *Found;
		}
		else
		{
			glGenFramebuffers(1, &Fbo);
			glBindFramebuffer(GL_FRAMEBUFFER, Fbo);
			for (int32 i = 0; i < MaxC; ++i)
			{
				FWebGL2Texture* T = Colors[i].Tex.GetReference();
				const FRHITextureDesc& TD = T->GetDesc();
				if (TD.IsTextureCube())
				{
					glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (Colors[i].Slice % 6), Key.ColorTex[i], Colors[i].Mip);
				}
				else if (TD.IsTextureArray() || TD.IsTexture3D())
				{
					glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, Key.ColorTex[i], Colors[i].Mip, Colors[i].Slice);
				}
				else
				{
					glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, Key.ColorTex[i], Colors[i].Mip);
				}
			}
			if (Key.DepthTex)
			{
				const GLenum Attach = Key.bHasStencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
				const FRHITextureDesc& DD = DepthTex->GetDesc();
				if (DD.IsTextureCube())
				{
					glFramebufferTexture2D(GL_FRAMEBUFFER, Attach, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (Key.DepthSlice % 6), Key.DepthTex, Key.DepthMip);
				}
				else if (DD.IsTextureArray() || DD.IsTexture3D())
				{
					glFramebufferTextureLayer(GL_FRAMEBUFFER, Attach, Key.DepthTex, Key.DepthMip, Key.DepthSlice);
				}
				else
				{
					glFramebufferTexture2D(GL_FRAMEBUFFER, Attach, GL_TEXTURE_2D, Key.DepthTex, Key.DepthMip);
				}
			}
			const GLenum Status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
			if (Status != GL_FRAMEBUFFER_COMPLETE)
			{
				const int32 ErrNum = GWebGL2ErrorCount.fetch_add(1) + 1;
				if (ErrNum <= 16)
				{
					WebGL2PrintErrorLine(FString::Printf(TEXT("WebGL2 incomplete FBO status 0x%04x (colors=%d depth=%d)"), uint32(Status), MaxC, Key.DepthTex ? 1 : 0));
				}
				glBindFramebuffer(GL_FRAMEBUFFER, 0);
				glDeleteFramebuffers(1, &Fbo);
				S.bInRenderPass = false;
				S.ActiveFbo = 0;
				return;
			}
			S.FboCache.Add(Key, Fbo);
		}

		glBindFramebuffer(GL_FRAMEBUFFER, Fbo);
		if (MaxC > 0)
		{
			GLenum DrawBufs[8];
			for (int32 i = 0; i < MaxC; ++i) { DrawBufs[i] = GL_COLOR_ATTACHMENT0 + i; }
			glDrawBuffers(MaxC, DrawBufs);
		}
		else
		{
			const GLenum None = GL_NONE;
			glDrawBuffers(1, &None);
		}

		// Reset masks & scissor before clearing!
		glDisable(GL_SCISSOR_TEST);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glDepthMask(GL_TRUE);
		glStencilMask(0xFF);

		for (int32 i = 0; i < MaxC; ++i)
		{
			if (Colors[i].Load == ERenderTargetLoadAction::EClear)
			{
				const FWebGL2FormatInfo& CFmt = WebGL2GetFormat(Colors[i].Tex->GetDesc().Format);
				if (CFmt.bSignedInteger)
				{
					const GLint Val[4] = { 0, 0, 0, 0 };
					glClearBufferiv(GL_COLOR, i, Val);
				}
				else if (CFmt.bInteger)
				{
					const GLuint Val[4] = { 0, 0, 0, 0 };
					glClearBufferuiv(GL_COLOR, i, Val);
				}
				else
				{
					const GLfloat Val[4] = { Colors[i].ClearColor.R, Colors[i].ClearColor.G, Colors[i].ClearColor.B, Colors[i].ClearColor.A };
					glClearBufferfv(GL_COLOR, i, Val);
				}
			}
		}
		if (bHasDepth && bHasStencil && DepthLoad == ERenderTargetLoadAction::EClear && StencilLoad == ERenderTargetLoadAction::EClear)
		{
			glClearBufferfi(GL_DEPTH_STENCIL, 0, ClearDepth, GLint(ClearStencil));
		}
		else
		{
			if (bHasDepth && DepthLoad == ERenderTargetLoadAction::EClear)
			{
				glClearBufferfv(GL_DEPTH, 0, &ClearDepth);
			}
			if (bHasStencil && StencilLoad == ERenderTargetLoadAction::EClear)
			{
				const GLint SVal = GLint(ClearStencil);
				glClearBufferiv(GL_STENCIL, 0, &SVal);
			}
		}

		S.bInRenderPass = true;
		S.ActiveFbo = Fbo;
		for (int32 i = 0; i < 8; ++i) { S.ActiveColorTex[i] = (i < MaxC) ? Key.ColorTex[i] : 0; }
		S.ActiveDepthTex = Key.DepthTex;
		S.ActivePassWidth = PassW;
		S.ActivePassHeight = PassH;
		S.ActiveNumColors = MaxC;
		S.bActiveHasDepth = bHasDepth;
		S.bActiveHasStencil = bHasStencil;
		S.ViewX = 0; S.ViewY = 0; S.ViewW = FMath::Max(1, PassW); S.ViewH = FMath::Max(1, PassH);
		S.ViewMinZ = 0.0f; S.ViewMaxZ = 1.0f;
		S.bScissorEnabled = false;
#endif
	});
}

void FWebGL2CommandContext::RHIEndRenderPass()
{
	GWebGL2Executor.Enqueue([]()
	{
#if PLATFORM_WASM
		FWebGL2ExecState& S = Exec();
		if (!S.bInRenderPass) return;

		// Blit resolve targets when a pass specifies a distinct resolve texture
		for (int32 i = 0; i < 8; ++i)
		{
			if (S.ResolveSrc[i] && S.ResolveDst[i])
			{
				GLuint SrcFbo = 0, DstFbo = 0;
				glGenFramebuffers(1, &SrcFbo);
				glGenFramebuffers(1, &DstFbo);
				glBindFramebuffer(GL_READ_FRAMEBUFFER, SrcFbo);
				glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, S.ResolveSrc[i]->EnsureGLTexture(), 0);
				glBindFramebuffer(GL_DRAW_FRAMEBUFFER, DstFbo);
				glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, S.ResolveDst[i]->EnsureGLTexture(), 0);
				glDisable(GL_SCISSOR_TEST);
				const int32 W = FMath::Min(S.ResolveSrc[i]->GetDesc().Extent.X, S.ResolveDst[i]->GetDesc().Extent.X);
				const int32 H = FMath::Min(S.ResolveSrc[i]->GetDesc().Extent.Y, S.ResolveDst[i]->GetDesc().Extent.Y);
				glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
				glDeleteFramebuffers(1, &SrcFbo);
				glDeleteFramebuffers(1, &DstFbo);
			}
			S.ResolveSrc[i] = nullptr;
			S.ResolveDst[i] = nullptr;
		}
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		S.bInRenderPass = false;
		S.ActiveFbo = 0;
		for (int32 i = 0; i < 8; ++i) { S.ActiveColorTex[i] = 0; }
		S.ActiveDepthTex = 0;
		S.PassTextures.Reset();
#endif
	});
}

void FWebGL2CommandContext::RHIDrawPrimitive(uint32 BaseVertexIndex, uint32 NumPrimitives, uint32 NumInstances)
{
	if (NumPrimitives == 0) return;
	const uint32 Instances = FMath::Max(1u, NumInstances);
	GWebGL2Executor.Enqueue([BaseVertexIndex, NumPrimitives, Instances]()
	{
#if PLATFORM_WASM
		FWebGL2Program* Prog = nullptr;
		if (!PrepareDraw(Prog, 0, 0)) return;
		const EPrimitiveType PType = Exec().PSO->PrimitiveType;
		const GLenum Mode = GLPrimitiveMode(PType);
		const GLsizei VertCount = GLsizei(VertexCountForPrimitives(PType, NumPrimitives));
		if (Instances > 1)
		{
			glDrawArraysInstanced(Mode, GLint(BaseVertexIndex), VertCount, GLsizei(Instances));
		}
		else
		{
			glDrawArrays(Mode, GLint(BaseVertexIndex), VertCount);
		}
#endif
	});
}

void FWebGL2CommandContext::RHIDrawIndexedPrimitive(FRHIBuffer* IndexBuffer, int32 BaseVertexIndex, uint32 FirstInstance, uint32 NumVertices, uint32 StartIndex, uint32 NumPrimitives, uint32 NumInstances)
{
	if (!IndexBuffer || NumPrimitives == 0) return;
	const uint32 Instances = FMath::Max(1u, NumInstances);
	TRefCountPtr<FWebGL2Buffer> IB = static_cast<FWebGL2Buffer*>(IndexBuffer);
	GWebGL2Executor.Enqueue([IB, BaseVertexIndex, FirstInstance, StartIndex, NumPrimitives, Instances]()
	{
#if PLATFORM_WASM
		FWebGL2Program* Prog = nullptr;
		if (!PrepareDraw(Prog, BaseVertexIndex, FirstInstance)) return;
		IB->EnsureGLBuffer();
		if (!IB->Buffer) return;

		const uint32 Stride = IB->GetStride();
		const GLenum IndexType = (Stride == 4) ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
		const UPTRINT ByteOffset = UPTRINT(StartIndex) * UPTRINT(Stride);
		const EPrimitiveType PType = Exec().PSO->PrimitiveType;
		const GLenum Mode = GLPrimitiveMode(PType);
		const GLsizei IndexCount = GLsizei(VertexCountForPrimitives(PType, NumPrimitives));

		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, IB->Buffer);
		if (Instances > 1)
		{
			glDrawElementsInstanced(Mode, IndexCount, IndexType, reinterpret_cast<const void*>(ByteOffset), GLsizei(Instances));
		}
		else
		{
			glDrawElements(Mode, IndexCount, IndexType, reinterpret_cast<const void*>(ByteOffset));
		}
#endif
	});
}

void FWebGL2CommandContext::RHICopyTexture(FRHITexture* SourceTexture, FRHITexture* DestTexture, const FRHICopyTextureInfo& CopyInfo)
{
	if (!SourceTexture || !DestTexture) return;
	TRefCountPtr<FWebGL2Texture> Src = static_cast<FWebGL2Texture*>(SourceTexture->GetTextureBaseRHI());
	TRefCountPtr<FWebGL2Texture> Dst = static_cast<FWebGL2Texture*>(DestTexture->GetTextureBaseRHI());
	if (!Src || !Dst) return;
	GWebGL2Executor.Enqueue([Src, Dst, CopyInfo]()
	{
#if PLATFORM_WASM
		const GLuint SrcTex = Src->EnsureGLTexture();
		const GLuint DstTex = Dst->EnsureGLTexture();
		if (!SrcTex || !DstTex) return;

		const FRHITextureDesc& SrcD = Src->GetDesc();
		const FRHITextureDesc& DstD = Dst->GetDesc();
		const FWebGL2FormatInfo& SrcFmt = WebGL2GetFormat(SrcD.Format);
		const FWebGL2FormatInfo& DstFmt = WebGL2GetFormat(DstD.Format);
		if (SrcFmt.bCompressed || DstFmt.bCompressed) return;

		const int32 NumMips = FMath::Max(1, int32(CopyInfo.NumMips));
		const int32 NumSlices = FMath::Max(1, int32(CopyInfo.NumSlices));
		GLuint ReadFbo = 0, DrawFbo = 0;
		glGenFramebuffers(1, &ReadFbo);
		glGenFramebuffers(1, &DrawFbo);
		glDisable(GL_SCISSOR_TEST);

		for (int32 M = 0; M < NumMips; ++M)
		{
			const int32 SrcMip = CopyInfo.SourceMipIndex + M;
			const int32 DstMip = CopyInfo.DestMipIndex + M;
			const int32 W = CopyInfo.Size.X > 0 ? FMath::Max(1, CopyInfo.Size.X >> M) : FMath::Max(1, SrcD.Extent.X >> SrcMip);
			const int32 H = CopyInfo.Size.Y > 0 ? FMath::Max(1, CopyInfo.Size.Y >> M) : FMath::Max(1, SrcD.Extent.Y >> SrcMip);
			const int32 SX = CopyInfo.SourcePosition.X >> M;
			const int32 SY = CopyInfo.SourcePosition.Y >> M;
			const int32 DX = CopyInfo.DestPosition.X >> M;
			const int32 DY = CopyInfo.DestPosition.Y >> M;

			for (int32 Sl = 0; Sl < NumSlices; ++Sl)
			{
				const int32 SrcSlice = CopyInfo.SourceSliceIndex + Sl;
				const int32 DstSlice = CopyInfo.DestSliceIndex + Sl;
				const GLenum Attach = SrcFmt.bDepth ? (SrcFmt.bStencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT) : GL_COLOR_ATTACHMENT0;
				const GLbitfield Mask = SrcFmt.bDepth ? (SrcFmt.bStencil ? (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT) : GL_DEPTH_BUFFER_BIT) : GL_COLOR_BUFFER_BIT;

				glBindFramebuffer(GL_READ_FRAMEBUFFER, ReadFbo);
				if (SrcD.IsTextureCube()) glFramebufferTexture2D(GL_READ_FRAMEBUFFER, Attach, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (SrcSlice % 6), SrcTex, SrcMip);
				else if (SrcD.IsTextureArray() || SrcD.IsTexture3D()) glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, Attach, SrcTex, SrcMip, SrcSlice);
				else glFramebufferTexture2D(GL_READ_FRAMEBUFFER, Attach, GL_TEXTURE_2D, SrcTex, SrcMip);

				glBindFramebuffer(GL_DRAW_FRAMEBUFFER, DrawFbo);
				if (DstD.IsTextureCube()) glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, Attach, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (DstSlice % 6), DstTex, DstMip);
				else if (DstD.IsTextureArray() || DstD.IsTexture3D()) glFramebufferTextureLayer(GL_DRAW_FRAMEBUFFER, Attach, DstTex, DstMip, DstSlice);
				else glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, Attach, GL_TEXTURE_2D, DstTex, DstMip);

				if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE
					&& glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
				{
					glBlitFramebuffer(SX, SY, SX + W, SY + H, DX, DY, DX + W, DY + H, Mask, GL_NEAREST);
				}
			}
		}
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &ReadFbo);
		glDeleteFramebuffers(1, &DrawFbo);
		if (Exec().bInRenderPass && Exec().ActiveFbo)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, Exec().ActiveFbo);
		}
#endif
	});
}

void FWebGL2CommandContext::RHICopyBufferRegion(FRHIBuffer* DestBuffer, uint64 DstOffset, FRHIBuffer* SourceBuffer, uint64 SrcOffset, uint64 NumBytes)
{
	if (!DestBuffer || !SourceBuffer || NumBytes == 0) return;
	TRefCountPtr<FWebGL2Buffer> Dst = static_cast<FWebGL2Buffer*>(DestBuffer);
	TRefCountPtr<FWebGL2Buffer> Src = static_cast<FWebGL2Buffer*>(SourceBuffer);
	GWebGL2Executor.Enqueue([Dst, DstOffset, Src, SrcOffset, NumBytes]()
	{
#if PLATFORM_WASM
		Dst->EnsureGLBuffer();
		Src->EnsureGLBuffer();
		if (Dst->Buffer && Src->Buffer)
		{
			// WebGL2 spec §5.1 forbids binding GL_ELEMENT_ARRAY_BUFFER to GL_COPY_READ/WRITE_BUFFER
			const bool bSrcIsIndex = (Src->Target == GL_ELEMENT_ARRAY_BUFFER);
			const bool bDstIsIndex = (Dst->Target == GL_ELEMENT_ARRAY_BUFFER);
			if (!bSrcIsIndex && !bDstIsIndex)
			{
				glBindBuffer(GL_COPY_READ_BUFFER, Src->Buffer);
				glBindBuffer(GL_COPY_WRITE_BUFFER, Dst->Buffer);
				glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, GLintptr(SrcOffset), GLintptr(DstOffset), GLsizeiptr(NumBytes));
				glBindBuffer(GL_COPY_READ_BUFFER, 0);
				glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
			}
			else if (Src->CpuShadow.Num() >= int32(SrcOffset + NumBytes) && DstOffset < Dst->AllocatedSize)
			{
				const uint64 CopyLen = FMath::Min<uint64>(NumBytes, Dst->AllocatedSize - DstOffset);
				glBindBuffer(Dst->Target, Dst->Buffer);
				glBufferSubData(Dst->Target, GLintptr(DstOffset), GLsizeiptr(CopyLen), Src->CpuShadow.GetData() + SrcOffset);
				glBindBuffer(Dst->Target, 0);
			}
		}
		if (Dst->bNeedsCpuShadow && Src->CpuShadow.Num() >= int32(SrcOffset + NumBytes))
		{
			if (Dst->CpuShadow.Num() < int32(DstOffset + NumBytes))
			{
				Dst->CpuShadow.SetNumZeroed(int32(DstOffset + NumBytes));
			}
			FMemory::Memcpy(Dst->CpuShadow.GetData() + DstOffset, Src->CpuShadow.GetData() + SrcOffset, NumBytes);
			Dst->ShadowVersion++;
		}
#endif
	});
}

void FWebGL2CommandContext::RHICopyToStagingBuffer(FRHIBuffer* SourceBuffer, FRHIStagingBuffer* DestinationStagingBuffer, uint32 Offset, uint32 NumBytes)
{
	if (!SourceBuffer || !DestinationStagingBuffer || NumBytes == 0) return;
	TRefCountPtr<FWebGL2Buffer> Src = static_cast<FWebGL2Buffer*>(SourceBuffer);
	TRefCountPtr<FWebGL2StagingBuffer> Dst = static_cast<FWebGL2StagingBuffer*>(DestinationStagingBuffer);
	GWebGL2Executor.Enqueue([Src, Dst, Offset, NumBytes]()
	{
		Dst->Data.SetNumZeroed(int32(NumBytes));
		if (Src->CpuShadow.Num() >= int32(Offset + NumBytes))
		{
			FMemory::Memcpy(Dst->Data.GetData(), Src->CpuShadow.GetData() + Offset, NumBytes);
		}
	});
}

void FWebGL2CommandContext::RHIWriteGPUFence(FRHIGPUFence* Fence)
{
	if (!Fence) return;
	TRefCountPtr<FWebGL2GPUFence> F = static_cast<FWebGL2GPUFence*>(Fence);
	GWebGL2Executor.Enqueue([F]()
	{
		F->bSignaled.store(true, std::memory_order_release);
	});
}
