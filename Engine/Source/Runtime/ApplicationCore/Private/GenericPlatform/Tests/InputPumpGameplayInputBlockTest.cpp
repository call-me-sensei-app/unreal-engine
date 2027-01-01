// Copyright Epic Games, Inc. All Rights Reserved.

#include "GenericPlatform/AsyncInputConsumer.h"
#include "GenericPlatform/GenericPlatformInputEvent.h"
#include "GenericPlatform/GenericPlatformInputPump.h"

#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/Build.h"
#include "Templates/SharedPointer.h"

#if WITH_DEV_AUTOMATION_TESTS && ALLOW_CONSOLE

// The developer console consumes keys in the game-thread routing. A consumer that hands device input to
// gameplay from another thread does not pass through that routing, so the pump holds its input back while
// the console is open. Consumers that only observe, or that feed the game-thread routing, are not affected.

namespace UE::InputPumpGameplayInputBlockTest::Private
{
	// Key codes no keyboard sends, so input from a real device in use during the test is ignored.
	constexpr int32 TestKeyCode = 0x7A11;

	class FBlockTestConsumer final : public FAsyncInputConsumer
	{
	public:
		virtual void OnKeyDown(uint64 /*EventTimestamp*/, const FInputEventKeyDown& Event) override
		{
			if (Event.KeyCode == TestKeyCode)
			{
				++NumKeyDowns;
			}
		}

		virtual void OnKeyUp(uint64 /*EventTimestamp*/, const FInputEventKeyUp& Event) override
		{
			if (Event.KeyCode == TestKeyCode)
			{
				++NumKeyUps;
			}
		}

		virtual void OnInputFlush(uint64 /*EventTimestamp*/, const FInputEventFlush& /*Event*/) override
		{
			++NumFlushes;
		}

		int32 NumKeyDowns = 0;
		int32 NumKeyUps = 0;
		int32 NumFlushes = 0;
	};

	static void EnqueueBlockTestKeyDown(const int32 KeyCode)
	{
		FGenericPlatformInputEvent Event;
		Event.EventTimestamp = FPlatformTime::Cycles64();
		Event.Channel = EInputEventChannel::Platform;
		Event.Payload.Emplace<FInputEventKeyDown>(FInputEventKeyDown{ KeyCode, 0u, false });
		FGenericPlatformInputPump::Get().EnqueueToAllConsumers(Event);
	}

	// Registers a consumer of each routing. On exit it removes them and any block the test still holds.
	struct FScopedPumpConsumers
	{
		FScopedPumpConsumers()
		{
			FGenericPlatformInputPump& Pump = FGenericPlatformInputPump::Get();
			Pump.RegisterConsumer(Gameplay, EInputEventChannel::Platform, EInputConsumerRouting::DirectToGameplay);
			Pump.RegisterConsumer(Observer, EInputEventChannel::Platform);
		}

		~FScopedPumpConsumers()
		{
			FGenericPlatformInputPump& Pump = FGenericPlatformInputPump::Get();
			for (; NumBlocksHeld > 0; --NumBlocksHeld)
			{
				Pump.RemoveGameplayInputBlock();
			}
			Pump.UnregisterConsumer(Gameplay);
			Pump.UnregisterConsumer(Observer);
		}

		void DrainBoth()
		{
			Gameplay->ProcessQueuedEvents();
			Observer->ProcessQueuedEvents();
		}

		TSharedRef<FBlockTestConsumer> Gameplay = MakeShared<FBlockTestConsumer>();
		TSharedRef<FBlockTestConsumer> Observer = MakeShared<FBlockTestConsumer>();
		int32 NumBlocksHeld = 0;
	};

	// The pump is process-wide. With the developer console open it is already blocked, and the tests cannot tell
	// their own block from that one.
	static bool CanRunPumpTest(FAutomationTestBase& Test)
	{
		if (FGenericPlatformInputPump::Get().IsGameplayInputBlocked())
		{
			Test.AddInfo(TEXT("Skipped: gameplay input is already blocked (the developer console is open)."));
			return false;
		}
		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FInputPumpGameplayInputBlockTest,
	"System.Runtime.ApplicationCore.InputPump.GameplayInputBlock",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)

bool FInputPumpGameplayInputBlockTest::RunTest(const FString& Parameters)
{
	using namespace UE::InputPumpGameplayInputBlockTest::Private;

	if (!CanRunPumpTest(*this))
	{
		return true;
	}

	FGenericPlatformInputPump& Pump = FGenericPlatformInputPump::Get();
	FScopedPumpConsumers Consumers;
	FBlockTestConsumer& Gameplay = Consumers.Gameplay.Get();
	FBlockTestConsumer& Observer = Consumers.Observer.Get();

	// 1 - With no block, both consumers receive the event.
	EnqueueBlockTestKeyDown(TestKeyCode);
	Consumers.DrainBoth();
	TestEqual(TEXT("Unblocked: the gameplay consumer receives the key"), Gameplay.NumKeyDowns, 1);
	TestEqual(TEXT("Unblocked: the observer receives the key"), Observer.NumKeyDowns, 1);

	// 2 - The first block flushes the gameplay consumer, which then receives no input events.
	Pump.AddGameplayInputBlock();
	++Consumers.NumBlocksHeld;
	TestTrue(TEXT("The pump reports the block"), Pump.IsGameplayInputBlocked());

	EnqueueBlockTestKeyDown(TestKeyCode);
	Consumers.DrainBoth();
	TestEqual(TEXT("Blocked: the gameplay consumer is told to release its held input"), Gameplay.NumFlushes, 1);
	TestEqual(TEXT("Blocked: the gameplay consumer does not receive the key"), Gameplay.NumKeyDowns, 1);
	TestEqual(TEXT("Blocked: the observer is not flushed"), Observer.NumFlushes, 0);
	TestEqual(TEXT("Blocked: the observer still receives the key"), Observer.NumKeyDowns, 2);

	// The console keeps releases from the game-thread player input too. One that got through would fire the
	// bindings on it.
	{
		FGenericPlatformInputEvent Event;
		Event.EventTimestamp = FPlatformTime::Cycles64();
		Event.Channel = EInputEventChannel::Platform;
		Event.Payload.Emplace<FInputEventKeyUp>(FInputEventKeyUp{ TestKeyCode, 0u, false });
		Pump.EnqueueToAllConsumers(Event);
	}
	Consumers.DrainBoth();
	TestEqual(TEXT("Blocked: the gameplay consumer does not receive the release"), Gameplay.NumKeyUps, 0);
	TestEqual(TEXT("Blocked: the observer receives the release"), Observer.NumKeyUps, 1);

	// 3 - Blocks are counted: a second one does not flush again, and removing one keeps the block.
	Pump.AddGameplayInputBlock();
	++Consumers.NumBlocksHeld;
	Pump.RemoveGameplayInputBlock();
	--Consumers.NumBlocksHeld;
	TestTrue(TEXT("One of two blocks removed: still blocked"), Pump.IsGameplayInputBlocked());

	EnqueueBlockTestKeyDown(TestKeyCode);
	Consumers.DrainBoth();
	TestEqual(TEXT("A second block does not flush again"), Gameplay.NumFlushes, 1);
	TestEqual(TEXT("Still blocked: the gameplay consumer does not receive the key"), Gameplay.NumKeyDowns, 1);

	// 4 - Removing the last block restores delivery.
	Pump.RemoveGameplayInputBlock();
	--Consumers.NumBlocksHeld;
	TestFalse(TEXT("The pump reports no block"), Pump.IsGameplayInputBlocked());

	EnqueueBlockTestKeyDown(TestKeyCode);
	Consumers.DrainBoth();
	TestEqual(TEXT("Unblocked again: the gameplay consumer receives the key"), Gameplay.NumKeyDowns, 2);
	TestEqual(TEXT("The observer received every key"), Observer.NumKeyDowns, 4);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && ALLOW_CONSOLE
