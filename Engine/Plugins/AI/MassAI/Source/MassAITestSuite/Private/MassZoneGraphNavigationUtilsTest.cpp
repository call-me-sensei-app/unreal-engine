// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AITestsCommon.h"
#include "Engine/World.h"
#include "Mass/EntityHandle.h"
#include "MassNavigationFragments.h"
#include "MassZoneGraphNavigationFragments.h"
#include "MassZoneGraphNavigationUtils.h"
#include "ZoneGraphData.h"
#include "ZoneGraphSubsystem.h"
#include "ZoneGraphTypes.h"

UE_DISABLE_OPTIMIZATION_SHIP

namespace UE::Mass::ZoneGraphNavigation::Tests
{

struct FActivateActionStand_UnregisteredZoneGraphData : FAITestBase
{
	virtual bool InstantTest() override
	{
		const UZoneGraphSubsystem* ZoneGraph = UWorld::GetSubsystem<UZoneGraphSubsystem>(&GetWorld());
		AITEST_NOT_NULL("The test world's UZoneGraphSubsystem", ZoneGraph);

		// the handle of zone graph data that registered with the subsystem and then got destroyed, as when it streams out
		FActorSpawnParameters SpawnParameters;
		SpawnParameters.ObjectFlags = RF_Transient;
		AZoneGraphData* ZoneGraphData = GetWorld().SpawnActor<AZoneGraphData>(SpawnParameters);
		AITEST_NOT_NULL("The spawned zone graph data", ZoneGraphData);
		const FZoneGraphDataHandle UnregisteredData = ZoneGraphData->GetStorage().DataHandle;
		AITEST_NOT_NULL("The zone graph data is expected to be registered", ZoneGraph->GetZoneGraphStorage(UnregisteredData));
		ZoneGraphData->Destroy();
		AITEST_NULL("The zone graph data is expected to be unregistered", ZoneGraph->GetZoneGraphStorage(UnregisteredData));
		FMassZoneGraphLaneLocationFragment LaneLocation;
		LaneLocation.LaneHandle = FZoneGraphLaneHandle(/*InLaneIndex=*/0, UnregisteredData);

		FMassMoveTargetFragment MoveTarget;
		MoveTarget.CreateReplicatedAction(EMassMovementAction::Stand, /*InActionID=*/1, /*InWorldStartTime=*/0., /*InServerStartTime=*/0.);
		FMassZoneGraphShortPathFragment ShortPath;
		FMassZoneGraphCachedLaneFragment CachedLane;

		const bool bActivated = UE::MassNavigation::ActivateActionStand(GetWorld(), /*Requester=*/nullptr, FMassEntityHandle(), *ZoneGraph, LaneLocation
			, /*DesiredSpeed=*/0.f, MoveTarget, ShortPath, CachedLane);

		AITEST_FALSE("A stand on a lane of unregistered zone graph data is expected to fail", bActivated);
		return true;
	}
};
IMPLEMENT_AI_INSTANT_TEST(FActivateActionStand_UnregisteredZoneGraphData, "System.Mass.Navigation.ZoneGraph.ActivateActionStand.UnregisteredZoneGraphData");

} // UE::Mass::ZoneGraphNavigation::Tests

UE_ENABLE_OPTIMIZATION_SHIP
