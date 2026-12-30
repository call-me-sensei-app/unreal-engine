// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
// The shader container of SF_WEBGL2 (ESSL 300 / WebGL2), written by ShaderFormatWGSL and read by WebGL2RHI.
// Zero dependency on GLES3/gl3.h or Emscripten headers so host-side shader compiler modules can include it directly.
//
// Layout: FWebGL2ShaderHeader, NumBindings x FWebGL2ShaderBinding, NumVertexInputs x FWebGL2VertexInput,
// null-terminated Names blob (NamesLength bytes), ESSL 300 source (CodeLength bytes, no terminator),
// serialized FShaderResourceTable (ResourceTableLength bytes).

#pragma once

#include "CoreTypes.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"

enum class EWebGL2ShaderStage : uint8
{
	Vertex = 0,
	Pixel = 1,
};

enum class EWebGL2BindingKind : uint8
{
	UniformBuffer = 0,   // UEIndex: UB slot (0 = packed globals when bPackedGlobals == 1)
	CombinedSampler = 1, // UEIndex: Texture SRV slot, SamplerUEIndex: Sampler slot (0xFFFF = dummy/texelFetch-only)
	BufferTexture = 2,   // UEIndex: Buffer SRV slot (emulated via 2D RGBA32F/R32UI texelFetch texture)
};

enum class EWebGL2TextureDim : uint8
{
	D2 = 0,
	D2Array = 1,
	Cube = 2,
	D3 = 3,
};

enum class EWebGL2SampleType : uint8
{
	Float = 0,
	Sint = 1,
	Uint = 2,
	Shadow = 3,
};

struct FWebGL2ShaderBinding
{
	EWebGL2BindingKind Kind = EWebGL2BindingKind::UniformBuffer;
	uint8 bPackedGlobals = 0;
	EWebGL2TextureDim TextureDim = EWebGL2TextureDim::D2;
	EWebGL2SampleType SampleType = EWebGL2SampleType::Float;
	uint16 UEIndex = 0;
	uint16 SamplerUEIndex = 0xFFFF;
	uint16 NameOffset = 0; // byte offset into Names blob (null-terminated ANSI string)
	uint16 Pad = 0;
	uint32 UniformSize = 0; // bytes for UniformBuffer (16-byte aligned)
};
static_assert(sizeof(FWebGL2ShaderBinding) == 16);

struct FWebGL2VertexInput
{
	uint8 Location = 0;      // layout(location = n) == UE vertex attribute index
	uint8 ComponentType = 0; // 0 float, 1 sint, 2 uint
	uint8 NumComponents = 4;
	uint8 Pad = 0;
};
static_assert(sizeof(FWebGL2VertexInput) == 4);

struct FWebGL2ShaderHeader
{
	static constexpr uint32 MagicValue = 0x324C4757; // "WGL2"
	static constexpr uint32 CurrentVersion = 1;

	uint32 Magic = MagicValue;
	uint32 Version = CurrentVersion;
	EWebGL2ShaderStage Stage = EWebGL2ShaderStage::Vertex;
	uint8 bIsStub = 0;
	uint8 Pad[2] = {};
	uint32 NumBindings = 0;
	uint32 NumVertexInputs = 0;
	uint32 NamesLength = 0;
	uint32 CodeLength = 0;
	uint32 ResourceTableLength = 0;
};
static_assert(sizeof(FWebGL2ShaderHeader) == 32);

struct FWebGL2ShaderCodeView
{
	const FWebGL2ShaderHeader* Header = nullptr;
	TConstArrayView<FWebGL2ShaderBinding> Bindings;
	TConstArrayView<FWebGL2VertexInput> VertexInputs;
	FAnsiStringView Names;
	FAnsiStringView Code;
	TConstArrayView<uint8> ResourceTable;

	const ANSICHAR* GetBindingName(const FWebGL2ShaderBinding& B) const
	{
		if (B.NameOffset < Names.Len())
		{
			return Names.GetData() + B.NameOffset;
		}
		return "";
	}

	bool Parse(TConstArrayView<uint8> Bytes)
	{
		if (Bytes.Num() < (int32)sizeof(FWebGL2ShaderHeader))
		{
			return false;
		}
		Header = reinterpret_cast<const FWebGL2ShaderHeader*>(Bytes.GetData());
		if (Header->Magic != FWebGL2ShaderHeader::MagicValue || Header->Version != FWebGL2ShaderHeader::CurrentVersion)
		{
			return false;
		}
		const uint64 Needed = sizeof(FWebGL2ShaderHeader)
			+ uint64(Header->NumBindings) * sizeof(FWebGL2ShaderBinding)
			+ uint64(Header->NumVertexInputs) * sizeof(FWebGL2VertexInput)
			+ Header->NamesLength
			+ Header->CodeLength
			+ Header->ResourceTableLength;
		if (Needed > uint64(Bytes.Num()))
		{
			return false;
		}
		const uint8* Cursor = Bytes.GetData() + sizeof(FWebGL2ShaderHeader);
		Bindings = MakeArrayView(reinterpret_cast<const FWebGL2ShaderBinding*>(Cursor), Header->NumBindings);
		Cursor += Header->NumBindings * sizeof(FWebGL2ShaderBinding);
		VertexInputs = MakeArrayView(reinterpret_cast<const FWebGL2VertexInput*>(Cursor), Header->NumVertexInputs);
		Cursor += Header->NumVertexInputs * sizeof(FWebGL2VertexInput);
		Names = FAnsiStringView(reinterpret_cast<const ANSICHAR*>(Cursor), Header->NamesLength);
		Cursor += Header->NamesLength;
		Code = FAnsiStringView(reinterpret_cast<const ANSICHAR*>(Cursor), Header->CodeLength);
		Cursor += Header->CodeLength;
		ResourceTable = MakeArrayView(Cursor, Header->ResourceTableLength);
		return true;
	}
};

inline TArray<uint8> WebGL2WriteShaderCode(
	EWebGL2ShaderStage Stage,
	bool bIsStub,
	TConstArrayView<FWebGL2ShaderBinding> Bindings,
	TConstArrayView<FWebGL2VertexInput> VertexInputs,
	TConstArrayView<ANSICHAR> NamesBlob,
	FAnsiStringView Code,
	TConstArrayView<uint8> ResourceTable = {})
{
	FWebGL2ShaderHeader Header;
	Header.Stage = Stage;
	Header.bIsStub = bIsStub ? 1 : 0;
	Header.NumBindings = Bindings.Num();
	Header.NumVertexInputs = VertexInputs.Num();
	Header.NamesLength = NamesBlob.Num();
	Header.CodeLength = Code.Len();
	Header.ResourceTableLength = ResourceTable.Num();

	TArray<uint8> Out;
	Out.Reserve(sizeof(Header) + Bindings.Num() * sizeof(FWebGL2ShaderBinding) + VertexInputs.Num() * sizeof(FWebGL2VertexInput) + NamesBlob.Num() + Code.Len() + ResourceTable.Num());
	Out.Append(reinterpret_cast<const uint8*>(&Header), sizeof(Header));
	if (Bindings.Num() > 0)
	{
		Out.Append(reinterpret_cast<const uint8*>(Bindings.GetData()), Bindings.Num() * sizeof(FWebGL2ShaderBinding));
	}
	if (VertexInputs.Num() > 0)
	{
		Out.Append(reinterpret_cast<const uint8*>(VertexInputs.GetData()), VertexInputs.Num() * sizeof(FWebGL2VertexInput));
	}
	if (NamesBlob.Num() > 0)
	{
		Out.Append(reinterpret_cast<const uint8*>(NamesBlob.GetData()), NamesBlob.Num());
	}
	if (Code.Len() > 0)
	{
		Out.Append(reinterpret_cast<const uint8*>(Code.GetData()), Code.Len());
	}
	if (ResourceTable.Num() > 0)
	{
		Out.Append(ResourceTable.GetData(), ResourceTable.Num());
	}
	return Out;
}
