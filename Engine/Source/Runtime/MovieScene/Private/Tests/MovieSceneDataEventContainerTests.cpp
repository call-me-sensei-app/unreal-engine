// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"
#include "EventHandlers/MovieSceneDataEventContainer.h"
#include "Misc/AutomationTest.h"
#include "Templates/UniquePtr.h"

#if WITH_DEV_AUTOMATION_TESTS && UE_MOVIESCENE_EVENTS

namespace UE::MovieScene::Test
{

class ITestDataEventHandler
{
public:
	virtual ~ITestDataEventHandler() = default;
	virtual void OnTestEvent() = 0;
};

class FTestIntrusiveDataEventHandler : public TIntrusiveEventHandler<ITestDataEventHandler>
{
public:
	virtual ~FTestIntrusiveDataEventHandler() override = default;

	virtual void OnTestEvent() override
	{
		++NumEvents;
	}

	int32 NumEvents = 0;
};

class FTestNonIntrusiveDataEventHandler : public ITestDataEventHandler
{
public:
	virtual void OnTestEvent() override
	{
		++NumEvents;
	}

	TNonIntrusiveEventHandler<ITestDataEventHandler> Link;
	int32 NumEvents = 0;
};

} // namespace UE::MovieScene::Test


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMovieSceneDataEventContainerDestroyTest,
		"System.Engine.Sequencer.DataEventContainer.DestroyUnlinksAllHandlers",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMovieSceneDataEventContainerDestroyTest::RunTest(const FString& Parameters)
{
	using namespace UE::MovieScene;
	using namespace UE::MovieScene::Test;

	constexpr int32 NumHandlers = 3;

	// The handlers outlive the container, as when an object owning handlers is garbage collected after the object it listens to
	FTestIntrusiveDataEventHandler IntrusiveHandlers[NumHandlers];
	FTestNonIntrusiveDataEventHandler NonIntrusiveHandlers[NumHandlers];

	TUniquePtr<TDataEventContainer<ITestDataEventHandler>> Container = MakeUnique<TDataEventContainer<ITestDataEventHandler>>();
	for (int32 Index = 0; Index < NumHandlers; ++Index)
	{
		Container->Link(&IntrusiveHandlers[Index]);
		Container->Link(NonIntrusiveHandlers[Index].Link, &NonIntrusiveHandlers[Index]);
	}

	Container->Trigger(&ITestDataEventHandler::OnTestEvent);
	for (int32 Index = 0; Index < NumHandlers; ++Index)
	{
		UTEST_EQUAL(FString::Printf(TEXT("Intrusive handler %d received the event"), Index), IntrusiveHandlers[Index].NumEvents, 1);
		UTEST_EQUAL(FString::Printf(TEXT("Non-intrusive handler %d received the event"), Index), NonIntrusiveHandlers[Index].NumEvents, 1);
	}

	Container.Reset();

	for (int32 Index = 0; Index < NumHandlers; ++Index)
	{
		UTEST_FALSE(FString::Printf(TEXT("Intrusive handler %d is unlinked after the container is destroyed"), Index), IntrusiveHandlers[Index].IsLinked());
		UTEST_FALSE(FString::Printf(TEXT("Non-intrusive handler %d is unlinked after the container is destroyed"), Index), NonIntrusiveHandlers[Index].Link.IsLinked());
	}

	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMovieSceneDataEventContainerHandlerRemovedTest,
		"System.Engine.Sequencer.DataEventContainer.HandlerRemovedBeforeDestroy",
		EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMovieSceneDataEventContainerHandlerRemovedTest::RunTest(const FString& Parameters)
{
	using namespace UE::MovieScene;
	using namespace UE::MovieScene::Test;

	FTestIntrusiveDataEventHandler FirstHandler;
	FTestIntrusiveDataEventHandler LastHandler;

	TUniquePtr<TDataEventContainer<ITestDataEventHandler>> Container = MakeUnique<TDataEventContainer<ITestDataEventHandler>>();
	Container->Link(&LastHandler);
	{
		FTestIntrusiveDataEventHandler MiddleHandler;
		Container->Link(&MiddleHandler);
		Container->Link(&FirstHandler);
	}

	Container->Trigger(&ITestDataEventHandler::OnTestEvent);
	UTEST_EQUAL(TEXT("First handler received the event"), FirstHandler.NumEvents, 1);
	UTEST_EQUAL(TEXT("Last handler received the event"), LastHandler.NumEvents, 1);

	Container.Reset();

	UTEST_FALSE(TEXT("First handler is unlinked after the container is destroyed"), FirstHandler.IsLinked());
	UTEST_FALSE(TEXT("Last handler is unlinked after the container is destroyed"), LastHandler.IsLinked());

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && UE_MOVIESCENE_EVENTS
