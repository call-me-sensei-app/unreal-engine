// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_TESTS && (PLATFORM_HAS_BSD_SOCKETS || PLATFORM_HAS_BSD_IPV6_SOCKETS)

#include "BSDSockets/SocketsBSD.h"

#if PLATFORM_HAS_BSD_SOCKET_FEATURE_POLL && USE_SOCKET_FEATURE_POLL && !defined(UE_SOCKET_API_WRAPPER)

#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/Thread.h"
#include "Misc/ScopeExit.h"
#include "Tests/TestHarnessAdapter.h"

#include <atomic>
#include <pthread.h>
#include <signal.h>

namespace UE::Sockets::Tests
{

static std::atomic<int32> InterruptSignalsHandled{0};

static void CountInterruptSignal(int Signal)
{
	InterruptSignalsHandled.fetch_add(1, std::memory_order_relaxed);
}

// The editor installs handlers like this one for SIGCHLD; SA_RESTART does not restart poll().
TEST_CASE_NAMED(FSocketWaitForPendingConnectionInterruptedTest, "System::Sockets::WaitForPendingConnection::Interrupted", "[Sockets]")
{
	const SOCKET NativeSocket = socket(AF_INET, SOCK_STREAM, 0);
	REQUIRE(NativeSocket != INVALID_SOCKET);
	FSocketBSD ListenSocket(NativeSocket, SOCKTYPE_Streaming, TEXT("Interrupted wait test"), FNetworkProtocolTypes::IPv4, nullptr);

	sockaddr_in Address = {};
	Address.sin_family = AF_INET;
	Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	Address.sin_port = 0;
	REQUIRE(bind(NativeSocket, reinterpret_cast<const sockaddr*>(&Address), sizeof(Address)) == 0);
	REQUIRE(ListenSocket.Listen(1));

	struct sigaction Action = {};
	Action.sa_handler = &CountInterruptSignal;
	sigemptyset(&Action.sa_mask);
	Action.sa_flags = SA_RESTART;
	struct sigaction PreviousAction = {};
	REQUIRE(sigaction(SIGUSR1, &Action, &PreviousAction) == 0);
	ON_SCOPE_EXIT
	{
		sigaction(SIGUSR1, &PreviousAction, nullptr);
	};
	InterruptSignalsHandled.store(0);

	// Signalled repeatedly so at least one lands inside poll() however late the wait starts, and capped so a
	// wait that restarted its full timeout on every interruption still ends.
	const pthread_t WaitingThread = pthread_self();
	std::atomic<bool> bWaitFinished{false};
	FThread SignallingThread(TEXT("SocketWaitInterrupter"), [WaitingThread, &bWaitFinished]()
	{
		const double GiveUpTime = FPlatformTime::Seconds() + 3.0;
		while (!bWaitFinished.load() && FPlatformTime::Seconds() < GiveUpTime)
		{
			FPlatformProcess::SleepNoStats(0.02f);
			pthread_kill(WaitingThread, SIGUSR1);
		}
	});

	const double WaitSeconds = 0.5;
	bool bHasPendingConnection = true;
	const double StartTime = FPlatformTime::Seconds();
	const bool bSucceeded = ListenSocket.WaitForPendingConnection(bHasPendingConnection, FTimespan::FromSeconds(WaitSeconds));
	const double ElapsedSeconds = FPlatformTime::Seconds() - StartTime;
	bWaitFinished.store(true);
	SignallingThread.Join();

	CHECK(InterruptSignalsHandled.load() > 0);
	CHECK(bSucceeded);
	CHECK_FALSE(bHasPendingConnection);
	CHECK(ElapsedSeconds >= WaitSeconds * 0.9);
	CHECK(ElapsedSeconds < 2.0);
}

}

#endif

#endif
