// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"
#include "Core/CameraEventHandler.h"
#include "Misc/AutomationTest.h"
#include "Templates/UniquePtr.h"

#if WITH_DEV_AUTOMATION_TESTS && UE_GAMEPLAY_CAMERAS_EVENT_HANDLERS

namespace UE::Cameras::Test
{

class ITestCameraEventHandler
{
public:
	virtual ~ITestCameraEventHandler() = default;
	virtual void OnTestEvent() = 0;
};

class FTestCameraEventListener : public ITestCameraEventHandler
{
public:
	virtual void OnTestEvent() override
	{
		++NumEvents;
	}

	TCameraEventHandler<ITestCameraEventHandler> EventHandler;
	int32 NumEvents = 0;
};

} // namespace UE::Cameras::Test

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGameplayCamerasEventHandlerContainerDestroyTest, "System.Engine.GameplayCameras.EventHandlerContainer.DestroyUnlinksAllListeners", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FGameplayCamerasEventHandlerContainerDestroyTest::RunTest(const FString& Parameters)
{
	using namespace UE::Cameras;
	using namespace UE::Cameras::Test;

	// A single listener used to be left linked as well, so test both a single listener and several
	for (int32 NumListeners : { 1, 3 })
	{
		// The listeners outlive the container, as when an editor object is garbage collected after the asset it listens to
		TArray<FTestCameraEventListener> Listeners;
		Listeners.SetNum(NumListeners);

		TUniquePtr<TCameraEventHandlerContainer<ITestCameraEventHandler>> Container = MakeUnique<TCameraEventHandlerContainer<ITestCameraEventHandler>>();
		for (FTestCameraEventListener& Listener : Listeners)
		{
			Container->Register(Listener.EventHandler, &Listener);
		}

		Container->Notify(&ITestCameraEventHandler::OnTestEvent);
		for (int32 Index = 0; Index < NumListeners; ++Index)
		{
			UTEST_EQUAL(FString::Printf(TEXT("Listener %d of %d received the event"), Index, NumListeners), Listeners[Index].NumEvents, 1);
		}

		Container.Reset();

		for (int32 Index = 0; Index < NumListeners; ++Index)
		{
			UTEST_FALSE(FString::Printf(TEXT("Listener %d of %d is unlinked after the container is destroyed"), Index, NumListeners), Listeners[Index].EventHandler.IsLinked());
		}
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && UE_GAMEPLAY_CAMERAS_EVENT_HANDLERS
