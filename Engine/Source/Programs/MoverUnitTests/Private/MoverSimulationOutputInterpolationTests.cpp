// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MoverSimulationTypes.h"
#include "MoverTypes.h"

#include <catch2/catch_test_macros.hpp>

namespace
{
	UE::Mover::FSimulationOutputData MakeOutputData(FName MovementMode, bool bIsOnGround)
	{
		UE::Mover::FSimulationOutputData Data;
		Data.SyncState.MovementMode = MovementMode;
		if (bIsOnGround)
		{
			Data.InternalGameplayTags.AddTag(Mover_IsOnGround);
		}
		return Data;
	}

	FMoverTimeStep MakeTimeStep(int32 ServerFrame, double BaseSimTimeMs)
	{
		FMoverTimeStep TimeStep;
		TimeStep.ServerFrame = ServerFrame;
		TimeStep.BaseSimTimeMs = BaseSimTimeMs;
		TimeStep.StepMs = 100.0f;
		return TimeStep;
	}

	void AddTransitionEvents(UE::Mover::FSimulationOutputData& ToData, const FMoverTimeStep& EventTime, FName PreviousMode, FName NewMode, bool bWasGroundTagAdded)
	{
		ToData.Events.Add(MakeShared<FMovementModeChangedEventData>(EventTime, PreviousMode, NewMode));
		ToData.Events.Add(MakeShared<FMoverGameplayTagChangeEventData>(EventTime, Mover_IsOnGround, bWasGroundTagAdded));
	}
}

TEST_CASE("Mover::SimulationOutputRecord::InterpolatesMovementModeAtEventTime", "[Mover][Interpolation]")
{
	const FMoverTimeStep EventTime = MakeTimeStep(2, 50.0);
	const FMoverTimeStep BeforeEventTime = MakeTimeStep(2, 49.0);
	const FMoverTimeStep AfterEventTime = MakeTimeStep(2, 51.0);

	SECTION("Walking to Falling")
	{
		UE::Mover::FSimulationOutputRecord Record;
		UE::Mover::FSimulationOutputData FromData = MakeOutputData(DefaultModeNames::Walking, true);
		UE::Mover::FSimulationOutputData ToData = MakeOutputData(DefaultModeNames::Falling, false);
		AddTransitionEvents(ToData, EventTime, DefaultModeNames::Walking, DefaultModeNames::Falling, false);
		Record.Add(MakeTimeStep(1, 0.0), FromData);
		Record.Add(MakeTimeStep(2, 100.0), ToData);

		FMoverTimeStep OutputTimeStep;
		UE::Mover::FSimulationOutputData OutputData;
		Record.CreateInterpolatedResult(BeforeEventTime.BaseSimTimeMs, OutputTimeStep, OutputData);
		CHECK(OutputData.SyncState.MovementMode == DefaultModeNames::Walking);
		CHECK(OutputData.InternalGameplayTags.HasTagExact(Mover_IsOnGround));

		Record.CreateInterpolatedResult(AfterEventTime.BaseSimTimeMs, OutputTimeStep, OutputData);
		CHECK(OutputData.SyncState.MovementMode == DefaultModeNames::Falling);
		CHECK_FALSE(OutputData.InternalGameplayTags.HasTagExact(Mover_IsOnGround));
	}

	SECTION("Falling to Walking")
	{
		UE::Mover::FSimulationOutputRecord Record;
		UE::Mover::FSimulationOutputData FromData = MakeOutputData(DefaultModeNames::Falling, false);
		UE::Mover::FSimulationOutputData ToData = MakeOutputData(DefaultModeNames::Walking, true);
		AddTransitionEvents(ToData, EventTime, DefaultModeNames::Falling, DefaultModeNames::Walking, true);
		Record.Add(MakeTimeStep(1, 0.0), FromData);
		Record.Add(MakeTimeStep(2, 100.0), ToData);

		FMoverTimeStep OutputTimeStep;
		UE::Mover::FSimulationOutputData OutputData;
		Record.CreateInterpolatedResult(BeforeEventTime.BaseSimTimeMs, OutputTimeStep, OutputData);
		CHECK(OutputData.SyncState.MovementMode == DefaultModeNames::Falling);
		CHECK_FALSE(OutputData.InternalGameplayTags.HasTagExact(Mover_IsOnGround));

		Record.CreateInterpolatedResult(AfterEventTime.BaseSimTimeMs, OutputTimeStep, OutputData);
		CHECK(OutputData.SyncState.MovementMode == DefaultModeNames::Walking);
		CHECK(OutputData.InternalGameplayTags.HasTagExact(Mover_IsOnGround));
	}

	SECTION("Out-of-order transitions are applied chronologically")
	{
		UE::Mover::FSimulationOutputRecord Record;
		UE::Mover::FSimulationOutputData FromData = MakeOutputData(DefaultModeNames::Walking, true);
		UE::Mover::FSimulationOutputData ToData = MakeOutputData(DefaultModeNames::Walking, true);
		const FMoverTimeStep EarlierEventTime = MakeTimeStep(2, 25.0);
		const FMoverTimeStep LaterEventTime = MakeTimeStep(2, 75.0);

		// Deliberately enqueue mode events out of time order. Tag events remain in timestamp order.
		ToData.Events.Add(MakeShared<FMovementModeChangedEventData>(LaterEventTime, DefaultModeNames::Falling, DefaultModeNames::Walking));
		ToData.Events.Add(MakeShared<FMoverGameplayTagChangeEventData>(EarlierEventTime, Mover_IsOnGround, false));
		ToData.Events.Add(MakeShared<FMoverGameplayTagChangeEventData>(LaterEventTime, Mover_IsOnGround, true));
		ToData.Events.Add(MakeShared<FMovementModeChangedEventData>(EarlierEventTime, DefaultModeNames::Walking, DefaultModeNames::Falling));
		Record.Add(MakeTimeStep(1, 0.0), FromData);
		Record.Add(MakeTimeStep(2, 100.0), ToData);

		FMoverTimeStep OutputTimeStep;
		UE::Mover::FSimulationOutputData OutputData;
		Record.CreateInterpolatedResult(80.0, OutputTimeStep, OutputData);
		CHECK(OutputData.SyncState.MovementMode == DefaultModeNames::Walking);
		CHECK(OutputData.InternalGameplayTags.HasTagExact(Mover_IsOnGround));
	}

	SECTION("From snapshot that already holds the window's final mode")
	{
		UE::Mover::FSimulationOutputRecord Record;
		UE::Mover::FSimulationOutputData FromData = MakeOutputData(DefaultModeNames::Falling, false);
		UE::Mover::FSimulationOutputData ToData = MakeOutputData(DefaultModeNames::Falling, false);
		ToData.Events.Add(MakeShared<FMovementModeChangedEventData>(EventTime, DefaultModeNames::Walking, DefaultModeNames::Falling));
		Record.Add(MakeTimeStep(1, 0.0), FromData);
		Record.Add(MakeTimeStep(2, 100.0), ToData);

		FMoverTimeStep OutputTimeStep;
		UE::Mover::FSimulationOutputData OutputData;
		Record.CreateInterpolatedResult(BeforeEventTime.BaseSimTimeMs, OutputTimeStep, OutputData);
		CHECK(OutputData.SyncState.MovementMode == DefaultModeNames::Walking);

		Record.CreateInterpolatedResult(AfterEventTime.BaseSimTimeMs, OutputTimeStep, OutputData);
		CHECK(OutputData.SyncState.MovementMode == DefaultModeNames::Falling);
	}
}
