// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Android/AndroidPlatformHttp.h"
#if WITH_CURL
#include "Curl/CurlHttp.h"
#include "Curl/CurlHttpManager.h"
#else
#include "HttpManager.h"
#include "NullHttp.h"
#endif

void FAndroidPlatformHttp::Init()
{
#if WITH_CURL
	FCurlHttpManager::InitCurl();
#endif
}

class FHttpManager * FAndroidPlatformHttp::CreatePlatformHttpManager()
{
#if WITH_CURL
	return new FCurlHttpManager();
#else
	return new FHttpManager();
#endif
}

void FAndroidPlatformHttp::Shutdown()
{
#if WITH_CURL
	FCurlHttpManager::ShutdownCurl();
#endif
}

IHttpRequest* FAndroidPlatformHttp::ConstructRequest()
{
#if WITH_CURL
	return new FCurlHttpRequest();
#else
	return new FNullHttpRequest();
#endif
}

TOptional<FString> FAndroidPlatformHttp::GetOperatingSystemProxyAddress()
{
	FString ProxyAddress;

#if USE_ANDROID_JNI
	extern int32 AndroidThunkCpp_GetMetaDataInt(const FString& Key);
	extern FString AndroidThunkCpp_GetMetaDataString(const FString& Key);

	FString ProxyHost = AndroidThunkCpp_GetMetaDataString(TEXT("unreal.http.proxy.proxyHost"));
	int32 ProxyPort = AndroidThunkCpp_GetMetaDataInt(TEXT("unreal.http.proxy.proxyPort"));

	if (ProxyPort != -1 && !ProxyHost.IsEmpty())
	{
		ProxyAddress = FString::Printf(TEXT("%s:%d"), *ProxyHost, ProxyPort);
	}
#endif

	return ProxyAddress;
}

bool FAndroidPlatformHttp::IsOperatingSystemProxyInformationSupported()
{
	return true;
}

FString FAndroidPlatformHttp::GetConfiguredProxyAddress()
{
	if (TOptional<FString> ConfigProxy = GetProxyAddressFromConfig())
	{
		return ConfigProxy.GetValue();
	}
	if (TOptional<FString> OsProxy = FAndroidPlatformHttp::GetOperatingSystemProxyAddress())
	{
		return OsProxy.GetValue();
	}
	return FString();
}