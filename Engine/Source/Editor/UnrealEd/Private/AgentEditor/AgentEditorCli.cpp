// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AgentEditor/AgentEditorCli.h"
#include "AgentEditor/AgentEditorHost.h"
#include "AgentEditor/AgentEditorSaveGuard.h"

#include "AssetCompilingManager.h"
#include "BufferVisualizationData.h"
#include "Camera/CameraActor.h"
#include "Components/ActorComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Editor/UnrealEdEngine.h"
#include "Engine/DirectionalLight.h"
#include "Engine/PointLight.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "FileHelpers.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/Actor.h"
#include "Interfaces/IPluginManager.h"
#include "LevelEditor.h"
#include "HAL/CriticalSection.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/RunnableThread.h"
#include "Misc/AgentMode.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/SecureHash.h"
#include "Misc/OutputDevice.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "ScopedTransaction.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "ShaderCompiler.h"
#include "UnrealEdGlobals.h"
#include "UObject/UnrealType.h"

#include <cstdio>
#include <string>

#if PLATFORM_MAC || PLATFORM_UNIX
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#elif PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogAgentEditorCli, Log, All);

namespace UE::AgentEditor
{
	namespace CliHelpers
	{
		static TArray<TSharedPtr<FJsonValue>> MakeVectorArray(const FVector& V)
		{
			TArray<TSharedPtr<FJsonValue>> Arr;
			Arr.Reserve(3);
			Arr.Add(MakeShared<FJsonValueNumber>(V.X));
			Arr.Add(MakeShared<FJsonValueNumber>(V.Y));
			Arr.Add(MakeShared<FJsonValueNumber>(V.Z));
			return Arr;
		}

		static TArray<TSharedPtr<FJsonValue>> MakeRotatorArray(const FRotator& R)
		{
			TArray<TSharedPtr<FJsonValue>> Arr;
			Arr.Reserve(3);
			Arr.Add(MakeShared<FJsonValueNumber>(R.Pitch));
			Arr.Add(MakeShared<FJsonValueNumber>(R.Yaw));
			Arr.Add(MakeShared<FJsonValueNumber>(R.Roll));
			return Arr;
		}

		static constexpr size_t MaxStdinLineBytes = 1024 * 1024; // 1 MiB cap per JSON-RPC line
		static constexpr int32 MaxQueuedLines = 256;
		static constexpr int32 MaxCommandsPerTick = 32;

		/**
		 * Safe FName lookup from untrusted RPC strings: rejects strings >= NAME_SIZE (preventing
		 * checkf crash in Development/Debug builds) and uses FNAME_Find to avoid permanent name-pool growth.
		 */
		static bool TryFindExistingName(const FString& InStr, FName& OutName)
		{
			if (InStr.IsEmpty() || InStr.Len() >= NAME_SIZE)
			{
				OutName = NAME_None;
				return false;
			}
			OutName = FName(*InStr, FNAME_Find);
			return OutName != NAME_None;
		}

		static bool TryResolveKey(const FString& KeyName, FKey& OutKey)
		{
			FName KeyFName;
			if (!TryFindExistingName(KeyName, KeyFName))
			{
				return false;
			}
			OutKey = FKey(KeyFName);
			return OutKey.IsValid();
		}

		static bool TryResolveBufferVisualizationName(const FString& BufferStr, FName& OutBufferName)
		{
			if (!TryFindExistingName(BufferStr, OutBufferName))
			{
				return false;
			}
			const FBufferVisualizationData& Data = GetBufferVisualizationData();
			if (Data.IsInitialized())
			{
				if (OutBufferName != FName(TEXT("Overview"), FNAME_Find) && Data.GetMaterial(OutBufferName) == nullptr)
				{
					return false;
				}
			}
			return true;
		}

		static bool TryParseVector(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field, FVector& OutVec)
		{
			if (!Obj.IsValid())
			{
				return false;
			}
			const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
			if (Obj->TryGetArrayField(Field, Arr) && Arr && Arr->Num() == 3)
			{
				double X = 0.0, Y = 0.0, Z = 0.0;
				if ((*Arr)[0]->TryGetNumber(X) && (*Arr)[1]->TryGetNumber(Y) && (*Arr)[2]->TryGetNumber(Z) &&
					FMath::IsFinite(X) && FMath::IsFinite(Y) && FMath::IsFinite(Z))
				{
					OutVec.X = X;
					OutVec.Y = Y;
					OutVec.Z = Z;
					return true;
				}
				return false;
			}
			const TSharedPtr<FJsonObject>* VecObj = nullptr;
			if (Obj->TryGetObjectField(Field, VecObj) && VecObj && VecObj->IsValid())
			{
				bool bAny = false;
				double Val = 0.0;
				if ((*VecObj)->TryGetNumberField(TEXT("x"), Val) && FMath::IsFinite(Val)) { OutVec.X = Val; bAny = true; }
				if ((*VecObj)->TryGetNumberField(TEXT("y"), Val) && FMath::IsFinite(Val)) { OutVec.Y = Val; bAny = true; }
				if ((*VecObj)->TryGetNumberField(TEXT("z"), Val) && FMath::IsFinite(Val)) { OutVec.Z = Val; bAny = true; }
				return bAny;
			}
			return false;
		}

		static bool TryParseRotator(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field, FRotator& OutRot)
		{
			if (!Obj.IsValid())
			{
				return false;
			}
			const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
			if (Obj->TryGetArrayField(Field, Arr) && Arr && Arr->Num() == 3)
			{
				double Pitch = 0.0, Yaw = 0.0, Roll = 0.0;
				if ((*Arr)[0]->TryGetNumber(Pitch) && (*Arr)[1]->TryGetNumber(Yaw) && (*Arr)[2]->TryGetNumber(Roll) &&
					FMath::IsFinite(Pitch) && FMath::IsFinite(Yaw) && FMath::IsFinite(Roll))
				{
					OutRot.Pitch = Pitch;
					OutRot.Yaw = Yaw;
					OutRot.Roll = Roll;
					return true;
				}
				return false;
			}
			const TSharedPtr<FJsonObject>* RotObj = nullptr;
			if (Obj->TryGetObjectField(Field, RotObj) && RotObj && RotObj->IsValid())
			{
				bool bAny = false;
				double Val = 0.0;
				if ((*RotObj)->TryGetNumberField(TEXT("pitch"), Val) && FMath::IsFinite(Val)) { OutRot.Pitch = Val; bAny = true; }
				if ((*RotObj)->TryGetNumberField(TEXT("yaw"), Val) && FMath::IsFinite(Val)) { OutRot.Yaw = Val; bAny = true; }
				if ((*RotObj)->TryGetNumberField(TEXT("roll"), Val) && FMath::IsFinite(Val)) { OutRot.Roll = Val; bAny = true; }
				return bAny;
			}
			return false;
		}

		static AActor* FindActorByNameOrLabel(UWorld* World, const FString& TargetName)
		{
			if (!World || TargetName.IsEmpty())
			{
				return nullptr;
			}
			AActor* LabelMatch = nullptr;
			for (TActorIterator<AActor> It(World); It; ++It)
			{
				AActor* Actor = *It;
				if (!IsValid(Actor))
				{
					continue;
				}
				if (Actor->GetName().Equals(TargetName, ESearchCase::IgnoreCase))
				{
					return Actor;
				}
#if WITH_EDITOR
				if (!LabelMatch && Actor->GetActorLabel().Equals(TargetName, ESearchCase::IgnoreCase))
				{
					LabelMatch = Actor;
				}
#endif
			}
			return LabelMatch;
		}

		static UClass* ResolveActorClass(const FString& ClassName)
		{
			if (ClassName.IsEmpty() || ClassName.Equals(TEXT("StaticMeshActor"), ESearchCase::IgnoreCase))
			{
				return AStaticMeshActor::StaticClass();
			}
			if (ClassName.Equals(TEXT("PointLight"), ESearchCase::IgnoreCase))
			{
				return APointLight::StaticClass();
			}
			if (ClassName.Equals(TEXT("DirectionalLight"), ESearchCase::IgnoreCase))
			{
				return ADirectionalLight::StaticClass();
			}
			if (ClassName.Equals(TEXT("CameraActor"), ESearchCase::IgnoreCase))
			{
				return ACameraActor::StaticClass();
			}
			if (ClassName.Equals(TEXT("Actor"), ESearchCase::IgnoreCase))
			{
				return AActor::StaticClass();
			}
			if (UClass* Loaded = LoadClass<AActor>(nullptr, *ClassName))
			{
				return Loaded;
			}
			if (!ClassName.StartsWith(TEXT("/")))
			{
				const FString EnginePath = FString::Printf(TEXT("/Script/Engine.%s"), *ClassName);
				if (UClass* Loaded = LoadClass<AActor>(nullptr, *EnginePath))
				{
					return Loaded;
				}
			}
			return nullptr;
		}

		static bool TryParseViewMode(const FString& ModeStr, EViewModeIndex& OutMode)
		{
			const FString Lower = ModeStr.ToLower();
			if (Lower == TEXT("lit")) { OutMode = VMI_Lit; return true; }
			if (Lower == TEXT("unlit")) { OutMode = VMI_Unlit; return true; }
			if (Lower == TEXT("wireframe")) { OutMode = VMI_Wireframe; return true; }
			if (Lower == TEXT("brush_wireframe")) { OutMode = VMI_BrushWireframe; return true; }
			if (Lower == TEXT("detail_lighting")) { OutMode = VMI_Lit_DetailLighting; return true; }
			if (Lower == TEXT("lighting_only")) { OutMode = VMI_LightingOnly; return true; }
			if (Lower == TEXT("shader_complexity")) { OutMode = VMI_ShaderComplexity; return true; }
			if (Lower == TEXT("collision")) { OutMode = VMI_CollisionPawn; return true; }
			if (Lower == TEXT("light_complexity")) { OutMode = VMI_LightComplexity; return true; }
			if (Lower == TEXT("visualize_buffer") || Lower == TEXT("buffer")) { OutMode = VMI_VisualizeBuffer; return true; }
			return false;
		}

		static UObject* ResolveActorOrComponent(AActor* Actor, const FString& ComponentName)
		{
			if (!Actor)
			{
				return nullptr;
			}
			if (ComponentName.IsEmpty())
			{
				return Actor;
			}
			TArray<UActorComponent*> Components;
			Actor->GetComponents(Components);
			for (UActorComponent* Comp : Components)
			{
				if (Comp && Comp->GetName().Equals(ComponentName, ESearchCase::IgnoreCase))
				{
					return Comp;
				}
			}
			for (UActorComponent* Comp : Components)
			{
				if (Comp && Comp->GetClass()->GetName().Equals(ComponentName, ESearchCase::IgnoreCase))
				{
					return Comp;
				}
			}
			return nullptr;
		}

		class FCaptureOutputDevice : public FOutputDevice
		{
		public:
			FString Captured;

			virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override
			{
				if (!Captured.IsEmpty())
				{
					Captured.AppendChar(TEXT('\n'));
				}
				Captured.Append(V);
			}
		};
	}

	// =========================================================================
	// FStdinReaderRunnable
	// =========================================================================

	FAgentEditorCli::FStdinReaderRunnable::FStdinReaderRunnable(FAgentEditorCli& InOwner)
		: Owner(InOwner)
	{
	}

	void FAgentEditorCli::FStdinReaderRunnable::Stop()
	{
		bStopRequested.store(true);
	}

	uint32 FAgentEditorCli::FStdinReaderRunnable::Run()
	{
		std::string Buffer;
		bool bDiscardingOversizedLine = false;
		char Chunk[4096];

		auto ConsumeBytes = [this, &Buffer, &bDiscardingOversizedLine](const char* Data, size_t Len)
		{
			size_t Offset = 0;
			while (Offset < Len)
			{
				const char* NewlinePtr = static_cast<const char*>(std::memchr(Data + Offset, '\n', Len - Offset));
				const size_t SegmentLen = NewlinePtr ? static_cast<size_t>(NewlinePtr - (Data + Offset)) : (Len - Offset);

				if (!bDiscardingOversizedLine)
				{
					if (Buffer.size() + SegmentLen > CliHelpers::MaxStdinLineBytes)
					{
						Buffer.clear();
						bDiscardingOversizedLine = true;
						UE_LOG(LogAgentEditorCli, Warning, TEXT("Discarding stdin JSON-RPC line exceeding %u bytes."),
							static_cast<uint32>(CliHelpers::MaxStdinLineBytes));
					}
					else
					{
						Buffer.append(Data + Offset, SegmentLen);
					}
				}

				if (NewlinePtr)
				{
					if (bDiscardingOversizedLine)
					{
						bDiscardingOversizedLine = false;
					}
					else
					{
						if (!Buffer.empty() && Buffer.back() == '\r')
						{
							Buffer.pop_back();
						}
						if (!Buffer.empty())
						{
							Owner.EnqueueLine(FString(UTF8_TO_TCHAR(Buffer.c_str())));
						}
						Buffer.clear();
					}
					Offset += SegmentLen + 1;
				}
				else
				{
					break;
				}
			}
		};

		while (!bStopRequested.load())
		{
#if PLATFORM_MAC || PLATFORM_UNIX
			struct pollfd Pfd;
			Pfd.fd = STDIN_FILENO;
			Pfd.events = POLLIN | POLLHUP | POLLERR;
			Pfd.revents = 0;

			const int PollRes = ::poll(&Pfd, 1, 50);
			if (PollRes < 0)
			{
				if (errno == EINTR)
				{
					continue;
				}
				break;
			}
			if (PollRes == 0)
			{
				continue;
			}

			if (Pfd.revents & (POLLIN | POLLHUP))
			{
				const ssize_t BytesRead = ::read(STDIN_FILENO, Chunk, sizeof(Chunk));
				if (BytesRead <= 0)
				{
					break;
				}
				ConsumeBytes(Chunk, static_cast<size_t>(BytesRead));
			}
			else if (Pfd.revents & (POLLERR | POLLNVAL))
			{
				break;
			}
#elif PLATFORM_WINDOWS
			HANDLE hStdIn = ::GetStdHandle(STD_INPUT_HANDLE);
			if (hStdIn == INVALID_HANDLE_VALUE || hStdIn == nullptr)
			{
				break;
			}
			const DWORD FileType = ::GetFileType(hStdIn);
			if (FileType == FILE_TYPE_PIPE)
			{
				DWORD BytesAvail = 0;
				if (!::PeekNamedPipe(hStdIn, nullptr, 0, nullptr, &BytesAvail, nullptr))
				{
					break; // Pipe closed / broken
				}
				if (BytesAvail == 0)
				{
					::Sleep(50);
					continue;
				}
				const DWORD ToRead = FMath::Min<DWORD>(BytesAvail, sizeof(Chunk));
				DWORD BytesRead = 0;
				if (!::ReadFile(hStdIn, Chunk, ToRead, &BytesRead, nullptr) || BytesRead == 0)
				{
					break;
				}
				ConsumeBytes(Chunk, static_cast<size_t>(BytesRead));
			}
			else if (FileType == FILE_TYPE_CHAR)
			{
				const DWORD WaitRes = ::WaitForSingleObject(hStdIn, 50);
				if (WaitRes == WAIT_TIMEOUT)
				{
					continue;
				}
				if (WaitRes != WAIT_OBJECT_0)
				{
					break;
				}
				DWORD BytesRead = 0;
				if (!::ReadFile(hStdIn, Chunk, sizeof(Chunk), &BytesRead, nullptr) || BytesRead == 0)
				{
					break;
				}
				ConsumeBytes(Chunk, static_cast<size_t>(BytesRead));
			}
			else
			{
				DWORD BytesRead = 0;
				if (!::ReadFile(hStdIn, Chunk, sizeof(Chunk), &BytesRead, nullptr) || BytesRead == 0)
				{
					break;
				}
				ConsumeBytes(Chunk, static_cast<size_t>(BytesRead));
			}
#else
			if (std::fgets(Chunk, sizeof(Chunk), stdin) == nullptr)
			{
				break;
			}
			ConsumeBytes(Chunk, std::strlen(Chunk));
#endif
		}

		// Flush any final line without trailing newline.
		if (!bDiscardingOversizedLine && !Buffer.empty())
		{
			if (Buffer.back() == '\r')
			{
				Buffer.pop_back();
			}
			if (!Buffer.empty())
			{
				Owner.EnqueueLine(FString(UTF8_TO_TCHAR(Buffer.c_str())));
			}
		}

		Owner.OnStdinEof();
		return 0;
	}

	// =========================================================================
	// FAgentEditorCli
	// =========================================================================

	FAgentEditorCli::FAgentEditorCli(FAgentEditorHost& InHost)
		: Host(InHost)
	{
	}

	FAgentEditorCli::~FAgentEditorCli()
	{
		Stop();
	}

	void FAgentEditorCli::Start(const FString& InScriptPath)
	{
		if (bStarted)
		{
			return;
		}

		FParse::Value(FCommandLine::Get(), TEXT("AgentEditorOut="), OutputFilePath);
		FParse::Value(FCommandLine::Get(), TEXT("AgentEditorResponsePrefix="), ResponsePrefix);
		FParse::Value(FCommandLine::Get(), TEXT("AgentEditorConfineCaptureDir="), ConfinedCaptureDir);
		if (!ConfinedCaptureDir.IsEmpty())
		{
			ConfinedCaptureDir = FPaths::ConvertRelativePathToFull(ConfinedCaptureDir);
			FPaths::CollapseRelativeDirectories(ConfinedCaptureDir);
			FPaths::NormalizeDirectoryName(ConfinedCaptureDir);
		}
		bExecDisabled = FParse::Param(FCommandLine::Get(), TEXT("AgentEditorDisableExec"));
		bQuitOnEof = FParse::Param(FCommandLine::Get(), TEXT("AgentEditorQuitOnEof"));

		// Load script BEFORE truncating OutputFilePath (and reject identical input/output paths).
		TArray<FString> ScriptLines;
		FString ResolvedScript;
		bool bScriptReadFailed = false;
		if (!InScriptPath.IsEmpty())
		{
			bScriptMode = true;
			ResolvedScript = FPaths::ConvertRelativePathToFull(InScriptPath);
			FPaths::CollapseRelativeDirectories(ResolvedScript);
			if (!OutputFilePath.IsEmpty())
			{
				FString ResolvedOut = FPaths::ConvertRelativePathToFull(OutputFilePath);
				FPaths::CollapseRelativeDirectories(ResolvedOut);
				if (ResolvedScript == ResolvedOut)
				{
					UE_LOG(LogAgentEditorCli, Error, TEXT("-AgentEditorScript and -AgentEditorOut point to the same file: %s"), *ResolvedScript);
					bScriptReadFailed = true;
					OutputFilePath.Empty();
				}
			}
			if (!bScriptReadFailed && !FFileHelper::LoadFileToStringArray(ScriptLines, *ResolvedScript))
			{
				UE_LOG(LogAgentEditorCli, Error, TEXT("Failed to read -AgentEditorScript file: %s"), *ResolvedScript);
				bScriptReadFailed = true;
			}
		}

		if (!OutputFilePath.IsEmpty())
		{
			OutputFilePath = FPaths::ConvertRelativePathToFull(OutputFilePath);
			FPaths::CollapseRelativeDirectories(OutputFilePath);
			IFileManager::Get().MakeDirectory(*FPaths::GetPath(OutputFilePath), true);
			FFileHelper::SaveStringToFile(TEXT(""), *OutputFilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		}

		bStarted = true;
		EmitReadyNotification();

		if (bScriptMode)
		{
			if (bScriptReadFailed)
			{
				bScriptHadError = true;
				bInputEof.store(true);
				FPlatformMisc::RequestExitWithStatus(false, 1, TEXT("AgentEditor CLI script read failure"));
				return;
			}
			for (FString& Line : ScriptLines)
			{
				Line.TrimStartAndEndInline();
				if (!Line.IsEmpty() && !Line.StartsWith(TEXT("#")) && !Line.StartsWith(TEXT("//")))
				{
					EnqueueLine(MoveTemp(Line));
				}
			}
			bInputEof.store(true);
		}
		else
		{
			ReaderRunnable = MakeUnique<FStdinReaderRunnable>(*this);
			ReaderThread = FRunnableThread::Create(ReaderRunnable.Get(), TEXT("AgentEditorCliStdin"), 0, TPri_Normal);
			if (!ReaderThread)
			{
				UE_LOG(LogAgentEditorCli, Error, TEXT("Failed to create AgentEditorCliStdin reader thread."));
				ReaderRunnable.Reset();
				FPlatformMisc::RequestExitWithStatus(false, 1, TEXT("AgentEditor CLI reader thread creation failed"));
			}
		}
	}

	void FAgentEditorCli::Stop()
	{
		if (!bStarted)
		{
			return;
		}
		bStarted = false;

		if (ReaderRunnable)
		{
			ReaderRunnable->Stop();
		}
		if (ReaderThread)
		{
			ReaderThread->WaitForCompletion();
			delete ReaderThread;
			ReaderThread = nullptr;
		}
		ReaderRunnable.Reset();
		ActivePendingCommand.Reset();
	}

	void FAgentEditorCli::EnqueueLine(FString&& Line)
	{
		if (QueuedLineCount.load() >= CliHelpers::MaxQueuedLines)
		{
			UE_LOG(LogAgentEditorCli, Warning, TEXT("AgentEditor CLI input queue full (%d lines); dropping line."), CliHelpers::MaxQueuedLines);
			return;
		}
		QueuedLineCount.fetch_add(1);
		PendingLines.Enqueue(MoveTemp(Line));
	}

	void FAgentEditorCli::OnStdinEof()
	{
		bInputEof.store(true);
	}

	void FAgentEditorCli::Tick(float DeltaTime)
	{
		if (!bStarted)
		{
			return;
		}

		if (ActivePendingCommand.IsSet())
		{
			TickPendingCommand();
			return;
		}

		FString NextLine;
		int32 ProcessedThisTick = 0;
		while (!ActivePendingCommand.IsSet() && !IsEngineExitRequested() &&
			ProcessedThisTick < CliHelpers::MaxCommandsPerTick && PendingLines.Dequeue(NextLine))
		{
			QueuedLineCount.fetch_sub(1);
			ProcessLine(NextLine);
			++ProcessedThisTick;
		}

		if (!ActivePendingCommand.IsSet() && bInputEof.load() && PendingLines.IsEmpty() && (bQuitOnEof || bScriptMode))
		{
			if (!IsEngineExitRequested())
			{
				if (bScriptMode && bScriptHadError)
				{
					FPlatformMisc::RequestExitWithStatus(false, 1, TEXT("AgentEditor CLI script completed with errors"));
				}
				else
				{
					RequestEngineExit(TEXT("AgentEditor CLI input EOF"));
				}
			}
		}
	}

	static int32 CompilePassesFromParams(const FJsonObject& Params)
	{
		bool bWaitForShaders = true;
		Params.TryGetBoolField(TEXT("wait_for_shaders"), bWaitForShaders);
		return bWaitForShaders ? 8 : 0;
	}

	static bool FinishPendingCompilation()
	{
		const bool bCompilingShaders = GShaderCompilingManager && GShaderCompilingManager->IsCompiling();
		if (!bCompilingShaders && FAssetCompilingManager::Get().GetNumRemainingAssets() == 0)
		{
			return false;
		}
		FAssetCompilingManager::Get().FinishAllCompilation();
		if (GShaderCompilingManager)
		{
			GShaderCompilingManager->FinishAllCompilation();
		}
		return true;
	}

	void FAgentEditorCli::ProcessLine(const FString& Line)
	{
		TSharedPtr<FJsonObject> RequestObj;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Line);
		if (!FJsonSerializer::Deserialize(Reader, RequestObj) || !RequestObj.IsValid())
		{
			SendError(nullptr, /*bHasId=*/true, -32700, FString::Printf(TEXT("Invalid JSON: %s"), *Line.Left(120)));
			return;
		}

		const bool bHasId = RequestObj->HasField(TEXT("id"));
		TSharedPtr<FJsonValue> Id = bHasId ? RequestObj->TryGetField(TEXT("id")) : nullptr;
		FString Method;
		if (!RequestObj->TryGetStringField(TEXT("method"), Method) || Method.IsEmpty())
		{
			SendError(Id, bHasId, -32600, TEXT("Missing required string field 'method'"));
			return;
		}

		// Optional client deadline check: reject queued commands that already timed out in the gateway.
		double DeadlineUnix = 0.0;
		RequestObj->TryGetNumberField(TEXT("deadline_unix"), DeadlineUnix);
		auto GetSecondsLeft = [DeadlineUnix]()
		{
			const FDateTime Now = FDateTime::UtcNow();
			return DeadlineUnix > 0.0 ? DeadlineUnix - static_cast<double>(Now.ToUnixTimestamp()) - Now.GetMillisecond() * 0.001 : MAX_dbl;
		};
		if (GetSecondsLeft() < 0.0)
		{
			SendError(Id, bHasId, -32022, TEXT("Request deadline expired before dispatch"));
			return;
		}

		TSharedPtr<FJsonObject> Params;
		const TSharedPtr<FJsonObject>* ParamsPtr = nullptr;
		if (RequestObj->TryGetObjectField(TEXT("params"), ParamsPtr) && ParamsPtr && ParamsPtr->IsValid())
		{
			Params = *ParamsPtr;
		}
		else
		{
			Params = MakeShared<FJsonObject>();
		}

		if (Method != TEXT("ping") && Method != TEXT("status"))
		{
			if (!Host.NotifyActivity(GetSecondsLeft()) || GetSecondsLeft() < 0.0)
			{
				SendError(Id, bHasId, -32022, TEXT("Request deadline expired while waiting for a GPU slot"));
				return;
			}
		}

		DispatchCommand(Id, bHasId, Method, Params);
	}

	UWorld* FAgentEditorCli::GetActiveWorld() const
	{
		if (!GEditor)
		{
			return nullptr;
		}
		if (GEditor->PlayWorld)
		{
			return GEditor->PlayWorld;
		}
		return GEditor->GetEditorWorldContext().World();
	}

	TSharedRef<FJsonObject> FAgentEditorCli::BuildStatusObject() const
	{
		TSharedRef<FJsonObject> Status = MakeShared<FJsonObject>();
		Status->SetStringField(TEXT("project"), FApp::HasProjectName() ? FApp::GetProjectName() : TEXT(""));

		UWorld* ActiveWorld = GetActiveWorld();
		Status->SetStringField(TEXT("map"), ActiveWorld ? ActiveWorld->GetOutermost()->GetName() : TEXT(""));
		Status->SetStringField(TEXT("world"), ActiveWorld ? ActiveWorld->GetName() : TEXT(""));

		const TCHAR* ModeStr = TEXT("edit");
		if (Host.IsInSIE())
		{
			ModeStr = TEXT("sie");
		}
		else if (Host.IsInPIE())
		{
			ModeStr = TEXT("pie");
		}
		Status->SetStringField(TEXT("mode"), ModeStr);
		Status->SetBoolField(TEXT("realtime"), Host.IsRealtime());

		FIntPoint VpSize = Host.GetDesiredResolution();
		if (FViewport* ActiveVp = Host.GetActiveViewport())
		{
			const FIntPoint LiveSize = ActiveVp->GetSizeXY();
			if (LiveSize.X > 0 && LiveSize.Y > 0)
			{
				VpSize = LiveSize;
			}
		}
		TArray<TSharedPtr<FJsonValue>> SizeArr;
		SizeArr.Add(MakeShared<FJsonValueNumber>(VpSize.X));
		SizeArr.Add(MakeShared<FJsonValueNumber>(VpSize.Y));
		Status->SetArrayField(TEXT("viewport_size"), SizeArr);

		FLevelEditorModule* LevelEditorModule = FModuleManager::Get().GetModulePtr<FLevelEditorModule>(TEXT("LevelEditor"));
		const bool bLevelEditorUiActive = LevelEditorModule && LevelEditorModule->GetLevelEditorInstance().IsValid();
		const int32 TopLevelWindows = FSlateApplication::IsInitialized() ? FSlateApplication::Get().GetTopLevelWindows().Num() : 0;

		Status->SetBoolField(TEXT("level_editor_ui_active"), bLevelEditorUiActive);
		Status->SetNumberField(TEXT("top_level_windows"), TopLevelWindows);
		Status->SetNumberField(TEXT("enabled_plugins"), IPluginManager::Get().GetEnabledPlugins().Num());
		Status->SetNumberField(TEXT("desired_max_tick_rate"), Host.GetDesiredMaxTickRate());
		Status->SetBoolField(TEXT("level_editor_module_loaded"), LevelEditorModule != nullptr);
		Status->SetBoolField(TEXT("property_editor_module_loaded"), FModuleManager::Get().IsModuleLoaded(TEXT("PropertyEditor")));
		Status->SetBoolField(TEXT("status_bar_module_loaded"), FModuleManager::Get().IsModuleLoaded(TEXT("StatusBar")));
		Status->SetBoolField(TEXT("content_browser_module_loaded"), FModuleManager::Get().IsModuleLoaded(TEXT("ContentBrowser")));
		Status->SetBoolField(TEXT("render_offscreen"), FSlateApplication::IsInitialized() && FSlateApplication::Get().IsRenderingOffScreen());

		const bool bMcpLoaded = FModuleManager::Get().IsModuleLoaded(TEXT("ModelContextProtocol"));
		uint32 McpPort = 0;
		FParse::Value(FCommandLine::Get(), TEXT("ModelContextProtocolPort="), McpPort);
		Status->SetBoolField(TEXT("mcp_module_loaded"), bMcpLoaded);
		Status->SetNumberField(TEXT("mcp_port"), static_cast<double>(McpPort));
		Status->SetBoolField(TEXT("streaming_active"), UE::AgentMode::IsStreamingActive());
		Status->SetNumberField(TEXT("streaming_peers"), UE::AgentMode::GetStreamingPeerCount());
		Status->SetBoolField(TEXT("low_mem"), Host.IsLowMemEnabled());
		Status->SetBoolField(TEXT("low_quality"), Host.IsLowQualityEnabled());
		Status->SetBoolField(TEXT("gpu_memory_released"), Host.IsGPUMemoryReleased());
		Status->SetBoolField(TEXT("compiling"), Host.IsCompilingAssetsOrShaders());

		Status->SetNumberField(TEXT("pid"), static_cast<double>(FPlatformProcess::GetCurrentProcessId()));
		Status->SetNumberField(TEXT("uptime_sec"), FPlatformTime::Seconds() - GStartTime);

		const FPlatformMemoryStats MemStats = FPlatformMemory::GetStats();
		Status->SetNumberField(TEXT("memory_mb"), static_cast<double>(MemStats.UsedPhysical) / (1024.0 * 1024.0));
		Status->SetNumberField(TEXT("peak_memory_mb"), static_cast<double>(MemStats.PeakUsedPhysical) / (1024.0 * 1024.0));
		return Status;
	}

	void FAgentEditorCli::DispatchCommand(const TSharedPtr<FJsonValue>& Id, bool bHasId, const FString& Method, const TSharedPtr<FJsonObject>& Params)
	{
		if (Method == TEXT("ping"))
		{
			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("pong"), true);
			Res->SetNumberField(TEXT("uptime_sec"), FPlatformTime::Seconds() - GStartTime);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("status"))
		{
			SendResult(Id, bHasId, BuildStatusObject());
			return;
		}

		if (Method == TEXT("list_plugins"))
		{
			TArray<FString> EnabledNames;
			for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetEnabledPlugins())
			{
				EnabledNames.Add(Plugin->GetName());
			}
			EnabledNames.Sort();

			TArray<TSharedPtr<FJsonValue>> PluginValues;
			PluginValues.Reserve(EnabledNames.Num());
			for (const FString& Name : EnabledNames)
			{
				PluginValues.Add(MakeShared<FJsonValueString>(Name));
			}

			static const TCHAR* PresetNames[] = {
				TEXT("minimal"), TEXT("static"), TEXT("mcp"), TEXT("full-mcp"),
				TEXT("vfx"), TEXT("audio"), TEXT("python"), TEXT("import"),
				TEXT("sequencer"), TEXT("pcg"), TEXT("streaming"), TEXT("modeling"),
				TEXT("cloth"), TEXT("gameplay-abilities"), TEXT("water")
			};
			TArray<TSharedPtr<FJsonValue>> PresetValues;
			for (const TCHAR* Preset : PresetNames)
			{
				PresetValues.Add(MakeShared<FJsonValueString>(Preset));
			}

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetNumberField(TEXT("count"), EnabledNames.Num());
			Res->SetArrayField(TEXT("plugins"), PluginValues);
			Res->SetArrayField(TEXT("available_presets"), PresetValues);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("get_camera"))
		{
			TSharedPtr<FAgentEditorViewportClient> Client = Host.GetViewportClient();
			if (!Client.IsValid())
			{
				SendError(Id, bHasId, -32001, TEXT("Viewport client not available"));
				return;
			}
			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetArrayField(TEXT("location"), CliHelpers::MakeVectorArray(Client->GetViewLocation()));
			Res->SetArrayField(TEXT("rotation"), CliHelpers::MakeRotatorArray(Client->GetViewRotation()));
			Res->SetNumberField(TEXT("fov"), Client->ViewFOV);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("set_camera"))
		{
			TSharedPtr<FAgentEditorViewportClient> Client = Host.GetViewportClient();
			if (!Client.IsValid())
			{
				SendError(Id, bHasId, -32001, TEXT("Viewport client not available"));
				return;
			}
			FVector Location = Client->GetViewLocation();
			FRotator Rotation = Client->GetViewRotation();
			if (CliHelpers::TryParseVector(Params, TEXT("location"), Location))
			{
				Client->SetViewLocation(Location);
			}
			if (CliHelpers::TryParseRotator(Params, TEXT("rotation"), Rotation))
			{
				Client->SetViewRotation(Rotation);
			}
			double Fov = 0.0;
			if (Params->TryGetNumberField(TEXT("fov"), Fov) && FMath::IsFinite(Fov) && Fov > 5.0 && Fov < 175.0)
			{
				Client->ViewFOV = static_cast<float>(Fov);
				Client->FOVAngle = static_cast<float>(Fov);
			}
			Client->RequestSettleFrames(2);

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetArrayField(TEXT("location"), CliHelpers::MakeVectorArray(Client->GetViewLocation()));
			Res->SetArrayField(TEXT("rotation"), CliHelpers::MakeRotatorArray(Client->GetViewRotation()));
			Res->SetNumberField(TEXT("fov"), Client->ViewFOV);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("set_view_mode"))
		{
			TSharedPtr<FAgentEditorViewportClient> Client = Host.GetViewportClient();
			if (!Client.IsValid())
			{
				SendError(Id, bHasId, -32001, TEXT("Viewport client not available"));
				return;
			}
			FString ModeStr;
			if (Params->TryGetStringField(TEXT("mode"), ModeStr) && !ModeStr.IsEmpty())
			{
				EViewModeIndex ModeIndex = VMI_Lit;
				if (!CliHelpers::TryParseViewMode(ModeStr, ModeIndex))
				{
					SendError(Id, bHasId, -32602, FString::Printf(TEXT("Unknown view mode: %s"), *ModeStr.Left(64)));
					return;
				}
				Client->SetViewMode(ModeIndex);
			}
			FString BufferStr;
			if (Params->TryGetStringField(TEXT("buffer"), BufferStr) && !BufferStr.IsEmpty())
			{
				FName BufferName;
				if (!CliHelpers::TryResolveBufferVisualizationName(BufferStr, BufferName))
				{
					SendError(Id, bHasId, -32602, FString::Printf(TEXT("Unknown or invalid buffer visualization mode: %s"), *BufferStr.Left(64)));
					return;
				}
				Client->ChangeBufferVisualizationMode(BufferName);
				Client->SetViewMode(VMI_VisualizeBuffer);
			}
			bool bGameView = false;
			if (Params->TryGetBoolField(TEXT("game_view"), bGameView))
			{
				Client->SetGameView(bGameView);
			}
			bool bGrid = false;
			if (Params->TryGetBoolField(TEXT("grid"), bGrid))
			{
				Client->SetGridEnabled(bGrid);
			}
			Client->RequestSettleFrames(2);

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("ok"), true);
			Res->SetBoolField(TEXT("game_view"), Client->IsInGameView());
			Res->SetBoolField(TEXT("grid"), Client->IsGridEnabled());
			Res->SetStringField(TEXT("buffer"), Client->CurrentBufferVisualizationMode.ToString());
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("set_realtime"))
		{
			bool bEnabled = false;
			if (!Params->TryGetBoolField(TEXT("enabled"), bEnabled))
			{
				SendError(Id, bHasId, -32602, TEXT("Missing boolean field 'enabled'"));
				return;
			}
			Host.SetRealtime(bEnabled);
			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("realtime"), Host.IsRealtime());
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("load_map"))
		{
			FString MapPath;
			if (!Params->TryGetStringField(TEXT("path"), MapPath) || MapPath.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing string field 'path'"));
				return;
			}
			if (Host.IsInPIE())
			{
				SendError(Id, bHasId, -32002, TEXT("Cannot load_map while PIE is active; call stop_pie first"));
				return;
			}

			FString FileToLoad = MapPath;
			if (FPackageName::IsValidLongPackageName(MapPath))
			{
				FString ResolvedFilename;
				if (FPackageName::TryConvertLongPackageNameToFilename(MapPath, ResolvedFilename, FPackageName::GetMapPackageExtension()))
				{
					FileToLoad = ResolvedFilename;
				}
			}

			const bool bLoaded = FEditorFileUtils::LoadMap(FileToLoad, /*LoadAsTemplate=*/false, /*bShowProgress=*/false);
			if (!bLoaded)
			{
				SendError(Id, bHasId, -32003, FString::Printf(TEXT("Failed to load map: %s"), *MapPath));
				return;
			}

			if (Host.ShouldTrimMemoryOnTransition())
			{
				double BeforeMB = 0.0;
				double AfterMB = 0.0;
				// LoadMap already ran GC; trim allocator caches without a redundant GC.
				Host.TrimMemory(/*bFlushRendering=*/false, BeforeMB, AfterMB, /*bCollectGarbage=*/false);
			}
			Host.RequestRedraw(true, 3);
			UWorld* LoadedWorld = GetActiveWorld();
			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("loaded"), true);
			Res->SetStringField(TEXT("map"), LoadedWorld ? LoadedWorld->GetOutermost()->GetName() : MapPath);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("save_map"))
		{
			if (Host.IsInPIE())
			{
				SendError(Id, bHasId, -32002, TEXT("Cannot save_map while PIE is active"));
				return;
			}
			UWorld* World = GetActiveWorld();
			if (!World || !World->PersistentLevel)
			{
				SendError(Id, bHasId, -32001, TEXT("No active editor world to save"));
				return;
			}

			FString ExplicitPath;
			Params->TryGetStringField(TEXT("path"), ExplicitPath);
			const FString CurrentPkgName = World->GetOutermost()->GetName();
			ConsumeSaveConflict();
			const bool bIsUntitled = CurrentPkgName.StartsWith(TEXT("/Temp/")) || !FPackageName::DoesPackageExist(CurrentPkgName);

			FSystemWideCriticalSection SaveLock(TEXT("AgentEditorSave-") + FMD5::HashAnsiString(*FPaths::ConvertRelativePathToFull(FPaths::ProjectDir())), FTimespan::FromSeconds(30));
			if (!SaveLock.IsValid())
			{
				SendError(Id, bHasId, -32010, TEXT("Not saved: another editor has been saving this project for 30 seconds"));
				return;
			}

			bool bSaved = false;
			FString SavedFilename;
			if (!ExplicitPath.IsEmpty())
			{
				if (!FPackageName::IsValidLongPackageName(ExplicitPath))
				{
					SendError(Id, bHasId, -32602, FString::Printf(TEXT("Invalid long package path for save_map: %s"), *ExplicitPath.Left(128)));
					return;
				}
				FString TargetFilename;
				if (!FPackageName::TryConvertLongPackageNameToFilename(ExplicitPath, TargetFilename, FPackageName::GetMapPackageExtension()))
				{
					SendError(Id, bHasId, -32602, FString::Printf(TEXT("Could not convert package path to filename: %s"), *ExplicitPath.Left(128)));
					return;
				}
				bSaved = CanSaveLevel(*World->PersistentLevel, ExplicitPath) && FEditorFileUtils::SaveLevel(World->PersistentLevel, TargetFilename, &SavedFilename);
			}
			else if (bIsUntitled)
			{
				// Never trigger blocking OpenSaveAsDialog in -AgentEditor mode.
				SendError(Id, bHasId, -32009, TEXT("Cannot save untitled map without an explicit 'path' (e.g. '/Game/Maps/MyMap')"));
				return;
			}
			else
			{
				ULevel* Level = World->GetCurrentLevel();
				auto NeedsSave = [](const UPackage* Package) { return Package->IsDirty() || Package->HasAnyPackageFlags(PKG_NewlyCreated); };
				auto ExternalNeedsSave = [&NeedsSave](UPackage* Package) { return NeedsSave(Package) || UPackage::IsEmptyPackage(Package); };
				const bool bNeedsSave = NeedsSave(Level->GetPackage()) || Level->GetLoadedExternalObjectPackages().ContainsByPredicate(ExternalNeedsSave);
				bSaved = !bNeedsSave || (CanSaveLevel(*Level, Level->GetPackage()->GetName()) && FEditorFileUtils::SaveLevel(Level));
				SavedFilename = Level->GetPackage()->GetName();
			}

			if (!bSaved)
			{
				const FString Conflict = ConsumeSaveConflict();
				SendError(Id, bHasId, -32010, Conflict.IsEmpty() ? FString::Printf(TEXT("Could not save %s, see the log"), *CurrentPkgName) : Conflict);
				return;
			}

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("saved"), bSaved);
			Res->SetStringField(TEXT("map"), SavedFilename.IsEmpty() ? CurrentPkgName : SavedFilename);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("list_actors"))
		{
			UWorld* World = GetActiveWorld();
			if (!World)
			{
				SendError(Id, bHasId, -32001, TEXT("No active world"));
				return;
			}

			FString ClassFilter;
			Params->TryGetStringField(TEXT("class"), ClassFilter);
			FString NameFilter;
			Params->TryGetStringField(TEXT("filter"), NameFilter);
			int32 Limit = 200;
			Params->TryGetNumberField(TEXT("limit"), Limit);
			Limit = FMath::Clamp(Limit, 1, 5000);

			TArray<TSharedPtr<FJsonValue>> ActorsJson;
			int32 TotalMatching = 0;
			for (TActorIterator<AActor> It(World); It; ++It)
			{
				AActor* Actor = *It;
				if (!IsValid(Actor))
				{
					continue;
				}
				const FString ActorClassName = Actor->GetClass()->GetName();
				if (!ClassFilter.IsEmpty() && !ActorClassName.Contains(ClassFilter, ESearchCase::IgnoreCase))
				{
					continue;
				}
				const FString ActorName = Actor->GetName();
#if WITH_EDITOR
				const FString ActorLabel = Actor->GetActorLabel();
#else
				const FString ActorLabel = ActorName;
#endif
				if (!NameFilter.IsEmpty()
					&& !ActorName.Contains(NameFilter, ESearchCase::IgnoreCase)
					&& !ActorLabel.Contains(NameFilter, ESearchCase::IgnoreCase))
				{
					continue;
				}

				++TotalMatching;
				if (ActorsJson.Num() < Limit)
				{
					TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
					Entry->SetStringField(TEXT("name"), ActorName);
					Entry->SetStringField(TEXT("label"), ActorLabel);
					Entry->SetStringField(TEXT("class"), ActorClassName);
					Entry->SetArrayField(TEXT("location"), CliHelpers::MakeVectorArray(Actor->GetActorLocation()));
					Entry->SetArrayField(TEXT("rotation"), CliHelpers::MakeRotatorArray(Actor->GetActorRotation()));
					Entry->SetArrayField(TEXT("scale"), CliHelpers::MakeVectorArray(Actor->GetActorScale3D()));
					ActorsJson.Add(MakeShared<FJsonValueObject>(Entry));
				}
			}

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetStringField(TEXT("world"), World->GetName());
			Res->SetNumberField(TEXT("total"), TotalMatching);
			Res->SetArrayField(TEXT("actors"), ActorsJson);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("spawn_actor"))
		{
			UWorld* World = GetActiveWorld();
			if (!World)
			{
				SendError(Id, bHasId, -32001, TEXT("No active world"));
				return;
			}

			FString ClassStr;
			Params->TryGetStringField(TEXT("class"), ClassStr);
			UClass* ActorClass = CliHelpers::ResolveActorClass(ClassStr);
			if (!ActorClass)
			{
				SendError(Id, bHasId, -32602, FString::Printf(TEXT("Could not resolve actor class: %s"), *ClassStr.Left(128)));
				return;
			}

			// Validate optional mesh asset BEFORE spawning so invalid paths never leave an empty actor behind.
			FString MeshPath;
			UStaticMesh* LoadedMesh = nullptr;
			if (Params->TryGetStringField(TEXT("mesh"), MeshPath) && !MeshPath.IsEmpty())
			{
				if (!ActorClass->IsChildOf(AStaticMeshActor::StaticClass()))
				{
					SendError(Id, bHasId, -32602, FString::Printf(TEXT("'mesh' parameter requires StaticMeshActor (got %s)"), *ActorClass->GetName()));
					return;
				}
				LoadedMesh = LoadObject<UStaticMesh>(nullptr, *MeshPath);
				if (!LoadedMesh)
				{
					SendError(Id, bHasId, -32004, FString::Printf(TEXT("Failed to load StaticMesh asset: %s"), *MeshPath.Left(256)));
					return;
				}
			}

			FVector Location = FVector::ZeroVector;
			FRotator Rotation = FRotator::ZeroRotator;
			FVector Scale = FVector::OneVector;
			CliHelpers::TryParseVector(Params, TEXT("location"), Location);
			CliHelpers::TryParseRotator(Params, TEXT("rotation"), Rotation);
			CliHelpers::TryParseVector(Params, TEXT("scale"), Scale);

			TOptional<FScopedTransaction> Transaction;
			if (World->WorldType == EWorldType::Editor)
			{
				Transaction.Emplace(NSLOCTEXT("AgentEditorCli", "SpawnActor", "AgentEditor Spawn Actor"));
				World->Modify();
			}

			FActorSpawnParameters SpawnParams;
			SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

			FTransform SpawnTransform(Rotation, Location, Scale);
			AActor* NewActor = World->SpawnActor<AActor>(ActorClass, SpawnTransform, SpawnParams);
			if (!NewActor)
			{
				SendError(Id, bHasId, -32004, FString::Printf(TEXT("SpawnActor failed for class %s"), *ActorClass->GetName()));
				return;
			}

			if (LoadedMesh)
			{
				if (AStaticMeshActor* StaticMeshActor = Cast<AStaticMeshActor>(NewActor))
				{
					if (UStaticMeshComponent* MeshComp = StaticMeshActor->GetStaticMeshComponent())
					{
						MeshComp->Modify();
						MeshComp->SetMobility(EComponentMobility::Movable);
						MeshComp->SetStaticMesh(LoadedMesh);
					}
				}
			}

			FString Label;
			if (Params->TryGetStringField(TEXT("label"), Label) && !Label.IsEmpty())
			{
#if WITH_EDITOR
				if (World->WorldType == EWorldType::Editor)
				{
					NewActor->SetActorLabel(Label);
				}
#endif
			}

			NewActor->SetActorTransform(SpawnTransform);
			if (World->WorldType == EWorldType::Editor)
			{
				NewActor->PostEditMove(true);
				NewActor->MarkPackageDirty();
			}
			Host.RequestRedraw(true, 2);

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetStringField(TEXT("name"), NewActor->GetName());
#if WITH_EDITOR
			Res->SetStringField(TEXT("label"), NewActor->GetActorLabel());
#else
			Res->SetStringField(TEXT("label"), NewActor->GetName());
#endif
			Res->SetStringField(TEXT("class"), NewActor->GetClass()->GetName());
			Res->SetArrayField(TEXT("location"), CliHelpers::MakeVectorArray(NewActor->GetActorLocation()));
			Res->SetArrayField(TEXT("rotation"), CliHelpers::MakeRotatorArray(NewActor->GetActorRotation()));
			Res->SetArrayField(TEXT("scale"), CliHelpers::MakeVectorArray(NewActor->GetActorScale3D()));
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("set_actor_transform"))
		{
			UWorld* World = GetActiveWorld();
			if (!World)
			{
				SendError(Id, bHasId, -32001, TEXT("No active world"));
				return;
			}
			FString TargetName;
			if (!Params->TryGetStringField(TEXT("name"), TargetName) || TargetName.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing required field 'name'"));
				return;
			}

			AActor* Actor = CliHelpers::FindActorByNameOrLabel(World, TargetName);
			if (!Actor)
			{
				SendError(Id, bHasId, -32005, FString::Printf(TEXT("Actor not found: %s"), *TargetName.Left(128)));
				return;
			}

			TOptional<FScopedTransaction> Transaction;
			if (World->WorldType == EWorldType::Editor)
			{
				Transaction.Emplace(NSLOCTEXT("AgentEditorCli", "SetActorTransform", "AgentEditor Set Actor Transform"));
				Actor->Modify();
				if (USceneComponent* RootComp = Actor->GetRootComponent())
				{
					RootComp->Modify();
				}
			}

			FVector Location = Actor->GetActorLocation();
			FRotator Rotation = Actor->GetActorRotation();
			FVector Scale = Actor->GetActorScale3D();
			bool bMoved = true;
			if (CliHelpers::TryParseVector(Params, TEXT("location"), Location))
			{
				bMoved &= Actor->SetActorLocation(Location);
			}
			if (CliHelpers::TryParseRotator(Params, TEXT("rotation"), Rotation))
			{
				bMoved &= Actor->SetActorRotation(Rotation);
			}
			if (CliHelpers::TryParseVector(Params, TEXT("scale"), Scale))
			{
				Actor->SetActorScale3D(Scale);
			}

			if (!bMoved)
			{
				SendError(Id, bHasId, -32004, FString::Printf(TEXT("Failed to move actor '%s' (check Mobility or RootComponent)"), *Actor->GetName()));
				return;
			}

			if (World->WorldType == EWorldType::Editor)
			{
				Actor->PostEditMove(true);
				Actor->MarkPackageDirty();
			}
			Host.RequestRedraw(true, 2);

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetStringField(TEXT("name"), Actor->GetName());
			Res->SetArrayField(TEXT("location"), CliHelpers::MakeVectorArray(Actor->GetActorLocation()));
			Res->SetArrayField(TEXT("rotation"), CliHelpers::MakeRotatorArray(Actor->GetActorRotation()));
			Res->SetArrayField(TEXT("scale"), CliHelpers::MakeVectorArray(Actor->GetActorScale3D()));
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("destroy_actor"))
		{
			UWorld* World = GetActiveWorld();
			if (!World)
			{
				SendError(Id, bHasId, -32001, TEXT("No active world"));
				return;
			}
			FString TargetName;
			if (!Params->TryGetStringField(TEXT("name"), TargetName) || TargetName.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing required field 'name'"));
				return;
			}

			AActor* Actor = CliHelpers::FindActorByNameOrLabel(World, TargetName);
			if (!Actor)
			{
				SendError(Id, bHasId, -32005, FString::Printf(TEXT("Actor not found: %s"), *TargetName.Left(128)));
				return;
			}

			TOptional<FScopedTransaction> Transaction;
			if (World->WorldType == EWorldType::Editor)
			{
				Transaction.Emplace(NSLOCTEXT("AgentEditorCli", "DestroyActor", "AgentEditor Destroy Actor"));
				World->Modify();
				Actor->Modify();
			}

			const FString DestroyedName = Actor->GetName();
			const bool bDestroyed = World->DestroyActor(Actor);
			if (bDestroyed && World->WorldType == EWorldType::Editor)
			{
				World->MarkPackageDirty();
			}
			Host.RequestRedraw(true, 2);

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("destroyed"), bDestroyed);
			Res->SetStringField(TEXT("name"), DestroyedName);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("get_actor_properties"))
		{
			UWorld* World = GetActiveWorld();
			if (!World)
			{
				SendError(Id, bHasId, -32001, TEXT("No active world"));
				return;
			}
			FString TargetName;
			if (!Params->TryGetStringField(TEXT("name"), TargetName) || TargetName.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing required field 'name'"));
				return;
			}
			AActor* Actor = CliHelpers::FindActorByNameOrLabel(World, TargetName);
			if (!Actor)
			{
				SendError(Id, bHasId, -32005, FString::Printf(TEXT("Actor not found: %s"), *TargetName.Left(128)));
				return;
			}

			FString ComponentName;
			Params->TryGetStringField(TEXT("component"), ComponentName);
			UObject* TargetObj = CliHelpers::ResolveActorOrComponent(Actor, ComponentName);
			if (!TargetObj)
			{
				SendError(Id, bHasId, -32006, FString::Printf(TEXT("Component not found on %s: %s"), *TargetName.Left(128), *ComponentName.Left(128)));
				return;
			}

			FString FilterStr;
			Params->TryGetStringField(TEXT("filter"), FilterStr);
			int32 Limit = 100;
			Params->TryGetNumberField(TEXT("limit"), Limit);
			Limit = FMath::Clamp(Limit, 1, 500);

			TSharedRef<FJsonObject> PropsObj = MakeShared<FJsonObject>();
			int32 ReturnedCount = 0;
			for (TFieldIterator<FProperty> PropIt(TargetObj->GetClass()); PropIt && ReturnedCount < Limit; ++PropIt)
			{
				FProperty* Prop = *PropIt;
				if (!Prop || Prop->HasAnyPropertyFlags(CPF_Deprecated | CPF_Transient))
				{
					continue;
				}
				const FString PropName = Prop->GetName();
				if (!FilterStr.IsEmpty() && !PropName.Contains(FilterStr, ESearchCase::IgnoreCase))
				{
					continue;
				}
				FString ValueStr;
				Prop->ExportTextItem_Direct(ValueStr, Prop->ContainerPtrToValuePtr<void>(TargetObj), nullptr, TargetObj, PPF_None);
				if (ValueStr.Len() > 512)
				{
					ValueStr = ValueStr.Left(512) + TEXT("...");
				}
				PropsObj->SetStringField(PropName, ValueStr);
				++ReturnedCount;
			}

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetStringField(TEXT("object"), TargetObj->GetName());
			Res->SetStringField(TEXT("class"), TargetObj->GetClass()->GetName());
			Res->SetNumberField(TEXT("count"), ReturnedCount);
			Res->SetObjectField(TEXT("properties"), PropsObj);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("set_actor_property"))
		{
			UWorld* World = GetActiveWorld();
			if (!World)
			{
				SendError(Id, bHasId, -32001, TEXT("No active world"));
				return;
			}
			FString TargetName;
			FString PropName;
			FString ValueText;
			if (!Params->TryGetStringField(TEXT("name"), TargetName) || TargetName.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing required field 'name'"));
				return;
			}
			if (!Params->TryGetStringField(TEXT("property"), PropName) || PropName.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing required field 'property'"));
				return;
			}
			if (!Params->TryGetStringField(TEXT("value"), ValueText))
			{
				// Allow numeric/bool JSON values by converting to text cleanly.
				double NumVal = 0.0;
				bool BoolVal = false;
				if (Params->TryGetBoolField(TEXT("value"), BoolVal))
				{
					ValueText = BoolVal ? TEXT("True") : TEXT("False");
				}
				else if (Params->TryGetNumberField(TEXT("value"), NumVal) && FMath::IsFinite(NumVal))
				{
					ValueText = FString::SanitizeFloat(NumVal);
				}
				else
				{
					SendError(Id, bHasId, -32602, TEXT("Missing required field 'value'"));
					return;
				}
			}

			FName PropFName;
			if (!CliHelpers::TryFindExistingName(PropName, PropFName))
			{
				SendError(Id, bHasId, -32007, FString::Printf(TEXT("Unknown property name: %s"), *PropName.Left(64)));
				return;
			}

			AActor* Actor = CliHelpers::FindActorByNameOrLabel(World, TargetName);
			if (!Actor)
			{
				SendError(Id, bHasId, -32005, FString::Printf(TEXT("Actor not found: %s"), *TargetName.Left(128)));
				return;
			}

			FString ComponentName;
			Params->TryGetStringField(TEXT("component"), ComponentName);
			UObject* TargetObj = CliHelpers::ResolveActorOrComponent(Actor, ComponentName);
			if (!TargetObj)
			{
				SendError(Id, bHasId, -32006, FString::Printf(TEXT("Component not found on %s: %s"), *TargetName.Left(128), *ComponentName.Left(128)));
				return;
			}

			FProperty* Prop = TargetObj->GetClass()->FindPropertyByName(PropFName);
			if (!Prop)
			{
				SendError(Id, bHasId, -32007, FString::Printf(TEXT("Property not found on %s (%s): %s"),
					*TargetObj->GetName(), *TargetObj->GetClass()->GetName(), *PropName.Left(64)));
				return;
			}

			// Enforce editable-property checks so internal/const pointers (e.g. RootComponent) cannot be corrupted.
			if (!Prop->HasAnyPropertyFlags(CPF_Edit) ||
				Prop->HasAnyPropertyFlags(CPF_EditConst | CPF_DisableEditOnInstance | CPF_Deprecated | CPF_Transient) ||
				Prop->ArrayDim != 1 ||
				PropFName == FName(TEXT("RootComponent"), FNAME_Find) ||
				!TargetObj->CanEditChange(Prop))
			{
				SendError(Id, bHasId, -32008, FString::Printf(TEXT("Property '%s' on %s is not editable"), *PropName.Left(64), *TargetObj->GetName()));
				return;
			}

			// Parse into initialized temporary storage first so parse failures never mutate live storage or fire PostEditChange.
			TArray<uint8> TempStorage;
			TempStorage.SetNumZeroed(Prop->GetSize());
			Prop->InitializeValue(TempStorage.GetData());
			const TCHAR* ImportResult = Prop->ImportText_Direct(*ValueText, TempStorage.GetData(), TargetObj, PPF_None);
			if (ImportResult == nullptr)
			{
				Prop->DestroyValue(TempStorage.GetData());
				SendError(Id, bHasId, -32008, FString::Printf(TEXT("Failed to parse value '%s' for property '%s'"), *ValueText.Left(128), *PropName.Left(64)));
				return;
			}

			const FString ActorRealName = Actor->GetName();
			const FString TargetRealName = TargetObj->GetName();
			{
				TOptional<FScopedTransaction> Transaction;
				if (World->WorldType == EWorldType::Editor)
				{
					Transaction.Emplace(NSLOCTEXT("AgentEditorCli", "SetActorProperty", "AgentEditor Set Actor Property"));
				}
				TargetObj->Modify();
				TargetObj->PreEditChange(Prop);
				Prop->CopyCompleteValue(Prop->ContainerPtrToValuePtr<void>(TargetObj), TempStorage.GetData());
				Prop->DestroyValue(TempStorage.GetData());

				FPropertyChangedEvent ChangedEvent(Prop, EPropertyChangeType::ValueSet);
				TargetObj->PostEditChangeProperty(ChangedEvent);
				if (World->WorldType == EWorldType::Editor)
				{
					TargetObj->MarkPackageDirty();
				}
			}

			// Re-resolve actor/component/property after PostEditChangeProperty (Blueprint reconstruction may replace components).
			FString ExportedAfter = ValueText;
			FString ResolvedObjName = TargetRealName;
			if (AActor* PostActor = CliHelpers::FindActorByNameOrLabel(World, ActorRealName))
			{
				if (UObject* PostTarget = CliHelpers::ResolveActorOrComponent(PostActor, ComponentName))
				{
					ResolvedObjName = PostTarget->GetName();
					if (FProperty* PostProp = PostTarget->GetClass()->FindPropertyByName(PropFName))
					{
						ExportedAfter.Reset();
						PostProp->ExportTextItem_Direct(ExportedAfter, PostProp->ContainerPtrToValuePtr<void>(PostTarget), nullptr, PostTarget, PPF_None);
					}
				}
			}

			Host.RequestRedraw(true, 2);

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("ok"), true);
			Res->SetStringField(TEXT("object"), ResolvedObjName);
			Res->SetStringField(TEXT("property"), PropName);
			Res->SetStringField(TEXT("value"), ExportedAfter);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("send_key"))
		{
			FString KeyName;
			if (!Params->TryGetStringField(TEXT("key"), KeyName) || KeyName.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing required string field 'key'"));
				return;
			}
			FKey Key;
			if (!CliHelpers::TryResolveKey(KeyName, Key))
			{
				SendError(Id, bHasId, -32602, FString::Printf(TEXT("Unknown FKey name: %s"), *KeyName.Left(64)));
				return;
			}

			FString Action = TEXT("press");
			Params->TryGetStringField(TEXT("action"), Action);
			Action = Action.ToLower();

			if (Action == TEXT("down"))
			{
				bool bHandled = false;
				const bool bOk = Host.InjectKeyEvent(Key, IE_Pressed, &bHandled);
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), bOk);
				Res->SetBoolField(TEXT("handled"), bHandled);
				Res->SetStringField(TEXT("key"), Key.GetFName().ToString());
				Res->SetStringField(TEXT("action"), TEXT("down"));
				SendResult(Id, bHasId, Res);
				return;
			}
			if (Action == TEXT("up"))
			{
				bool bHandled = false;
				const bool bOk = Host.InjectKeyEvent(Key, IE_Released, &bHandled);
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), bOk);
				Res->SetBoolField(TEXT("handled"), bHandled);
				Res->SetStringField(TEXT("key"), Key.GetFName().ToString());
				Res->SetStringField(TEXT("action"), TEXT("up"));
				SendResult(Id, bHasId, Res);
				return;
			}
			if (Action != TEXT("press"))
			{
				SendError(Id, bHasId, -32602, FString::Printf(TEXT("Unknown send_key action '%s' (expected 'press', 'down', or 'up')"), *Action.Left(32)));
				return;
			}

			int32 HoldFrames = 4;
			Params->TryGetNumberField(TEXT("hold_frames"), HoldFrames);
			HoldFrames = FMath::Clamp(HoldFrames, 1, 300);

			if (!Host.InjectKeyEvent(Key, IE_Pressed))
			{
				SendError(Id, bHasId, -32001, TEXT("No active viewport to receive key input"));
				return;
			}

			FPendingCommand Cmd;
			Cmd.Type = EPendingOpType::ReleaseKey;
			Cmd.Id = Id;
			Cmd.bHasId = bHasId;
			Cmd.InputKey = Key;
			Cmd.RemainingFrames = HoldFrames;
			Cmd.StartTimeSeconds = FPlatformTime::Seconds();
			ActivePendingCommand = MoveTemp(Cmd);
			return;
		}

		if (Method == TEXT("send_mouse"))
		{
			FString Action = TEXT("move");
			Params->TryGetStringField(TEXT("action"), Action);
			Action = Action.ToLower();

			FViewport* ActiveVp = Host.GetActiveViewport();
			if (!ActiveVp)
			{
				SendError(Id, bHasId, -32001, TEXT("No active viewport to receive mouse input"));
				return;
			}
			const FIntPoint VpSize = ActiveVp->GetSizeXY();
			if (VpSize.X <= 0 || VpSize.Y <= 0)
			{
				SendError(Id, bHasId, -32001, TEXT("Active viewport has zero size"));
				return;
			}

			double X = -1.0, Y = -1.0;
			if (Params->TryGetNumberField(TEXT("x"), X) && Params->TryGetNumberField(TEXT("y"), Y) &&
				FMath::IsFinite(X) && FMath::IsFinite(Y))
			{
				const int32 ClampedX = FMath::Clamp(static_cast<int32>(X), 0, VpSize.X - 1);
				const int32 ClampedY = FMath::Clamp(static_cast<int32>(Y), 0, VpSize.Y - 1);
				// Only warp cursor when rendering offscreen so windowed sessions don't hijack the desktop pointer.
				if (FSlateApplication::IsInitialized() && FSlateApplication::Get().IsRenderingOffScreen())
				{
					ActiveVp->SetMouse(ClampedX, ClampedY);
				}
			}

			double Dx = 0.0, Dy = 0.0;
			const bool bHasDx = Params->TryGetNumberField(TEXT("dx"), Dx) && FMath::IsFinite(Dx);
			const bool bHasDy = Params->TryGetNumberField(TEXT("dy"), Dy) && FMath::IsFinite(Dy);

			if (Action == TEXT("move"))
			{
				bool bHandled = false;
				if (bHasDx && !FMath::IsNearlyZero(Dx))
				{
					bool bXHandled = false;
					Host.InjectAxisEvent(EKeys::MouseX, static_cast<float>(Dx), 1.0f / 60.0f, 1, &bXHandled);
					bHandled |= bXHandled;
				}
				if (bHasDy && !FMath::IsNearlyZero(Dy))
				{
					bool bYHandled = false;
					Host.InjectAxisEvent(EKeys::MouseY, static_cast<float>(Dy), 1.0f / 60.0f, 1, &bYHandled);
					bHandled |= bYHandled;
				}
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), true);
				Res->SetBoolField(TEXT("handled"), bHandled);
				Res->SetStringField(TEXT("action"), TEXT("move"));
				SendResult(Id, bHasId, Res);
				return;
			}

			if (Action == TEXT("wheel"))
			{
				double WheelDelta = 1.0;
				if (Params->TryGetNumberField(TEXT("delta"), WheelDelta) && !FMath::IsFinite(WheelDelta))
				{
					WheelDelta = 1.0;
				}
				const FKey WheelKey = WheelDelta >= 0.0 ? EKeys::MouseScrollUp : EKeys::MouseScrollDown;
				bool bHandled = false;
				const bool bOk = Host.InjectKeyEvent(WheelKey, IE_Pressed, &bHandled);
				Host.InjectKeyEvent(WheelKey, IE_Released);
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), bOk);
				Res->SetBoolField(TEXT("handled"), bHandled);
				Res->SetStringField(TEXT("action"), TEXT("wheel"));
				SendResult(Id, bHasId, Res);
				return;
			}

			FString ButtonStr = TEXT("left");
			Params->TryGetStringField(TEXT("button"), ButtonStr);
			ButtonStr = ButtonStr.ToLower();
			FKey ButtonKey = EKeys::LeftMouseButton;
			if (ButtonStr == TEXT("right")) { ButtonKey = EKeys::RightMouseButton; }
			else if (ButtonStr == TEXT("middle")) { ButtonKey = EKeys::MiddleMouseButton; }
			else if (ButtonStr != TEXT("left"))
			{
				SendError(Id, bHasId, -32602, FString::Printf(TEXT("Unknown mouse button '%s' (expected 'left', 'right', or 'middle')"), *ButtonStr.Left(32)));
				return;
			}

			if (Action == TEXT("down"))
			{
				bool bHandled = false;
				const bool bOk = Host.InjectKeyEvent(ButtonKey, IE_Pressed, &bHandled);
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), bOk);
				Res->SetBoolField(TEXT("handled"), bHandled);
				Res->SetStringField(TEXT("action"), TEXT("down"));
				SendResult(Id, bHasId, Res);
				return;
			}
			if (Action == TEXT("up"))
			{
				bool bHandled = false;
				const bool bOk = Host.InjectKeyEvent(ButtonKey, IE_Released, &bHandled);
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), bOk);
				Res->SetBoolField(TEXT("handled"), bHandled);
				Res->SetStringField(TEXT("action"), TEXT("up"));
				SendResult(Id, bHasId, Res);
				return;
			}
			if (Action != TEXT("click"))
			{
				SendError(Id, bHasId, -32602, FString::Printf(TEXT("Unknown send_mouse action '%s' (expected 'move', 'click', 'down', 'up', or 'wheel')"), *Action.Left(32)));
				return;
			}

			// "click" (press + hold_frames + release)
			int32 HoldFrames = 2;
			Params->TryGetNumberField(TEXT("hold_frames"), HoldFrames);
			HoldFrames = FMath::Clamp(HoldFrames, 1, 120);
			if (!Host.InjectKeyEvent(ButtonKey, IE_Pressed))
			{
				SendError(Id, bHasId, -32001, TEXT("No active viewport to receive mouse click"));
				return;
			}

			FPendingCommand Cmd;
			Cmd.Type = EPendingOpType::ReleaseKey;
			Cmd.Id = Id;
			Cmd.bHasId = bHasId;
			Cmd.InputKey = ButtonKey;
			Cmd.RemainingFrames = HoldFrames;
			Cmd.StartTimeSeconds = FPlatformTime::Seconds();
			ActivePendingCommand = MoveTemp(Cmd);
			return;
		}

		if (Method == TEXT("send_axis"))
		{
			FString KeyName;
			if (!Params->TryGetStringField(TEXT("key"), KeyName) || KeyName.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing required string field 'key'"));
				return;
			}
			FKey Key;
			if (!CliHelpers::TryResolveKey(KeyName, Key))
			{
				SendError(Id, bHasId, -32602, FString::Printf(TEXT("Unknown FKey name: %s"), *KeyName.Left(64)));
				return;
			}
			double Value = 1.0;
			if (Params->TryGetNumberField(TEXT("value"), Value) && !FMath::IsFinite(Value))
			{
				SendError(Id, bHasId, -32602, TEXT("Non-finite 'value' for send_axis"));
				return;
			}
			int32 Frames = 6;
			Params->TryGetNumberField(TEXT("frames"), Frames);
			Frames = FMath::Clamp(Frames, 1, 300);

			if (!Host.InjectAxisEvent(Key, static_cast<float>(Value), 1.0f / 60.0f))
			{
				SendError(Id, bHasId, -32001, TEXT("No active viewport to receive axis input"));
				return;
			}

			if (Frames <= 1)
			{
				Host.InjectAxisEvent(Key, 0.0f, 1.0f / 60.0f);
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), true);
				Res->SetStringField(TEXT("key"), Key.GetFName().ToString());
				SendResult(Id, bHasId, Res);
				return;
			}

			FPendingCommand Cmd;
			Cmd.Type = EPendingOpType::HoldAxis;
			Cmd.Id = Id;
			Cmd.bHasId = bHasId;
			Cmd.InputKey = Key;
			Cmd.AxisValue = static_cast<float>(Value);
			Cmd.RemainingFrames = Frames - 1;
			Cmd.StartTimeSeconds = FPlatformTime::Seconds();
			ActivePendingCommand = MoveTemp(Cmd);
			return;
		}

		if (Method == TEXT("trim_memory"))
		{
			bool bFlushRendering = true;
			Params->TryGetBoolField(TEXT("flush_rendering"), bFlushRendering);
			double BeforeMB = 0.0;
			double AfterMB = 0.0;
			Host.TrimMemory(bFlushRendering, BeforeMB, AfterMB, /*bCollectGarbage=*/true);

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("ok"), true);
			Res->SetNumberField(TEXT("before_mb"), BeforeMB);
			Res->SetNumberField(TEXT("after_mb"), AfterMB);
			Res->SetNumberField(TEXT("freed_mb"), BeforeMB - AfterMB);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("exec"))
		{
			if (bExecDisabled)
			{
				SendError(Id, bHasId, -32050, TEXT("Console command execution ('exec') is disabled in this AgentEditor session (-AgentEditorDisableExec)"));
				return;
			}
			FString Command;
			if (!Params->TryGetStringField(TEXT("command"), Command) || Command.IsEmpty())
			{
				SendError(Id, bHasId, -32602, TEXT("Missing string field 'command'"));
				return;
			}

			CliHelpers::FCaptureOutputDevice OutputCapture;
			UWorld* World = GetActiveWorld();
			const bool bHandled = GEditor ? GEditor->Exec(World, *Command, OutputCapture) : false;
			Host.RequestRedraw(false, 2);

			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("handled"), bHandled);
			Res->SetStringField(TEXT("output"), OutputCapture.Captured);
			SendResult(Id, bHasId, Res);
			return;
		}

		if (Method == TEXT("capture"))
		{
			FString OutputPath;
			if (!Params->TryGetStringField(TEXT("path"), OutputPath) || OutputPath.IsEmpty())
			{
				const FString DefaultDir = !ConfinedCaptureDir.IsEmpty()
					? ConfinedCaptureDir
					: FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("AgentEditor"));
				OutputPath = FPaths::Combine(DefaultDir, TEXT("capture.png"));
			}
			OutputPath = FPaths::ConvertRelativePathToFull(OutputPath);
			FPaths::CollapseRelativeDirectories(OutputPath);

			if (!FPaths::GetExtension(OutputPath).Equals(TEXT("png"), ESearchCase::IgnoreCase))
			{
				SendError(Id, bHasId, -32602, TEXT("capture 'path' must use a .png extension"));
				return;
			}
			if (!ConfinedCaptureDir.IsEmpty())
			{
				FString NormOut = OutputPath;
				FPaths::NormalizeFilename(NormOut);
				if (!FPaths::IsUnderDirectory(NormOut, ConfinedCaptureDir))
				{
					SendError(Id, bHasId, -32050, TEXT("capture 'path' is outside the permitted capture directory"));
					return;
				}
			}

			int32 SettleFrames = Host.IsInPIE() ? 1 : 2;
			Params->TryGetNumberField(TEXT("settle_frames"), SettleFrames);
			SettleFrames = FMath::Max(FMath::Clamp(SettleFrames, 0, 120), Host.ConsumeConvergenceFrames());

			// Optional one-shot buffer visualization override (e.g. BaseColor, Roughness, WorldNormal, SceneDepth).
			FString BufferStr;
			FName BufferName = NAME_None;
			if (Params->TryGetStringField(TEXT("buffer"), BufferStr) && !BufferStr.IsEmpty())
			{
				if (Host.IsInPIE())
				{
					SendError(Id, bHasId, -32002, TEXT("Buffer visualization capture ('buffer') is only supported in Edit Mode; call stop_pie first"));
					return;
				}
				if (!CliHelpers::TryResolveBufferVisualizationName(BufferStr, BufferName))
				{
					SendError(Id, bHasId, -32602, FString::Printf(TEXT("Unknown or invalid buffer visualization mode: %s"), *BufferStr.Left(64)));
					return;
				}
			}

			FPendingCommand Cmd;
			Cmd.Type = EPendingOpType::Capture;
			Cmd.Id = Id;
			Cmd.bHasId = bHasId;
			Cmd.OutputPath = OutputPath;
			Cmd.RemainingFrames = SettleFrames;
			Cmd.FramesAfterCompile = FMath::Max(2, SettleFrames);
			Cmd.RemainingCompilePasses = CompilePassesFromParams(*Params);
			Cmd.StartTimeSeconds = FPlatformTime::Seconds();

			if (BufferName != NAME_None)
			{
				if (TSharedPtr<FAgentEditorViewportClient> Client = Host.GetViewportClient())
				{
					Cmd.bRestoreViewMode = true;
					Cmd.SavedViewMode = Client->GetViewMode();
					Cmd.SavedBufferVisualizationMode = Client->CurrentBufferVisualizationMode;
					Client->ChangeBufferVisualizationMode(BufferName);
					Client->SetViewMode(VMI_VisualizeBuffer);
					Cmd.RemainingFrames = FMath::Max(2, SettleFrames);
				}
			}

			if (!Host.IsInPIE())
			{
				Host.RequestRedraw(false, FMath::Max(1, Cmd.RemainingFrames));
			}

			ActivePendingCommand = MoveTemp(Cmd);
			return;
		}

		if (Method == TEXT("start_pie"))
		{
			if (!GEditor)
			{
				SendError(Id, bHasId, -32001, TEXT("GEditor not available"));
				return;
			}

			bool bSimulate = false;
			Params->TryGetBoolField(TEXT("simulate"), bSimulate);

			if (Host.IsInPIE())
			{
				const bool bCurrentlySimulating = Host.IsInSIE();
				if (bCurrentlySimulating != bSimulate)
				{
					SendError(Id, bHasId, -32002, FString::Printf(
						TEXT("Session is already running in %s mode; call stop_pie before starting %s"),
						bCurrentlySimulating ? TEXT("SIE") : TEXT("PIE"),
						bSimulate ? TEXT("SIE") : TEXT("PIE")));
					return;
				}
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("playing"), true);
				Res->SetBoolField(TEXT("simulate"), bCurrentlySimulating);
				Res->SetBoolField(TEXT("already_running"), true);
				Res->SetStringField(TEXT("world"), GEditor->PlayWorld ? GEditor->PlayWorld->GetName() : TEXT(""));
				SendResult(Id, bHasId, Res);
				return;
			}

			TSharedPtr<IAssetViewport> AssetVp = Host.GetAssetViewport();
			if (!AssetVp.IsValid())
			{
				SendError(Id, bHasId, -32001, TEXT("AgentEditor destination viewport not available"));
				return;
			}

			int32 SettleFrames = 3;
			Params->TryGetNumberField(TEXT("settle_frames"), SettleFrames);
			SettleFrames = FMath::Clamp(SettleFrames, 1, 120);

			// Force single-client standalone in-process PIE settings so saved multiplayer editor prefs
			// cannot spawn extra windows outside the single-viewport contract.
			ULevelEditorPlaySettings* SingleClientSettings = DuplicateObject<ULevelEditorPlaySettings>(
				GetDefault<ULevelEditorPlaySettings>(), GetTransientPackage());
			if (SingleClientSettings)
			{
				SingleClientSettings->SetPlayNumberOfClients(1);
				SingleClientSettings->SetPlayNetMode(PIE_Standalone);
			}

			FRequestPlaySessionParams SessionParams;
			SessionParams.WorldType = bSimulate ? EPlaySessionWorldType::SimulateInEditor : EPlaySessionWorldType::PlayInEditor;
			SessionParams.SessionDestination = EPlaySessionDestinationType::InProcess;
			SessionParams.DestinationSlateViewport = AssetVp;
			if (SingleClientSettings)
			{
				SessionParams.EditorPlaySettings = SingleClientSettings;
			}

			GEditor->RequestPlaySession(SessionParams);

			FPendingCommand Cmd;
			Cmd.Type = EPendingOpType::StartPIE;
			Cmd.Id = Id;
			Cmd.bHasId = bHasId;
			Cmd.bSimulate = bSimulate;
			Cmd.bWaitForPlayWorld = true;
			Cmd.RemainingFrames = SettleFrames;
			Cmd.RemainingCompilePasses = CompilePassesFromParams(*Params);
			Cmd.StartTimeSeconds = FPlatformTime::Seconds();
			Cmd.TimeoutSeconds = 30.0;
			ActivePendingCommand = MoveTemp(Cmd);
			return;
		}

		if (Method == TEXT("stop_pie"))
		{
			if (!GEditor)
			{
				SendError(Id, bHasId, -32001, TEXT("GEditor not available"));
				return;
			}
			if (!Host.IsInPIE())
			{
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("playing"), false);
				Res->SetStringField(TEXT("mode"), TEXT("edit"));
				SendResult(Id, bHasId, Res);
				return;
			}

			GEditor->RequestEndPlayMap();

			FPendingCommand Cmd;
			Cmd.Type = EPendingOpType::StopPIE;
			Cmd.Id = Id;
			Cmd.bHasId = bHasId;
			Cmd.RemainingFrames = 2;
			Cmd.StartTimeSeconds = FPlatformTime::Seconds();
			Cmd.TimeoutSeconds = 30.0;
			ActivePendingCommand = MoveTemp(Cmd);
			return;
		}

		if (Method == TEXT("wait_frames"))
		{
			int32 Frames = 1;
			Params->TryGetNumberField(TEXT("frames"), Frames);
			Frames = FMath::Clamp(Frames, 1, 600);

			if (!Host.IsInPIE())
			{
				Host.RequestRedraw(false, Frames);
			}

			FPendingCommand Cmd;
			Cmd.Type = EPendingOpType::WaitFrames;
			Cmd.Id = Id;
			Cmd.bHasId = bHasId;
			Cmd.RemainingFrames = Frames;
			Cmd.StartTimeSeconds = FPlatformTime::Seconds();
			ActivePendingCommand = MoveTemp(Cmd);
			return;
		}

		if (Method == TEXT("quit"))
		{
			TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
			Res->SetBoolField(TEXT("quitting"), true);
			SendResult(Id, bHasId, Res);
			if (GEditor && Host.IsInPIE())
			{
				GEditor->RequestEndPlayMap();
			}
			RequestEngineExit(TEXT("AgentEditor CLI quit"));
			return;
		}

		SendError(Id, bHasId, -32601, FString::Printf(TEXT("Unknown method: %s"), *Method.Left(64)));
	}

	void FAgentEditorCli::TickPendingCommand()
	{
		if (!ActivePendingCommand.IsSet())
		{
			return;
		}

		FPendingCommand& Cmd = ActivePendingCommand.GetValue();

		switch (Cmd.Type)
		{
		case EPendingOpType::Capture:
			if (Cmd.RemainingFrames > 0)
			{
				--Cmd.RemainingFrames;
				if (!Host.IsInPIE())
				{
					Host.RequestRedraw(false, 1);
				}
				if (Cmd.RemainingFrames > 0)
				{
					return;
				}
			}
			if (Cmd.RemainingCompilePasses > 0 && FinishPendingCompilation())
			{
				--Cmd.RemainingCompilePasses;
				Cmd.RemainingFrames = Cmd.FramesAfterCompile;
				if (!Host.IsInPIE())
				{
					Host.RequestRedraw(false, Cmd.RemainingFrames);
				}
				return;
			}
			{
				TSharedPtr<FJsonValue> CmdId = Cmd.Id;
				const bool bCmdHasId = Cmd.bHasId;
				const FString OutputPath = Cmd.OutputPath;
				const bool bRestoreView = Cmd.bRestoreViewMode;
				const EViewModeIndex SavedMode = Cmd.SavedViewMode;
				const FName SavedBuf = Cmd.SavedBufferVisualizationMode;
				ActivePendingCommand.Reset();

				TSharedPtr<SAgentEditorViewport> Viewport = Host.GetAgentViewport();
				if (!Viewport.IsValid())
				{
					SendError(CmdId, bCmdHasId, -32001, TEXT("AgentEditor viewport widget not available"));
					return;
				}

				const FAgentCaptureResult Capture = Viewport->CaptureFrameToPng(OutputPath);

				if (bRestoreView)
				{
					if (TSharedPtr<FAgentEditorViewportClient> Client = Host.GetViewportClient())
					{
						Client->CurrentBufferVisualizationMode = SavedBuf;
						Client->SetViewMode(SavedMode);
						Client->RequestSettleFrames(1);
					}
				}

				if (!Capture.bSuccess)
				{
					SendError(CmdId, bCmdHasId, -32010, Capture.ErrorMessage);
					return;
				}

				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetStringField(TEXT("path"), Capture.OutputPath);
				Res->SetNumberField(TEXT("width"), Capture.Width);
				Res->SetNumberField(TEXT("height"), Capture.Height);
				Res->SetNumberField(TEXT("bytes"), static_cast<double>(Capture.FileSizeBytes));
				Res->SetNumberField(TEXT("non_black_ratio"), Capture.NonBlackRatio);
				Res->SetStringField(TEXT("mode"), Host.IsInSIE() ? TEXT("sie") : (Host.IsInPIE() ? TEXT("pie") : TEXT("edit")));
				SendResult(CmdId, bCmdHasId, Res);
			}
			return;

		case EPendingOpType::StartPIE:
			if (Cmd.bWaitForPlayWorld)
			{
				if (Host.IsInPIE())
				{
					Cmd.bWaitForPlayWorld = false;
				}
				else if (FPlatformTime::Seconds() - Cmd.StartTimeSeconds > Cmd.TimeoutSeconds)
				{
					TSharedPtr<FJsonValue> CmdId = Cmd.Id;
					const bool bCmdHasId = Cmd.bHasId;
					ActivePendingCommand.Reset();
					if (GEditor)
					{
						GEditor->CancelRequestPlaySession();
					}
					SendError(CmdId, bCmdHasId, -32020, TEXT("Timed out waiting for PIE session to start"));
					return;
				}
				return;
			}
			if (--Cmd.RemainingFrames > 0)
			{
				return;
			}
			if (Cmd.RemainingCompilePasses > 0 && Host.IsInPIE() && FinishPendingCompilation())
			{
				--Cmd.RemainingCompilePasses;
				Cmd.RemainingFrames = Cmd.FramesAfterCompile;
				return;
			}
			{
				TSharedPtr<FJsonValue> CmdId = Cmd.Id;
				const bool bCmdHasId = Cmd.bHasId;
				const bool bRequestedSim = Cmd.bSimulate;
				ActivePendingCommand.Reset();

				if (!Host.IsInPIE())
				{
					SendError(CmdId, bCmdHasId, -32020, TEXT("PIE session terminated during startup settle frames"));
					return;
				}
				const bool bActualSim = Host.IsInSIE();
				if (bActualSim != bRequestedSim)
				{
					SendError(CmdId, bCmdHasId, -32020, FString::Printf(TEXT("Started %s instead of requested %s"),
						bActualSim ? TEXT("SIE") : TEXT("PIE"),
						bRequestedSim ? TEXT("SIE") : TEXT("PIE")));
					return;
				}

				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("playing"), true);
				Res->SetBoolField(TEXT("simulate"), bActualSim);
				Res->SetStringField(TEXT("world"), (GEditor && GEditor->PlayWorld) ? GEditor->PlayWorld->GetName() : TEXT(""));
				FIntPoint Size = Host.GetDesiredResolution();
				if (FViewport* ActiveVp = Host.GetActiveViewport())
				{
					Size = ActiveVp->GetSizeXY();
				}
				TArray<TSharedPtr<FJsonValue>> SizeArr;
				SizeArr.Add(MakeShared<FJsonValueNumber>(Size.X));
				SizeArr.Add(MakeShared<FJsonValueNumber>(Size.Y));
				Res->SetArrayField(TEXT("viewport_size"), SizeArr);
				SendResult(CmdId, bCmdHasId, Res);
			}
			return;

		case EPendingOpType::StopPIE:
			if (Host.IsInPIE())
			{
				if (FPlatformTime::Seconds() - Cmd.StartTimeSeconds > Cmd.TimeoutSeconds)
				{
					TSharedPtr<FJsonValue> CmdId = Cmd.Id;
					const bool bCmdHasId = Cmd.bHasId;
					ActivePendingCommand.Reset();
					SendError(CmdId, bCmdHasId, -32021, TEXT("Timed out waiting for PIE session to stop"));
				}
				return;
			}
			if (--Cmd.RemainingFrames > 0)
			{
				Host.RequestRedraw(false, 1);
				return;
			}
			{
				TSharedPtr<FJsonValue> CmdId = Cmd.Id;
				const bool bCmdHasId = Cmd.bHasId;
				ActivePendingCommand.Reset();

				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("playing"), false);
				Res->SetStringField(TEXT("mode"), TEXT("edit"));
				SendResult(CmdId, bCmdHasId, Res);
			}
			return;

		case EPendingOpType::WaitFrames:
			if (--Cmd.RemainingFrames > 0)
			{
				if (!Host.IsInPIE())
				{
					Host.RequestRedraw(false, 1);
				}
				return;
			}
			{
				TSharedPtr<FJsonValue> CmdId = Cmd.Id;
				const bool bCmdHasId = Cmd.bHasId;
				ActivePendingCommand.Reset();
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), true);
				SendResult(CmdId, bCmdHasId, Res);
			}
			return;

		case EPendingOpType::ReleaseKey:
			if (--Cmd.RemainingFrames > 0)
			{
				return;
			}
			{
				TSharedPtr<FJsonValue> CmdId = Cmd.Id;
				const bool bCmdHasId = Cmd.bHasId;
				const FKey ReleaseKey = Cmd.InputKey;
				ActivePendingCommand.Reset();
				bool bHandled = false;
				const bool bOk = Host.InjectKeyEvent(ReleaseKey, IE_Released, &bHandled);
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), bOk);
				Res->SetBoolField(TEXT("handled"), bHandled);
				Res->SetStringField(TEXT("key"), ReleaseKey.GetFName().ToString());
				Res->SetStringField(TEXT("action"), TEXT("press"));
				SendResult(CmdId, bCmdHasId, Res);
			}
			return;

		case EPendingOpType::HoldAxis:
			if (Cmd.RemainingFrames > 0)
			{
				--Cmd.RemainingFrames;
				Host.InjectAxisEvent(Cmd.InputKey, Cmd.AxisValue, 1.0f / 60.0f);
				if (Cmd.RemainingFrames > 0)
				{
					return;
				}
			}
			{
				TSharedPtr<FJsonValue> CmdId = Cmd.Id;
				const bool bCmdHasId = Cmd.bHasId;
				const FKey AxisKey = Cmd.InputKey;
				ActivePendingCommand.Reset();
				Host.InjectAxisEvent(AxisKey, 0.0f, 1.0f / 60.0f);
				TSharedRef<FJsonObject> Res = MakeShared<FJsonObject>();
				Res->SetBoolField(TEXT("ok"), true);
				Res->SetStringField(TEXT("key"), AxisKey.GetFName().ToString());
				SendResult(CmdId, bCmdHasId, Res);
			}
			return;
		}
	}

	void FAgentEditorCli::EmitReadyNotification()
	{
		TSharedRef<FJsonObject> Notification = MakeShared<FJsonObject>();
		Notification->SetStringField(TEXT("jsonrpc"), TEXT("2.0"));
		Notification->SetStringField(TEXT("method"), TEXT("agent/ready"));
		Notification->SetObjectField(TEXT("params"), BuildStatusObject());
		WriteJsonLine(Notification);
	}

	void FAgentEditorCli::SendResult(const TSharedPtr<FJsonValue>& Id, bool bHasId, const TSharedRef<FJsonObject>& ResultObj)
	{
		// Per JSON-RPC 2.0, notifications (requests omitting "id") do not receive a response.
		if (!bHasId)
		{
			return;
		}
		TSharedRef<FJsonObject> Resp = MakeShared<FJsonObject>();
		Resp->SetStringField(TEXT("jsonrpc"), TEXT("2.0"));
		if (Id.IsValid())
		{
			Resp->SetField(TEXT("id"), Id);
		}
		else
		{
			Resp->SetField(TEXT("id"), MakeShared<FJsonValueNull>());
		}
		Resp->SetObjectField(TEXT("result"), ResultObj);
		WriteJsonLine(Resp);
	}

	void FAgentEditorCli::SendError(const TSharedPtr<FJsonValue>& Id, bool bHasId, int32 Code, const FString& Message)
	{
		if (bScriptMode)
		{
			bScriptHadError = true;
		}
		if (!bHasId)
		{
			return;
		}
		TSharedRef<FJsonObject> ErrObj = MakeShared<FJsonObject>();
		ErrObj->SetNumberField(TEXT("code"), Code);
		ErrObj->SetStringField(TEXT("message"), Message);

		TSharedRef<FJsonObject> Resp = MakeShared<FJsonObject>();
		Resp->SetStringField(TEXT("jsonrpc"), TEXT("2.0"));
		if (Id.IsValid())
		{
			Resp->SetField(TEXT("id"), Id);
		}
		else
		{
			Resp->SetField(TEXT("id"), MakeShared<FJsonValueNull>());
		}
		Resp->SetObjectField(TEXT("error"), ErrObj);
		WriteJsonLine(Resp);
	}

	void FAgentEditorCli::WriteJsonLine(const TSharedRef<FJsonObject>& JsonObj)
	{
		FString Serialized;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Serialized);
		FJsonSerializer::Serialize(JsonObj, Writer);

		const FString FullLine = ResponsePrefix + Serialized + TEXT("\n");

		FScopeLock Lock(&OutputMutex);
		if (!OutputFilePath.IsEmpty())
		{
			FFileHelper::SaveStringToFile(
				FullLine,
				*OutputFilePath,
				FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
				&IFileManager::Get(),
				FILEWRITE_Append);
		}

		FTCHARToUTF8 Utf8(*FullLine);
		std::fwrite(Utf8.Get(), 1, static_cast<size_t>(Utf8.Length()), stdout);
		std::fflush(stdout);
	}
}
