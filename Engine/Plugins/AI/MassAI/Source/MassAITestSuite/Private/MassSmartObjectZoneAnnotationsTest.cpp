// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AITestsCommon.h"
#include "SmartObjectTypes.h"
#include "SmartObjectZoneAnnotations.h"
#include "ZoneGraphTypes.h"

UE_DISABLE_OPTIMIZATION_SHIP

namespace UE::Mass::SmartObjects::Tests
{

/** Tests USmartObjectZoneAnnotations::GetSmartObjectLaneLocation on annotation data that holds two smart objects. */
struct FZoneAnnotationsTestBase : FAITestBase
{
	static constexpr int32 LaneIndex = 3;
	static constexpr float DistanceAlongLane = 250.f;

	USmartObjectZoneAnnotations* Annotations = nullptr;
	FZoneGraphDataHandle DataHandle = FZoneGraphDataHandle(/*InIndex=*/0, /*InGeneration=*/1);
	FSmartObjectHandle KnownObject;

	virtual bool SetUp() override
	{
		if (!FAITestBase::SetUp())
		{
			return false;
		}

		KnownObject = FSmartObjectHandleFactory::CreateHandleForDynamicObject();

		FSmartObjectZoneAnnotationsInstanceData InstanceData;
		FSmartObjectAnnotationData& Data = InstanceData.SmartObjectAnnotations.AddDefaulted_GetRef();
		Data.DataHandle = DataHandle;
		const FSmartObjectHandle OtherObject = FSmartObjectHandleFactory::CreateHandleForDynamicObject();
		Data.SmartObjectLaneLocations.Emplace(OtherObject, /*InLaneIndex=*/1, /*InDistanceAlongLane=*/50.f);
		Data.SmartObjectToLaneLocationIndexLookup.Add(OtherObject, 0);
		Data.SmartObjectLaneLocations.Emplace(KnownObject, LaneIndex, DistanceAlongLane);
		Data.SmartObjectToLaneLocationIndexLookup.Add(KnownObject, 1);

		Annotations = NewAutoDestroyObject<USmartObjectZoneAnnotations>();
		Annotations->ApplyComponentInstanceData(&InstanceData);
		return true;
	}
};

struct FZoneAnnotations_KnownObject : FZoneAnnotationsTestBase
{
	virtual bool InstantTest() override
	{
		const TOptional<FSmartObjectLaneLocation> Location = Annotations->GetSmartObjectLaneLocation(DataHandle, KnownObject);

		AITEST_TRUE("An object in the annotation data is expected to have a lane location", Location.IsSet());
		AITEST_EQUAL("The lane location is expected to be the one stored for the object", Location->ObjectHandle, KnownObject);
		AITEST_EQUAL("The lane index is expected to be the stored one", Location->LaneIndex, LaneIndex);
		AITEST_EQUAL("The distance along the lane is expected to be the stored one", Location->DistanceAlongLane, DistanceAlongLane);
		return true;
	}
};
IMPLEMENT_AI_INSTANT_TEST(FZoneAnnotations_KnownObject, "System.Mass.SmartObjects.ZoneAnnotations.LaneLocation.KnownObject");

struct FZoneAnnotations_UnknownObject : FZoneAnnotationsTestBase
{
	virtual bool InstantTest() override
	{
		const FSmartObjectHandle UnknownObject = FSmartObjectHandleFactory::CreateHandleForDynamicObject();
		AITEST_NOT_NULL("The annotation data of the zone graph data", Annotations->GetAnnotationData(DataHandle));

		const TOptional<FSmartObjectLaneLocation> Location = Annotations->GetSmartObjectLaneLocation(DataHandle, UnknownObject);

		AITEST_FALSE("An object missing from the annotation data is not expected to have a lane location", Location.IsSet());
		return true;
	}
};
IMPLEMENT_AI_INSTANT_TEST(FZoneAnnotations_UnknownObject, "System.Mass.SmartObjects.ZoneAnnotations.LaneLocation.UnknownObject");

struct FZoneAnnotations_UnknownZoneGraphData : FZoneAnnotationsTestBase
{
	virtual bool InstantTest() override
	{
		const FZoneGraphDataHandle UnknownDataHandle(/*InIndex=*/1, /*InGeneration=*/1);

		const TOptional<FSmartObjectLaneLocation> Location = Annotations->GetSmartObjectLaneLocation(UnknownDataHandle, KnownObject);

		AITEST_FALSE("Zone graph data without annotation data is not expected to give a lane location", Location.IsSet());
		return true;
	}
};
IMPLEMENT_AI_INSTANT_TEST(FZoneAnnotations_UnknownZoneGraphData, "System.Mass.SmartObjects.ZoneAnnotations.LaneLocation.UnknownZoneGraphData");

} // UE::Mass::SmartObjects::Tests

UE_ENABLE_OPTIMIZATION_SHIP
