// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_TESTS

#include "CoreTypes.h"
#include "Containers/Array.h"
#include "Math/ConvexHull2d.h"
#include "Math/Vector2D.h"
#include "Tests/TestHarnessAdapter.h"

namespace UE::Math::Private::ConvexHull2dTest
{
	TArray<int32> ComputeLegacy2(std::initializer_list<FVector2D> InPoints, TArray<int32> Indices = {})
	{
		TArray<FVector2D> Points(InPoints);
		ConvexHull2D::ComputeConvexHullLegacy2(Points, Indices);
		return Indices;
	}
}

// Inputs the plain march terminates on; several have collinear points where a tie-break would pick different vertices
TEST_CASE_NAMED(FConvexHull2DLegacy2Test, "System::Core::Math::ConvexHull2D::Legacy2", "[ApplicationContextMask][SmokeFilter]")
{
	using namespace UE::Math::Private::ConvexHull2dTest;

	SECTION("Degenerate")
	{
		CHECK(ComputeLegacy2({ FVector2D(3, 4) }) == TArray<int32>({ 0 }));
		CHECK(ComputeLegacy2({ FVector2D(1, 0), FVector2D(0, 1) }) == TArray<int32>({ 1, 0 }));
	}

	SECTION("Collinear lines")
	{
		CHECK(ComputeLegacy2({ FVector2D(0, 0), FVector2D(1, 0), FVector2D(2, 0) }) == TArray<int32>({ 0, 1 }));
		CHECK(ComputeLegacy2({ FVector2D(0, 0), FVector2D(0, 1), FVector2D(0, 2) }) == TArray<int32>({ 0, 1 }));
		CHECK(ComputeLegacy2({ FVector2D(0, 0), FVector2D(1, 1), FVector2D(2, 2) }) == TArray<int32>({ 0, 1 }));
	}

	SECTION("Polygons")
	{
		CHECK(ComputeLegacy2({ FVector2D(0, 0), FVector2D(1, 0), FVector2D(0, 1), FVector2D(1, 1) }) == TArray<int32>({ 0, 2, 3, 1 }));
		CHECK(ComputeLegacy2({ FVector2D(0, 0), FVector2D(2, 0), FVector2D(1, 1), FVector2D(0, 2), FVector2D(2, 2) }) == TArray<int32>({ 0, 3, 4, 1 }));
		CHECK(ComputeLegacy2({ FVector2D(0, 0), FVector2D(1, 0), FVector2D(2, 0), FVector2D(3, 1), FVector2D(0, 2), FVector2D(0, 3), FVector2D(1, 3), FVector2D(2, 3), FVector2D(3, 3) })
			== TArray<int32>({ 0, 4, 5, 6, 7, 8, 3, 2 }));
		CHECK(ComputeLegacy2({ FVector2D(2, 2), FVector2D(6, 2), FVector2D(1, 3), FVector2D(6, 3), FVector2D(2, 4), FVector2D(5, 4), FVector2D(6, 4) })
			== TArray<int32>({ 2, 4, 5, 6, 1, 0 }));
	}

	SECTION("Duplicate points")
	{
		CHECK(ComputeLegacy2({ FVector2D(1, 0), FVector2D(2, 0), FVector2D(2, 0), FVector2D(1, 1), FVector2D(2, 1), FVector2D(2, 1), FVector2D(0, 2), FVector2D(1, 2), FVector2D(2, 2) })
			== TArray<int32>({ 6, 7, 8, 1, 0 }));
	}

	SECTION("Appends to existing indices")
	{
		CHECK(ComputeLegacy2({ FVector2D(0, 0), FVector2D(1, 0), FVector2D(0, 1), FVector2D(1, 1) }, { 7 }) == TArray<int32>({ 7, 0, 2, 3, 1 }));
	}
}

// A one texel wide '/' line in SubUV texel scan order makes the plain march cycle between the last two points
TEST_CASE_NAMED(FConvexHull2DLegacy2CycleTest, "System::Core::Math::ConvexHull2D::Legacy2Cycle", "[ApplicationContextMask][SmokeFilter]")
{
	using namespace UE::Math::Private::ConvexHull2dTest;

	SECTION("Collinear anti-diagonal")
	{
		CHECK(ComputeLegacy2({ FVector2D(2, 0), FVector2D(1, 1), FVector2D(0, 2) }) == TArray<int32>({ 2, 0 }));
		CHECK(ComputeLegacy2({ FVector2D(0.375, 0), FVector2D(0.25, 0.125), FVector2D(0.125, 0.25), FVector2D(0, 0.375) }) == TArray<int32>({ 3, 0 }));
	}

	SECTION("Non-collinear input")
	{
		CHECK(ComputeLegacy2({ FVector2D(2, 0), FVector2D(1, 1), FVector2D(0, 2), FVector2D(2, 3) }) == TArray<int32>({ 2, 3, 0 }));
	}

	SECTION("Duplicate points")
	{
		CHECK(ComputeLegacy2({ FVector2D(2, 0), FVector2D(1, 1), FVector2D(0, 2), FVector2D(0, 2), FVector2D(2, 0) }) == TArray<int32>({ 2, 0 }));
	}

	SECTION("Appends to existing indices")
	{
		CHECK(ComputeLegacy2({ FVector2D(2, 0), FVector2D(1, 1), FVector2D(0, 2) }, { 7 }) == TArray<int32>({ 7, 2, 0 }));
	}
}

#endif // WITH_TESTS
