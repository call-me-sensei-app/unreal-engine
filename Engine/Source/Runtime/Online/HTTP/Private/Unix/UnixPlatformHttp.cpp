// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Unix/UnixPlatformHttp.h"
#if WITH_CURL
#include "Curl/CurlHttp.h"
#include "Curl/CurlHttpManager.h"
#else
#include "HttpManager.h"
#include "NullHttp.h"
#endif

void FUnixPlatformHttp::Init()
{
#if WITH_CURL
	FCurlHttpManager::InitCurl();
#endif
}

class FHttpManager * FUnixPlatformHttp::CreatePlatformHttpManager()
{
#if WITH_CURL
	return new FCurlHttpManager();
#else
	return new FHttpManager();
#endif
}

void FUnixPlatformHttp::Shutdown()
{
#if WITH_CURL
	FCurlHttpManager::ShutdownCurl();
#endif
}

IHttpRequest* FUnixPlatformHttp::ConstructRequest()
{
#if WITH_CURL
	return new FCurlHttpRequest();
#else
	return new FNullHttpRequest();
#endif
}

