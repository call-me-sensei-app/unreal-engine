// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ModelContextProtocolClientConfig.h"
#include "ModelContextProtocol.h"

#include "Containers/Array.h"
#include "Dom/JsonObject.h"
#include "HAL/PlatformFileManager.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

namespace UE::ModelContextProtocol::Private
{
	struct FClientConfigDescriptor
	{
		FString RelativeFilePath;
		FString ServersRootKey;
		FString UrlFieldName;
		bool bIncludeTypeField = false;
		bool bIsToml = false;
	};

	FClientConfigDescriptor GetClientConfigDescriptor(EModelContextProtocolClient Client)
	{
		switch (Client)
		{
		case EModelContextProtocolClient::ClaudeCode:
			return { TEXT(".mcp.json"), TEXT("mcpServers"), TEXT("url"), /*bIncludeTypeField*/ true };
		case EModelContextProtocolClient::Cursor:
			return { TEXT(".cursor/mcp.json"), TEXT("mcpServers"), TEXT("url") };
		case EModelContextProtocolClient::VSCode:
			return { TEXT(".vscode/mcp.json"), TEXT("servers"), TEXT("url"), /*bIncludeTypeField*/ true };
		case EModelContextProtocolClient::Gemini:
			return { TEXT(".gemini/settings.json"), TEXT("mcpServers"), TEXT("httpUrl") };
		case EModelContextProtocolClient::Codex:
			return { TEXT(".codex/config.toml"), TEXT("mcp_servers"), TEXT("url"), /*bIncludeTypeField*/ false, /*bIsToml*/ true };
		default:
			return {};
		}
	}

	static constexpr const TCHAR* ServerEntryName = UE::ModelContextProtocol::DefaultServerName;
	using namespace UE::ModelContextProtocol::ClientConfiguration;

	TArray<FServerConfiguration> RegisteredServerConfigurations;

	TArray<FServerConfiguration> BuildServerConfigurations(uint32 Port, const FString& UrlPath)
	{
		check(IsInGameThread());
		TArray<FServerConfiguration> ServerConfigurations = RegisteredServerConfigurations;
		ServerConfigurations.Insert({ ServerEntryName, FString(), UE::ModelContextProtocol::FormatServerUrl(Port, UrlPath) }, 0);
		return ServerConfigurations;
	}

	FString QuoteTomlString(const FString& Value)
	{
		FString Quoted = TEXT("\"");
		for (TCHAR Character : Value)
		{
			switch (Character)
			{
			case TEXT('"'): Quoted += TEXT("\\\""); break;
			case TEXT('\\'): Quoted += TEXT("\\\\"); break;
			case TEXT('\b'): Quoted += TEXT("\\b"); break;
			case TEXT('\t'): Quoted += TEXT("\\t"); break;
			case TEXT('\n'): Quoted += TEXT("\\n"); break;
			case TEXT('\f'): Quoted += TEXT("\\f"); break;
			case TEXT('\r'): Quoted += TEXT("\\r"); break;
			default:
				if (Character < 0x20 || Character == 0x7f)
				{
					Quoted += FString::Printf(TEXT("\\u%04X"), static_cast<uint32>(Character));
				}
				else
				{
					Quoted.AppendChar(Character);
				}
				break;
			}
		}
		Quoted += TEXT("\"");
		return Quoted;
	}

	bool WriteJsonClientConfiguration(const FString& FilePath, const FClientConfigDescriptor& Descriptor, const TArray<FServerConfiguration>& ServerConfigurations)
	{
		// Read existing file if present
		TSharedPtr<FJsonObject> RootObject;
		FString ExistingContent;
		if (FFileHelper::LoadFileToString(ExistingContent, *FilePath))
		{
			TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(ExistingContent);
			if (!FJsonSerializer::Deserialize(Reader, RootObject) || !RootObject.IsValid())
			{
				UE_LOGF(LogModelContextProtocol, Warning, "Existing file contains malformed JSON, overwriting: %ls", *FilePath);
				RootObject.Reset();
			}
		}

		if (!RootObject.IsValid())
		{
			RootObject = MakeShared<FJsonObject>();
		}

		// Get or create the servers object under the root key
		const TSharedPtr<FJsonObject>* ExistingServersObject = nullptr;
		TSharedPtr<FJsonObject> ServersObject;
		if (RootObject->TryGetObjectField(Descriptor.ServersRootKey, ExistingServersObject) && ExistingServersObject)
		{
			ServersObject = *ExistingServersObject;
		}
		if (!ServersObject.IsValid())
		{
			ServersObject = MakeShared<FJsonObject>();
		}

		// Create the server entry
		for (const FServerConfiguration& ServerConfiguration : ServerConfigurations)
		{
			if (ServerConfiguration.Command.IsEmpty() && ServerConfiguration.Url.IsEmpty())
			{
				ServersObject->RemoveField(ServerConfiguration.Name);
				continue;
			}
			TSharedPtr<FJsonObject> ServerEntry = MakeShared<FJsonObject>();
			if (Descriptor.bIncludeTypeField)
			{
				ServerEntry->SetStringField(TEXT("type"), ServerConfiguration.Url.IsEmpty() ? TEXT("stdio") : TEXT("http"));
			}
			ServerEntry->SetStringField(ServerConfiguration.Url.IsEmpty() ? TEXT("command") : Descriptor.UrlFieldName, ServerConfiguration.Url.IsEmpty() ? ServerConfiguration.Command : ServerConfiguration.Url);
			ServersObject->SetObjectField(ServerConfiguration.Name, ServerEntry);
		}

		RootObject->SetObjectField(Descriptor.ServersRootKey, ServersObject);

		// Write with pretty printing
		FString OutputString;
		TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&OutputString);
		if (!FJsonSerializer::Serialize(RootObject.ToSharedRef(), Writer) || OutputString.IsEmpty())
		{
			UE_LOGF(LogModelContextProtocol, Warning, "Failed to serialize JSON for: %ls", *FilePath);
			return false;
		}

		if (FFileHelper::SaveStringToFile(OutputString, *FilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			UE_LOGF(LogModelContextProtocol, Display, "MCP client configuration written to: %ls", *FilePath);
			return true;
		}

		UE_LOGF(LogModelContextProtocol, Warning, "Failed to write MCP client configuration to: %ls", *FilePath);
		return false;
	}

	bool WriteTomlClientConfiguration(const FString& FilePath, const TArray<FServerConfiguration>& ServerConfigurations)
	{
		if (FPlatformFileManager::Get().GetPlatformFile().FileExists(*FilePath))
		{
			UE_LOGF(LogModelContextProtocol, Error, "Codex configuration already exists at: %ls. TOML format does not support safe upsert - edit manually to add [mcp_servers.%ls].", *FilePath, ServerEntryName);
			return false;
		}

		FString TomlContent;
		for (const FServerConfiguration& ServerConfiguration : ServerConfigurations)
		{
			if (!ServerConfiguration.Command.IsEmpty() || !ServerConfiguration.Url.IsEmpty())
			{
				TomlContent += FString::Printf(TEXT("[mcp_servers.%s]\n"), *QuoteTomlString(ServerConfiguration.Name));
				TomlContent += FString::Printf(TEXT("%s = %s\n\n"), ServerConfiguration.Url.IsEmpty() ? TEXT("command") : TEXT("url"), *QuoteTomlString(ServerConfiguration.Url.IsEmpty() ? ServerConfiguration.Command : ServerConfiguration.Url));
			}
		}

		if (FFileHelper::SaveStringToFile(TomlContent, *FilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			UE_LOGF(LogModelContextProtocol, Display, "MCP client configuration written to: %ls", *FilePath);
			return true;
		}

		UE_LOGF(LogModelContextProtocol, Warning, "Failed to write MCP client configuration to: %ls", *FilePath);
		return false;
	}

	bool WriteClientConfiguration(EModelContextProtocolClient Client, const FString& BaseDirectory, const TArray<FServerConfiguration>& ServerConfigurations)
	{
		const FClientConfigDescriptor Descriptor = GetClientConfigDescriptor(Client);
		if (Descriptor.RelativeFilePath.IsEmpty())
		{
			UE_LOGF(LogModelContextProtocol, Warning, "Unknown MCP client type");
			return false;
		}

		const FString FilePath = ClientConfiguration::GetFilePath(Client, BaseDirectory);

		if (Descriptor.bIsToml)
		{
			return WriteTomlClientConfiguration(FilePath, ServerConfigurations);
		}
		else
		{
			return WriteJsonClientConfiguration(FilePath, Descriptor, ServerConfigurations);
		}
	}
}

namespace UE::ModelContextProtocol::ClientConfiguration
{
	FString GetRootDirectory(const FString& BaseDirectory)
	{
		return BaseDirectory.IsEmpty()
			? (FApp::IsEngineInstalled() ? FPaths::ProjectDir() : FPaths::RootDir())
			: BaseDirectory;
	}

	FString GetRelativePath(EModelContextProtocolClient Client)
	{
		return Private::GetClientConfigDescriptor(Client).RelativeFilePath;
	}

	FString GetFilePath(EModelContextProtocolClient Client, const FString& BaseDirectory)
	{
		const FString RelativePath = GetRelativePath(Client);
		return RelativePath.IsEmpty() ? FString() : FPaths::Combine(GetRootDirectory(BaseDirectory), RelativePath);
	}

	bool RegisterServerConfiguration(const FServerConfiguration& ServerConfiguration)
	{
		check(IsInGameThread());
		if (ServerConfiguration.Name.IsEmpty() || ServerConfiguration.Name == Private::ServerEntryName || Private::RegisteredServerConfigurations.ContainsByPredicate([&ServerConfiguration](const FServerConfiguration& RegisteredServerConfiguration) { return RegisteredServerConfiguration.Name == ServerConfiguration.Name; }))
		{
			UE_LOGF(LogModelContextProtocol, Warning, "Invalid or duplicate MCP server name: '%ls'", *ServerConfiguration.Name);
			return false;
		}
		if (!ServerConfiguration.Command.IsEmpty() && !ServerConfiguration.Url.IsEmpty())
		{
			UE_LOGF(LogModelContextProtocol, Warning, "MCP server has both Command and Url: '%ls'", *ServerConfiguration.Name);
			return false;
		}
		Private::RegisteredServerConfigurations.Add(ServerConfiguration);
		return true;
	}

	bool UnregisterServerConfiguration(const FString& Name)
	{
		check(IsInGameThread());
		return Private::RegisteredServerConfigurations.RemoveAll([&Name](const FServerConfiguration& ServerConfiguration) { return ServerConfiguration.Name == Name; }) > 0;
	}

	bool Write(EModelContextProtocolClient Client, uint32 Port, const FString& UrlPath, const FString& BaseDirectory)
	{
		return Private::WriteClientConfiguration(Client, BaseDirectory, Private::BuildServerConfigurations(Port, UrlPath));
	}

	int32 WriteAll(uint32 Port, const FString& UrlPath, const FString& BaseDirectory)
	{
		const TArray<FServerConfiguration> ServerConfigurations = Private::BuildServerConfigurations(Port, UrlPath);
		int32 SuccessCount = 0;

		for (uint8 Index = 0; Index < static_cast<uint8>(EModelContextProtocolClient::Count); ++Index)
		{
			if (Private::WriteClientConfiguration(static_cast<EModelContextProtocolClient>(Index), BaseDirectory, ServerConfigurations))
			{
				++SuccessCount;
			}
		}

		return SuccessCount;
	}
}
