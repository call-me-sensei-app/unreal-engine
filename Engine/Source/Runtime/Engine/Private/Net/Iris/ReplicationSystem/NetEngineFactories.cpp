// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Net/Iris/ReplicationSystem/NetEngineFactories.h"

#include "Net/Iris/ReplicationSystem/NetActorFactory.h"
#include "Net/Iris/ReplicationSystem/NetSubObjectFactory.h"
#include "Net/Iris/ReplicationSystem/NetRootObjectFactory.h"

#include "Iris/ReplicationSystem/NetObjectFactoryRegistry.h"

namespace UE::Net
{

namespace Private
{
	static bool bAreFactoriesRegistered = false;
}

void InitEngineNetObjectFactories()
{
#if !defined(UE_COMPILE_IRIS) || UE_COMPILE_IRIS
	using namespace UE::Net::Private;

	if (ensure(bAreFactoriesRegistered == false))
	{
		FNetObjectFactoryRegistry::RegisterFactory(UNetActorFactory::StaticClass(), UNetActorFactory::GetFactoryName());
		FNetObjectFactoryRegistry::RegisterFactory(UNetSubObjectFactory::StaticClass(), UNetSubObjectFactory::GetFactoryName());
		FNetObjectFactoryRegistry::RegisterFactory(UNetRootObjectFactory::StaticClass(), UNetRootObjectFactory::GetFactoryName());
		bAreFactoriesRegistered = true;
	}
#endif
}

void ShutdownEngineNetObjectFactories()
{
#if !defined(UE_COMPILE_IRIS) || UE_COMPILE_IRIS
	using namespace UE::Net::Private;

	if (bAreFactoriesRegistered)
	{
		FNetObjectFactoryRegistry::UnregisterFactory(UNetActorFactory::GetFactoryName());
		FNetObjectFactoryRegistry::UnregisterFactory(UNetSubObjectFactory::GetFactoryName());
		FNetObjectFactoryRegistry::UnregisterFactory(UNetRootObjectFactory::GetFactoryName());
		bAreFactoriesRegistered = false;
	}
#endif
}

} // end namespace UE::Net
