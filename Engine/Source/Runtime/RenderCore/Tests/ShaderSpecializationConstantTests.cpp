// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "CoreTypes.h"
#include "ShaderCore.h"
#include "TestHarness.h"

// Compiled shaders store these hashes. A value that changes here means every cached shader with specialization constants
// has lost its resource exclusions: bring the old hash back, or give the shader formats that write specialization constant
// data new versions.
TEST_CASE("Shaders::RenderCore::SpecializationConstantHashIsStable", "[RenderCore]")
{
	CHECK(FSpecializationConstantData::HashValues({}) == 0x00000000u);
	CHECK(FSpecializationConstantData::HashValues({ 0 }) == 0x2144DF1Cu);
	CHECK(FSpecializationConstantData::HashValues({ 1 }) == 0x99F8B879u);
	CHECK(FSpecializationConstantData::HashValues({ 0, 1 }) == 0xDD9EB80Cu);
	CHECK(FSpecializationConstantData::HashValues({ 1, 0 }) == 0xA988DFF7u);
	CHECK(FSpecializationConstantData::HashValues({ -1, 7 }) == 0x6228C746u);
	CHECK(FSpecializationConstantData::HashValues({ 1, 0, 2, 0, 1, 1 }) == 0xD152ED9Fu);
}

#endif // WITH_LOW_LEVEL_TESTS
