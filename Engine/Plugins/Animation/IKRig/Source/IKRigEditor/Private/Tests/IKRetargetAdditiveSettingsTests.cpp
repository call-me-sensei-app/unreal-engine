// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS

#include "IKRigScriptingTestUtils.h"
#include "Animation/AnimCompressionTypes.h"
#include "Animation/AnimSequence.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeExit.h"
#include "RetargetEditor/IKRetargetBatchOperation.h"
#include "UObject/StrongObjectPtr.h"

#include <atomic>

// The batch retarget clears the additive settings of each copy before it retargets the copy, and restores them after.
// Both writes go through UAnimSequence::SetAdditiveSettings, which waits for the compression in flight (UE-412814).

namespace UE::IKRigEditor::Tests::AdditiveSettings
{
	// The state of the FetchData test hook. It is static, because a compression worker can still be in the hook when the
	// test returns.
	static std::atomic<const UAnimSequence*> GHeldSequence = nullptr;
	static std::atomic<bool> GHoldEntered = false;
	static std::atomic<bool> GHoldRead = false;
	static std::atomic<int32> GReadAdditiveAnimType = INDEX_NONE;

	// Runs on the compression workers of every sequence. Holds the worker of the held sequence before it reads the
	// additive settings, so that a change that does not wait for the compression writes them first.
	static void HoldFetchData(const UAnimSequence& AnimSequence)
	{
		if (&AnimSequence != GHeldSequence.load() || GHoldEntered.exchange(true))
		{
			return;
		}

		FPlatformProcess::Sleep(1.0f);
		GReadAdditiveAnimType.store(static_cast<int32>(AnimSequence.AdditiveAnimType.GetValue()));
		GHoldRead.store(true);
	}

	static bool WaitFor(const std::atomic<bool>& bFlag, const double TimeoutSeconds)
	{
		const double EndTime = FPlatformTime::Seconds() + TimeoutSeconds;
		while (!bFlag.load())
		{
			if (FPlatformTime::Seconds() > EndTime)
			{
				return false;
			}
			FPlatformProcess::Sleep(0.001f);
		}
		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIKRetargetAdditiveSettingsRoundTripTest, "Animation.IKRig.BatchRetarget.AdditiveSettingsRoundTrip", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FIKRetargetAdditiveSettingsRoundTripTest::RunTest(const FString& Parameters)
{
	using namespace UE::IKRigEditor::Tests;
	using namespace UE::IKRigEditor::Tests::AdditiveSettings;

	FTestCharacter Source;
	FTestCharacter Target;
	TStrongObjectPtr<UAnimSequence> BaseSequence(MakeSequence(Source.Skeleton.Get()));
	TStrongObjectPtr<UAnimSequence> Sequence(MakeSequence(Source.Skeleton.Get()));

	// Hold the worker of the compression that the next change starts. A new test skeleton has a new GUID, so the
	// compression key is new and the worker runs FetchData.
	GHoldEntered.store(false);
	GHoldRead.store(false);
	GReadAdditiveAnimType.store(INDEX_NONE);
	GHeldSequence.store(Sequence.Get());
	UE::Anim::Compression::Private::SetFetchDataHookForTesting(&HoldFetchData);
	ON_SCOPE_EXIT
	{
		UE::Anim::Compression::Private::SetFetchDataHookForTesting(nullptr);
		GHeldSequence.store(nullptr);
	};

	Sequence->SetAdditiveSettings(AAT_LocalSpaceBase, ABPT_AnimFrame, 1, BaseSequence.Get());
	if (!TestTrue(TEXT("The compression worker reaches FetchData"), WaitFor(GHoldEntered, 30.0)))
	{
		return false;
	}

	// The prepare step must wait for the held worker before it clears the settings
	FAdditiveRetargetSettings Settings;
	Settings.PrepareForRetarget(Sequence.Get());
	if (TestTrue(TEXT("The compression worker reads the additive settings"), WaitFor(GHoldRead, 30.0)))
	{
		TestEqual(TEXT("The compression worker reads the additive settings of its request"), GReadAdditiveAnimType.load(), static_cast<int32>(AAT_LocalSpaceBase));
	}

	TestEqual(TEXT("Prepare clears AdditiveAnimType"), static_cast<int32>(Sequence->AdditiveAnimType.GetValue()), static_cast<int32>(AAT_None));
	TestEqual(TEXT("Prepare clears RefPoseType"), static_cast<int32>(Sequence->RefPoseType.GetValue()), static_cast<int32>(ABPT_None));
	TestEqual(TEXT("Prepare clears RefFrameIndex"), Sequence->RefFrameIndex, 0);
	TestNull(TEXT("Prepare clears RefPoseSeq"), Sequence->RefPoseSeq.Get());

	// The batch moves the copy to the target skeleton before it restores the settings, so the base sequence is then on
	// another skeleton. The restore must keep it.
	Sequence->SetSkeleton(Target.Skeleton.Get());
	Settings.RestoreOnAsset();
	TestEqual(TEXT("Restore sets AdditiveAnimType"), static_cast<int32>(Sequence->AdditiveAnimType.GetValue()), static_cast<int32>(AAT_LocalSpaceBase));
	TestEqual(TEXT("Restore sets RefPoseType"), static_cast<int32>(Sequence->RefPoseType.GetValue()), static_cast<int32>(ABPT_AnimFrame));
	TestEqual(TEXT("Restore sets RefFrameIndex"), Sequence->RefFrameIndex, 1);
	TestTrue(TEXT("Restore keeps the base sequence on the source skeleton"), Sequence->RefPoseSeq.Get() == BaseSequence.Get());

	// The base sequence on the source skeleton still compresses, through the skeleton remapping
	Sequence->WaitOnExistingCompression();
	TestTrue(TEXT("The restored sequence has valid compressed data"), Sequence->IsCompressedDataValid());
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
