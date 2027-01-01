// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AITestsCommon.h"
#include "Engine/World.h"
#include "EnvironmentQuery/EnvQuery.h"
#include "EnvironmentQuery/EnvQueryOption.h"
#include "EnvironmentQuery/EQSTestingPawn.h"
#include "EnvironmentQuery/Generators/EnvQueryGenerator_CurrentLocation.h"
#include "EnvironmentQuery/TestEnvQueryGenerator_Async.h"
#include "GameFramework/Controller.h"

// AEQSTestingPawn::RunEQSQuery runs every step of a query in one call when TimeLimitPerStep is not positive.
// A step that leaves a node running async must end that call, or the loop spins until the node answers.
struct FAITest_EQSTestingPawnRun : public FAITestBase
{
	AEQSTestingPawn* Pawn = nullptr;

	virtual bool SetUp() override
	{
		FActorSpawnParameters SpawnParams;
		SpawnParams.ObjectFlags = RF_Transient;
		SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		Pawn = GetWorld().SpawnActor<AEQSTestingPawn>(SpawnParams);
		AITEST_NOT_NULL("Testing pawn", Pawn);
		AITEST_TRUE("Default time limit runs every step in one call", Pawn->TimeLimitPerStep <= 0.f);
		UTestEnvQueryGenerator_Async::NumGenerateCalls = 0;
		return true;
	}

	UEnvQuery* MakeQuery(TSubclassOf<UEnvQueryGenerator> GeneratorClass)
	{
		UEnvQuery* Query = NewAutoDestroyObject<UEnvQuery>();
		UEnvQueryOption* Option = NewObject<UEnvQueryOption>(Query);
		Option->Generator = NewObject<UEnvQueryGenerator>(Option, GeneratorClass);
		Query->GetOptionsMutable().Add(Option);
		return Query;
	}

	virtual void TearDown() override
	{
		if (Pawn)
		{
			// RunEQSQuery spawns the pawn's default controller
			if (AController* Controller = Pawn->GetController())
			{
				Controller->Destroy();
			}
			Pawn->Destroy();
		}
		FAITestBase::TearDown();
	}
};

IMPLEMENT_INSTANT_TEST_WITH_FIXTURE(FAITest_EQSTestingPawnRun, "System.AI.EQS.Testing Pawn", AsyncGeneratorLeavesRunInFlight)
{
	Pawn->QueryTemplate = MakeQuery(UTestEnvQueryGenerator_Async::StaticClass());
	Pawn->RunEQSQuery();

	AITEST_TRUE("GenerateItems ran once", UTestEnvQueryGenerator_Async::NumGenerateCalls == 1);
	// the pawn shows step 0 after a run that has not finished
	const FEnvQueryInstance* Step = Pawn->GetQueryInstance();
	AITEST_NOT_NULL("A step was recorded", Step);
	AITEST_FALSE("The run is still in flight", Step->IsFinished());
	AITEST_TRUE("The recorded step waits on the async generator", Step->IsCurrentlyRunningAsync());
	return true;
}

IMPLEMENT_INSTANT_TEST_WITH_FIXTURE(FAITest_EQSTestingPawnRun, "System.AI.EQS.Testing Pawn", SyncQueryFinishesInOneCall)
{
	Pawn->QueryTemplate = MakeQuery(UEnvQueryGenerator_CurrentLocation::StaticClass());
	Pawn->RunEQSQuery();

	// a finished run shows its last step
	const FEnvQueryInstance* Step = Pawn->GetQueryInstance();
	AITEST_NOT_NULL("A step was recorded", Step);
	AITEST_TRUE("The run finished", Step->IsFinished());
	AITEST_FALSE("The run is not waiting on a node", Step->IsCurrentlyRunningAsync());
	return true;
}
