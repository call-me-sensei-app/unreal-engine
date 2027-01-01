// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ToolsetRegistry/ToolsetRegistry.h"

#include "Containers/Array.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "Delegates/IDelegateInstance.h"
#if WITH_EDITOR
#include "Editor.h"
#include "Editor/EditorEngine.h"
#endif
#include "Logging/LogVerbosity.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Optional.h"
#include "Misc/Variant.h"
#include "Modules/ModuleManager.h"
#include "Templates/Casts.h"
#include "Templates/SharedPointer.h"
#include "UObject/Class.h"
#include "UObject/Reload.h"
#include "UObject/UObjectGlobals.h"

#include "ToolsetCore/ToolsetProvider.h"
#include "ToolsetRegistry/ColorConverter.h"
#include "ToolsetRegistry/EnumConverter.h"
#include "ToolsetRegistry/FunctionLibraryToolset.h"
#include "ToolsetRegistry/GuidConverter.h"
#include "ToolsetRegistry/Module.h"
#include "ToolsetRegistry/ReferenceConverter.h"
#include "ToolsetRegistry/RotatorConverter.h"
#include "ToolsetRegistry/RunOnMainThread.h"
#include "ToolsetRegistry/SpatialConverter.h"
#include "ToolsetRegistry/ToolsetErrorReporting.h"
#include "ToolsetRegistry/ToolsetRegistryManifest.h"
#include "ToolsetRegistry/ToolsetRegistrySettings.h"
#include "ToolsetRegistry/TransformConverter.h"
#include "ToolsetRegistry/Toolset.h"
#include "ToolsetRegistry/VectorConverter.h"

namespace UE::ToolsetRegistry::Internal
{
	// Editor state adjusted for the duration of a tool call. Ref-counted / per-instance so
	// overlapping in-flight tool calls compose correctly. Acquired in the constructor on the
	// game thread; Release() must be called explicitly on the game thread once the tool
	// completes. This is a shared object with no fixed single owner (it's captured by multiple
	// lambdas to stay alive across an async completion), so its destructor's calling thread is
	// unsynchronized and cannot be relied on to perform the cleanup itself.
	class FEditorStateGuard
	{
	public:
		FEditorStateGuard()
		{
			check(IsInGameThread());

			// Suppress modal popups. Ref-counted so only the first concurrent call saves/sets this
			// and only the last one restores it; GIsRunningUnattendedScript is not thread-safe.
			// Saving rather than hardcoding false on release matters because some other system may
			// have already set it (e.g. -RUNNINGUNATTENDEDSCRIPT, a commandlet) and expects it to
			// still be true once this call is done.
			if (RefCount++ == 0)
			{
				bOriginalUnattendedScriptValue = GIsRunningUnattendedScript;
				GIsRunningUnattendedScript = true;
			}

#if WITH_EDITOR
			// Opt the editor out of "Use Less CPU when in Background" throttling so a backgrounded
			// editor keeps ticking at full rate. Each in-flight tool owns its own delegate entry;
			// with no tools running the list is empty and normal throttling resumes. The user's
			// bThrottleCPUWhenNotForeground setting is untouched.
			if (GEditor)
			{
				ThrottleOptOutHandle = GEditor->ShouldDisableCPUThrottlingDelegates.Add_GetRef(
					UEditorEngine::FShouldDisableCPUThrottling::CreateLambda([]() { return true; }))
					.GetHandle();
			}
#endif
		}

		~FEditorStateGuard()
		{
			checkf(bReleased, TEXT("FEditorStateGuard::Release() was never called."));
		}

		// Must be called exactly once, on the game thread.
		void Release()
		{
			check(IsInGameThread());
			checkf(!bReleased, TEXT("FEditorStateGuard::Release() must only be called once."));
			bReleased = true;

#if WITH_EDITOR
			if (ThrottleOptOutHandle.IsValid() && GEditor)
			{
				const int32 Index = GEditor->ShouldDisableCPUThrottlingDelegates.IndexOfByPredicate(
					[this](const UEditorEngine::FShouldDisableCPUThrottling& Delegate)
					{
						return Delegate.GetHandle() == ThrottleOptOutHandle;
					});
				if (ensure(Index != INDEX_NONE))
				{
					GEditor->ShouldDisableCPUThrottlingDelegates.RemoveAtSwap(Index);
				}
			}
#endif

			if (--RefCount == 0)
			{
				GIsRunningUnattendedScript = bOriginalUnattendedScriptValue;
			}
		}

	private:
#if WITH_EDITOR
		FDelegateHandle ThrottleOptOutHandle;
#endif
		bool bReleased = false;
		static int32 RefCount;
		static bool bOriginalUnattendedScriptValue;
	};

	int32 FEditorStateGuard::RefCount = 0;
	bool FEditorStateGuard::bOriginalUnattendedScriptValue = false;
}

namespace UE::ToolsetRegistry
{
	FToolsetRegistry::FToolsetRegistry()
	{
		if (const UToolsetRegistrySettings* Settings = GetDefault<UToolsetRegistrySettings>())
		{
			BlockedNames = Settings->BlockedNames;
			AllowedNames = Settings->AllowedNames;
		}

		TSharedPtr<FToolsetColorConverter> ColorConverter = MakeShared<FToolsetColorConverter>();
		RegisterConverter(ColorConverter);

		TSharedPtr<FToolsetReferenceConverter> ReferenceConverter = MakeShared<FToolsetReferenceConverter>();
		RegisterConverter(ReferenceConverter, UObject::StaticClass());

		TSharedPtr<FToolsetTransformConverter> TransformConverter = MakeShared<FToolsetTransformConverter>();
		RegisterConverter(TransformConverter);

		TSharedPtr<FToolsetVectorConverter> VectorConverter = MakeShared<FToolsetVectorConverter>();
		RegisterConverter(VectorConverter);

		TSharedPtr<FToolsetRotatorConverter> RotatorConverter = MakeShared<FToolsetRotatorConverter>();
		RegisterConverter(RotatorConverter);

		TSharedPtr<FToolsetGuidConverter> GuidConverter = MakeShared<FToolsetGuidConverter>();
		RegisterConverter(GuidConverter);

		TSharedPtr<FToolsetEnumConverter> EnumConverter = MakeShared<FToolsetEnumConverter>();
		RegisterConverter(EnumConverter);

		OnGatherInstructionsDelegate.AddStatic(&FSpatialConverter::GatherInstructions);

		FCoreDelegates::CleanupUnloadingObjects.AddRaw(this, &FToolsetRegistry::OnCleanupUnloadingObjects);
		FCoreUObjectDelegates::ReloadReinstancingCompleteDelegate.AddRaw(
			this, &FToolsetRegistry::OnReloadReinstancingComplete);
	}

	FToolsetRegistry::~FToolsetRegistry()
	{
		FCoreDelegates::CleanupUnloadingObjects.RemoveAll(this);
		FCoreUObjectDelegates::ReloadReinstancingCompleteDelegate.RemoveAll(this);
		for (const TWeakInterfacePtr<IToolsetPermissionProvider>& Provider : PermissionProviders)
		{
			UnbindPermissionProvider(Provider);
		}
	}

	FToolsetRegistry* FToolsetRegistry::Get()
	{
		// Module-owned for predictable shutdown path. Returns null when the
		// module is not loaded; callers must null-check.
		if (FToolsetRegistryModule* Module =
				FModuleManager::GetModulePtr<FToolsetRegistryModule>(TEXT("ToolsetRegistry")))
		{
			return Module->GetRegistry();
		}
		return nullptr;
	}

	TSharedRef<FToolsetRegistry> FToolsetRegistry::Create()
	{
		TSharedPtr<FToolsetRegistry> Registry = MakeShareable(new FToolsetRegistry());
		return Registry.ToSharedRef();
	}

	TValueOrError<FToolDescriptor, FString> FToolDescriptor::FromString(
		const FString& ToolsetAndToolName, bool LogErrors)
	{
		FToolDescriptor Descriptor;
		if (!ToolsetAndToolName.Split(
			TEXT("."), &Descriptor.ToolsetName, &Descriptor.ToolName,
			ESearchCase::IgnoreCase, ESearchDir::FromEnd) ||
			Descriptor.ToolsetName.IsEmpty() || Descriptor.ToolName.IsEmpty())
		{
			FString Message = FString::Printf(
				TEXT("Invalid tool name format. Expected format: ToolsetName.ToolName, got %s"),
				*ToolsetAndToolName);
			if (LogErrors)
			{
				UE_LOGF(LogToolsetRegistry, Error, "%ls", *Message);
			}
			return MakeError(Message);
		}
		return MakeValue(Descriptor);
	}

	void FToolsetRegistry::ApplyFiltersToAllToolsets()
	{
		for (const auto& [ToolsetName, Toolset] : ToolsetHandlers)
		{
			Toolset->SetNameFilters(BlockedNames, AllowedNames);
		}
		OnToolsetRegistryChanged.Broadcast();
	}

	void FToolsetRegistry::AddBlockedName(const FString& Name)
	{
		if (Name.IsEmpty() || BlockedNames.Contains(Name))
		{
			return;
		}
		BlockedNames.Add(Name);
		ApplyFiltersToAllToolsets();
	}

	void FToolsetRegistry::RemoveBlockedName(const FString& Name)
	{
		if (BlockedNames.Remove(Name) == 0)
		{
			return;
		}
		ApplyFiltersToAllToolsets();
	}

	const TArray<FString>& FToolsetRegistry::GetBlockedNames() const
	{
		return BlockedNames;
	}

	void FToolsetRegistry::AddAllowedName(const FString& Name)
	{
		if (Name.IsEmpty() || AllowedNames.Contains(Name))
		{
			return;
		}
		AllowedNames.Add(Name);
		ApplyFiltersToAllToolsets();
	}

	void FToolsetRegistry::RemoveAllowedName(const FString& Name)
	{
		if (AllowedNames.Remove(Name) == 0)
		{
			return;
		}
		ApplyFiltersToAllToolsets();
	}

	const TArray<FString>& FToolsetRegistry::GetAllowedNames() const
	{
		return AllowedNames;
	}

	void FToolsetRegistry::OnCleanupUnloadingObjects(TArrayView<UObject*> UnloadingObjects)
	{
		TSet<FString, DefaultKeyFuncs<FString>, TInlineSetAllocator<8>> RemovedToolsetNames;
		for (UObject* UnloadingObject : UnloadingObjects)
		{
			const UClass* ToolsetClass = Cast<UClass>(UnloadingObject);
			// Providers share no base, so the interface is the only thing every toolset class has.
			if (ToolsetClass && ToolsetClass->ImplementsInterface(UToolsetProvider::StaticClass()))
			{
				FString ToolsetName = FFunctionLibraryToolset::GetToolsetClassName(ToolsetClass);
				if (ToolsetHandlers.Find(ToolsetName))
				{
					UE_LOGF(LogToolsetRegistry, Display, "Unregistering Toolset %ls because its class is unloading", *ToolsetName);
					ToolsetHandlers.Remove(ToolsetName);
					RemovedToolsetNames.Add(MoveTemp(ToolsetName));
				}
			}
		}

		if (RemovedToolsetNames.IsEmpty())
		{
			return;
		}

		for (TMap<FName, TArray<FString>>::TIterator It = PluginToRegisteredToolsets.CreateIterator(); It; ++It)
		{
			It.Value().RemoveAllSwap([&RemovedToolsetNames](const FString& ToolsetName)
			{
				return RemovedToolsetNames.Contains(ToolsetName);
			});
			if (It.Value().IsEmpty())
			{
				It.RemoveCurrent();
			}
		}

		OnToolsetRegistryChanged.Broadcast();
	}

	void FToolsetRegistry::OnReloadReinstancingComplete()
	{
		if (IReload* Reload = GetActiveReloadInterface())
		{
			ReplaceReinstancedToolsets(Reload->GetReinstancedClasses());
		}
	}

	void FToolsetRegistry::ReplaceReinstancedToolsets(const TMap<UClass*, UClass*>& ReinstancedClasses)
	{
		for (const TPair<UClass*, UClass*>& OldAndNew : ReinstancedClasses)
		{
			// No new class means the layout was unchanged and the class was kept; only its default
			// object was rebuilt, which the toolset rebinds to on its next call.
			UClass* NewClass = OldAndNew.Value;
			if (!NewClass)
			{
				continue;
			}

			// The old class is renamed out of the way, so the replacement carries the name the
			// toolset was registered under.
			const FString ToolsetName = FFunctionLibraryToolset::GetToolsetClassName(NewClass);
			const TSharedPtr<FToolset>* ExistingToolsetHandler = ToolsetHandlers.Find(ToolsetName);
			if (!ExistingToolsetHandler || (*ExistingToolsetHandler)->IsValid())
			{
				continue;
			}

			// Rebuilt rather than repointed: the tool bindings hold the old class's UFunctions, and
			// the tools themselves may have changed.
			TSharedPtr<FFunctionLibraryToolset> Replacement = FFunctionLibraryToolset::CreateForClass(NewClass);
			if (Replacement && RegisterToolset(Replacement))
			{
				UE_LOGF(LogToolsetRegistry, Display,
					"Re-registered Toolset %ls after its class was reinstanced", *ToolsetName);
#if WITH_EDITOR
				Private::ReportIfRuntimeToolset(NewClass);
#endif
			}
			else
			{
				UE_LOGF(LogToolsetRegistry, Warning,
					"Toolset %ls could not be rebuilt after its class was reinstanced and stays "
					"unavailable until it is registered again", *ToolsetName);
			}
		}
	}

	bool FToolsetRegistry::RegisterToolset(TSharedPtr<FToolset> ToolsetHandler)
	{
		if (!ToolsetHandler.IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Toolset must not be null");
			return false;
		}
		if (!ToolsetHandler->IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Cannot register invalid toolset '%ls'", *ToolsetHandler->GetToolsetName());
			return false;
		}

		FString ToolsetName = ToolsetHandler->GetToolsetName();
		TSharedPtr<FToolset>* ExistingToolsetHandler = ToolsetHandlers.Find(ToolsetName);
		if (ExistingToolsetHandler != nullptr)
		{
			if ((*ExistingToolsetHandler)->IsValid())
			{
				UE_LOGF(
					LogToolsetRegistry, Warning, "Toolset '%ls' already registered.",
					*ToolsetName);
				return false;
			}

			ToolsetHandlers.Remove(ToolsetName);
		}
		ToolsetHandlers.Add(MoveTemp(ToolsetName), ToolsetHandler);

		ToolsetHandler->SetNameFilters(BlockedNames, AllowedNames);

		OnToolsetRegistryChanged.Broadcast();
		return true;
	}

	bool FToolsetRegistry::UnregisterToolset(TSharedPtr<FToolset> ToolsetHandler)
	{
		if (!ToolsetHandler.IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Toolset must not be null");
			return false;
		}
		if (ToolsetHandlers.Remove(ToolsetHandler->GetToolsetName()) == 0)
		{
			UE_LOGF(
				LogToolsetRegistry, Warning, "Toolset '%ls' not registered",
				*ToolsetHandler->GetToolsetName());
			return false;
		}
		OnToolsetRegistryChanged.Broadcast();
		return true;
	}

	bool FToolsetRegistry::RegisterToolsetForPlugin(
		FName PluginName, TSharedPtr<FToolset> ToolsetHandler)
	{
		if (!ToolsetHandler.IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Toolset must not be null");
			return false;
		}
		const FString ToolsetName = ToolsetHandler->GetToolsetName();
		if (!RegisterToolset(ToolsetHandler))
		{
			return false;
		}
		PluginToRegisteredToolsets.FindOrAdd(PluginName).Add(ToolsetName);
		return true;
	}

	void FToolsetRegistry::UnregisterToolsetsForPlugin(FName PluginName)
	{
		TArray<FString> ToolsetNames;
		if (!PluginToRegisteredToolsets.RemoveAndCopyValue(PluginName, ToolsetNames))
		{
			return;
		}
		for (const FString& ToolsetName : ToolsetNames)
		{
			if (TSharedPtr<FToolset>* Handler = ToolsetHandlers.Find(ToolsetName))
			{
				UnregisterToolset(*Handler);
			}
		}
	}

	namespace
	{
		FString DescribeToolsetNotFound(const FString& ToolsetName, const TMap<FString, TSharedPtr<FToolset>>& ToolsetHandlers)
		{
			TArray<FString> Names;

			// Matches what Find treats as present, so the toolset just asked for is never suggested back.
			for (const TPair<FString, TSharedPtr<FToolset>>& Pair : ToolsetHandlers)
			{
				if (Pair.Value.IsValid() && Pair.Value->IsValid() && Pair.Value->IsEnabled())
				{
					Names.Add(Pair.Key);
				}
			}

			if (Names.IsEmpty())
			{
				return FString::Printf(TEXT("Toolset '%s' not found"), *ToolsetName);
			}

			// A bare name is an exact suffix of its qualified form, which edit distance ranks below any short name.
			const TArray<FString> Containing = Names.FilterByPredicate([&ToolsetName](const FString& Name)
				{
					return Name.Contains(ToolsetName, ESearchCase::IgnoreCase);
				});

			const Internal::FStringSimilaritySummarizer Summarizer(ToolsetName);
			const FString Closest = Summarizer.Summarize(Containing.IsEmpty() ? Names : Containing, TEXT("list the registered toolsets to see them all"), 3, 3);

			return FString::Printf(TEXT("Toolset '%s' not found. Closest registered toolsets: %s"), *ToolsetName, *Closest);
		}
	}

	TSharedPtr<FToolset> FToolsetRegistry::Find(
		const FString& ToolsetName, bool LogErrors, FString* ErrorMessage)
	{
		TSharedPtr<FToolset>* FoundToolsetHandler = ToolsetHandlers.Find(ToolsetName);
		if (FoundToolsetHandler != nullptr && (*FoundToolsetHandler)->IsValid() && (*FoundToolsetHandler)->IsEnabled())
		{
			return *FoundToolsetHandler;
		}

		if (LogErrors || ErrorMessage)
		{
			FString Message = DescribeToolsetNotFound(ToolsetName, ToolsetHandlers);
			if (LogErrors)
			{
				UE_LOGF(LogToolsetRegistry, Error, "%ls", *Message);
			}
			if (ErrorMessage != nullptr)
			{
				*ErrorMessage = Message;
			}
		}
		return nullptr;
	}

	TFuture<TValueOrError<FString, FString>> FToolsetRegistry::ExecuteTool(
		const FString& ToolsetAndToolName, const FString& JsonInput, FToolCallContext Context)
	{
		// Split the tool name to get the toolset name and the actual tool name.
		TValueOrError<FToolDescriptor, FString> ToolDescriptor =
			FToolDescriptor::FromString(ToolsetAndToolName);
		if (ToolDescriptor.HasError())
		{
			return MakeFulfilledPromise<TValueOrError<FString, FString>>(
				MakeError(ToolDescriptor.StealError())).GetFuture();
		}

		// Execute the tool.
		return ExecuteTool(ToolDescriptor.StealValue(), JsonInput, MoveTemp(Context));
	}

	TFuture<TValueOrError<FString, FString>> FToolsetRegistry::ExecuteTool(
		const FToolDescriptor& ToolDescriptor, const FString& JsonInput, FToolCallContext Context)
	{
		// GIsRunningUnattendedScript is not thread-safe and is only ever mutated below on this
		// assumption; every known caller (HTTP server tool-call handlers, automation tests) already
		// runs on the game thread.
		checkf(IsInGameThread(), TEXT("FToolsetRegistry::ExecuteTool must be called from the game thread."));

		TSharedPtr<FToolset>* FoundToolsetHandler = ToolsetHandlers.Find(ToolDescriptor.ToolsetName);
		if (!FoundToolsetHandler || !(*FoundToolsetHandler)->IsValid())
		{
			FString Message = DescribeToolsetNotFound(ToolDescriptor.ToolsetName, ToolsetHandlers);
			UE_LOGF(LogToolsetRegistry, Error, "%ls", *Message);
			return MakeFulfilledPromise<TValueOrError<FString, FString>>(
				MakeError(Message)).GetFuture();
		}

		// Editor state adjusted for the duration of the call (CPU throttle opt-out, modal
		// suppression); explicitly released on the game thread once the tool completes, even if
		// that happens on another thread. RunOnMainThread runs inline when already on the game thread.
		TSharedRef<Internal::FEditorStateGuard> EditorStateGuard = MakeShared<Internal::FEditorStateGuard>();

		// Execute the tool.
		return (*FoundToolsetHandler)->ExecuteTool(
				ToolDescriptor.ToolName, JsonInput, MoveTemp(Context))
			.Then([EditorStateGuard](TFuture<TValueOrError<FString, FString>> Future)
			{
				// Release() performs the actual game-thread-only mutations explicitly, rather
				// than relying on which thread ends up destroying the last shared reference to
				// EditorStateGuard.
				Internal::RunOnMainThread([EditorStateGuard]() { EditorStateGuard->Release(); });
				return Future.Get();
			});
	}

	void FToolsetRegistry::ForEachToolset(
		TFunctionRef<void(const FString& Name, const FToolset& Toolset)> Callback) const
	{
		// Toolsets still registered at exit can reference objects that the exit purge has freed.
		if (!ensureMsgf(UObjectInitialized(), TEXT("The toolset registry was walked after UObjects were shut down.")))
		{
			return;
		}
		for (const TPair<FString, TSharedPtr<FToolset>>& Pair : ToolsetHandlers)
		{
			if (Pair.Value.IsValid() && Pair.Value->IsValid() && Pair.Value->IsEnabled())
			{
				Callback(Pair.Key, *Pair.Value);
			}
		}
	}

	TArray<FToolsetJsonSchema> FToolsetRegistry::GetToolsetJsonSchemas() const
	{
		if (!ensureMsgf(UObjectInitialized(), TEXT("The toolset registry was walked after UObjects were shut down.")))
		{
			return {};
		}
		TArray<FToolsetJsonSchema> Schemas;
		Schemas.Reserve(ToolsetHandlers.Num());
		for (const TPair<FString, TSharedPtr<FToolset>>& Pair : ToolsetHandlers)
		{
			if (!Pair.Value->IsValid())
			{
				continue;
			}
			// An empty schema means the toolset has nothing to advertise.
			FToolsetJsonSchema Schema = Pair.Value->GetJsonSchema();
			if (!Schema.IsEmpty())
			{
				Schemas.Add(MoveTemp(Schema));
			}
		}
		return Schemas;
	}

	TArray<FString> FToolsetRegistry::GatherInstructions() const
	{
		TArray<FString> Instructions;
		OnGatherInstructionsDelegate.Broadcast(Instructions);
		return Instructions;
	}

	bool FToolsetRegistry::RegisterConverter(TSharedPtr<FToolsetJsonConverter> JsonConverter, const UClass* AcceptedObjectClass)
	{
		verify(JsonConverter.IsValid());
		verify(IndexOfConverter(JsonConverter->GetName()) == INDEX_NONE);
		JsonConverters.Add(FRegisteredConverter{JsonConverter, AcceptedObjectClass});
		return true;
	}

	bool FToolsetRegistry::UnregisterConverter(TSharedPtr<FToolsetJsonConverter> JsonConverter)
	{
		if (!JsonConverter.IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Converter must not be null");
			return false;
		}
		const int32 Index = IndexOfConverter(JsonConverter->GetName());
		if (Index == INDEX_NONE)
		{
			UE_LOGF(
				LogToolsetRegistry, Warning, "Converter '%ls' not registered",
				*JsonConverter->GetName());
			return false;
		}
		JsonConverters.RemoveAt(Index);
		return true;
	}

	int32 FToolsetRegistry::IndexOfConverter(const FString& Name) const
	{
		return JsonConverters.IndexOfByPredicate([&Name](const FRegisteredConverter& Entry) { return Entry.Converter->GetName() == Name; });
	}

	TSharedPtr<FToolsetJsonConverter> FToolsetRegistry::GetConverterForProperty(
		TNotNull<const FProperty*> Property)
	{
		const FRegisteredConverter* Found = nullptr;
		for (const FRegisteredConverter& Candidate : JsonConverters)
		{
			if (!Candidate.Converter->CanConvertProperty(Property))
			{
				continue;
			}
			const UClass* AcceptedClass = Candidate.AcceptedObjectClass.Get();
			const UClass* FoundClass = Found ? Found->AcceptedObjectClass.Get() : nullptr;
			const bool bCloserMatch = AcceptedClass && (!FoundClass || (AcceptedClass != FoundClass && AcceptedClass->IsChildOf(FoundClass)));
			if (!Found || bCloserMatch)
			{
				Found = &Candidate;
			}
		}
		return Found ? Found->Converter : nullptr;
	}

	bool FToolsetRegistry::RegisterToolsetPermissionProvider(const TScriptInterface<IToolsetPermissionProvider>& Provider)
	{
		if (Provider.GetInterface() == nullptr)
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Permission provider is null; not registered");
			return false;
		}

		const bool bCollectedProviders = CleanupGarbageCollectedPermissionProviders();

		const TWeakInterfacePtr<IToolsetPermissionProvider> WeakProvider(Provider);
		const bool bAdded = !PermissionProviders.Contains(WeakProvider);
		if (bAdded)
		{
			PermissionProviders.Add(WeakProvider);
			Provider->OnPermissionsChanged.AddRaw(this, &FToolsetRegistry::ApplyFiltersToAllToolsets);
		}
		else
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Permission provider already registered");
		}

		if (bAdded || bCollectedProviders)
		{
			ApplyFiltersToAllToolsets();
		}
		return bAdded;
	}

	bool FToolsetRegistry::UnregisterToolsetPermissionProvider(const TScriptInterface<IToolsetPermissionProvider>& Provider)
	{
		// Modules unregister from ShutdownModule, after PurgeAllUObjectsOnExit has freed the providers. Same guard as UnregisterToolsetClass.
		if (!UObjectInitialized())
		{
			return false;
		}

		const bool bCollectedProviders = CleanupGarbageCollectedPermissionProviders();

		const bool bRemoved = Provider.GetInterface() != nullptr
			&& PermissionProviders.RemoveSingle(TWeakInterfacePtr<IToolsetPermissionProvider>(Provider)) > 0;
		if (bRemoved)
		{
			Provider->OnPermissionsChanged.RemoveAll(this);
		}
		else
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Permission provider not registered");
		}

		if (bRemoved || bCollectedProviders)
		{
			ApplyFiltersToAllToolsets();
		}
		return bRemoved;
	}

	TArray<TScriptInterface<IToolsetPermissionProvider>> FToolsetRegistry::GetToolsetPermissionProviders() const
	{
		TArray<TScriptInterface<IToolsetPermissionProvider>> Providers;
		Providers.Reserve(PermissionProviders.Num());
		for (const TWeakInterfacePtr<IToolsetPermissionProvider>& Provider : PermissionProviders)
		{
			if (Provider.IsValid())
			{
				Providers.Emplace(Provider.GetObject());
			}
		}
		return Providers;
	}

	bool FToolsetRegistry::CleanupGarbageCollectedPermissionProviders()
	{
		const int32 CollectedCount = PermissionProviders.RemoveAll(
			[this](const TWeakInterfacePtr<IToolsetPermissionProvider>& RegisteredProvider)
			{
				if (RegisteredProvider.IsValid())
				{
					return false;
				}
				UnbindPermissionProvider(RegisteredProvider);
				return true;
			});
		UE_CLOGF(
			CollectedCount > 0, LogToolsetRegistry, Warning,
			"Dropped %d permission provider(s) collected without unregistering; their restrictions no longer apply",
			CollectedCount);
		return CollectedCount > 0;
	}

	void FToolsetRegistry::UnbindPermissionProvider(const TWeakInterfacePtr<IToolsetPermissionProvider>& Provider)
	{
		if (UObjectInitialized())
		{
			UObject* ProviderObject = Provider.GetWeakObjectPtr().Get(/*bEvenIfPendingKill=*/true);
			if (IToolsetPermissionProvider* ProviderInterface = Cast<IToolsetPermissionProvider>(ProviderObject))
			{
				ProviderInterface->OnPermissionsChanged.RemoveAll(this);
			}
		}
	}
}
