#include "CSProcHelper.h"
#include "UnrealSharpProcHelper.h"
#include "Misc/App.h"
#include "Misc/Paths.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/MessageDialog.h"

#if WITH_EDITOR

bool FCSProcHelper::InvokeCommand(const FString& ProgramPath, const FString& Arguments, int32& OutReturnCode, FString& Output, const FString* InWorkingDirectory)
{
	double StartTime = FPlatformTime::Seconds();
	FString ProgramName = FPaths::GetBaseFilename(ProgramPath);

	constexpr bool bLaunchDetached = false;
	constexpr bool bLaunchHidden = true;
	constexpr bool bLaunchReallyHidden = bLaunchHidden;

	void* ReadPipe;
	void* WritePipe;
	FPlatformProcess::CreatePipe(ReadPipe, WritePipe);

	FString WorkingDirectory = InWorkingDirectory ? *InWorkingDirectory : FPaths::GetPath(ProgramPath);
	FProcHandle ProcHandle = FPlatformProcess::CreateProc(*ProgramPath,
														  *Arguments,
														  bLaunchDetached,
														  bLaunchHidden,
														  bLaunchReallyHidden,
														  NULL, 0,
														  *WorkingDirectory,
														  WritePipe,
														  ReadPipe);

	if (!ProcHandle.IsValid())
	{
		FString DialogText = FString::Printf(TEXT("%s failed to launch!"), *ProgramName);
		UE_LOG(LogUnrealSharpProcHelper, Error, TEXT("%s"), *DialogText);

		FMessageDialog::Open(EAppMsgType::Ok, FText::FromString(DialogText));
		return false;
	}

	while (FPlatformProcess::IsProcRunning(ProcHandle))
	{
		Output += FPlatformProcess::ReadPipe(ReadPipe);
	}
	
	FPlatformProcess::GetProcReturnCode(ProcHandle, &OutReturnCode);
	FPlatformProcess::CloseProc(ProcHandle);
	FPlatformProcess::ClosePipe(ReadPipe, WritePipe);

	if (OutReturnCode != 0)
	{
		UE_LOG(LogUnrealSharpProcHelper, Error, TEXT("%s task failed (Args: %s) with return code %d. Error: %s"), *ProgramName, *Arguments, OutReturnCode, *Output)

		FText DialogText = FText::FromString(FString::Printf(TEXT("%s task failed: \n %s"), *ProgramName, *Output));
		FMessageDialog::Open(EAppMsgType::Ok, DialogText);
		return false;
	}

	double EndTime = FPlatformTime::Seconds();
	double ElapsedTime = EndTime - StartTime;
	UE_LOG(LogUnrealSharpProcHelper, Log, TEXT("%s with args (%s) took %f seconds to execute."), *ProgramName, *Arguments, ElapsedTime);

	return true;
}

bool FCSProcHelper::InvokeUnrealSharpBuildTool(const FString& BuildAction, const TMap<FString, FString>& AdditionalArguments)
{
	FString PluginFolder = FPaths::ConvertRelativePathToFull(IPluginManager::Get().FindPlugin(UE_PLUGIN_NAME)->GetBaseDir());
	FString DotNetPath = GetDotNetExecutablePath();

	FString Args;
	Args += FString::Printf(TEXT("\"%s\""), *GetUnrealSharpBuildToolPath());
	Args += FString::Printf(TEXT(" --Action %s"), *BuildAction);
	Args += FString::Printf(TEXT(" --EngineDirectory \"%s\""), *FPaths::ConvertRelativePathToFull(FPaths::EngineDir()));
	Args += FString::Printf(TEXT(" --ProjectDirectory \"%s\""), *FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()));
	Args += FString::Printf(TEXT(" --ProjectName %s"), FApp::GetProjectName());
	Args += FString::Printf(TEXT(" --PluginDirectory \"%s\""), *PluginFolder);
	Args += FString::Printf(TEXT(" --DotNetPath \"%s\""), *DotNetPath);

	if (AdditionalArguments.Num())
	{
		Args += TEXT(" --AdditionalArgs");
		for (const TPair<FString, FString>& Argument : AdditionalArguments)
		{
			Args += FString::Printf(TEXT(" %s=%s"), *Argument.Key, *Argument.Value);
		}
	}

	int32 ReturnCode = 0;
	FString Output;
	FString WorkingDirectory = GetPluginAssembliesPath();
	return InvokeCommand(DotNetPath, Args, ReturnCode, Output, &WorkingDirectory);
}

#endif

#if WITH_SHIPPED_DOTNET

void FCSProcHelper::NormalizeWindowsPathSlashes(FString& InOutFileOrDirPath)
{
#if PLATFORM_WINDOWS
	InOutFileOrDirPath.ReplaceCharInline(TEXT('/'), TEXT('\\'));
#endif
}

const TCHAR* FCSProcHelper::GetPathDelimiter()
{
#if PLATFORM_WINDOWS
	return TEXT(";");
#else
	return TEXT(":");
#endif
}

TCHAR FCSProcHelper::GetPathDelimiterChar()
{
#if PLATFORM_WINDOWS
	return TEXT(';');
#else
	return TEXT(':');
#endif
}

const FString& FCSProcHelper::GetCoreClrDllName()
{
	static FString DllName =
#if PLATFORM_WINDOWS
	"coreclr.dll"
#elif PLATFORM_MAC
	"libcoreclr.dylib"
#elif PLATFORM_LINUX
	"libcoreclr.so"
#else
#if WITH_MONO
#if PLATFORM_ANDROID
	"libmonosgen-2.0.so"
#elif PLATFORM_IOS || PLATFORM_TVOS || PLATFORM_VISIONOS
	"libmonosgen-2.0.dylib"
#else
#error Unsupported platform
#endif
#else
#error Unsupported platform
#endif
#endif
	;

	return DllName;
}

FString FCSProcHelper::GetCoreClrDllPath()
{
	FString CoreClrDir = GetCoreClrDirectory();
	FString CoreClrLibPath = FPaths::Combine(CoreClrDir, GetCoreClrDllName());
	return CoreClrLibPath;
}

FString FCSProcHelper::GetCoreClrDirectory()
{
	static FString PlatformDirName = GetRuntimeIdentifier();

	FString LibsDir = FPaths::Combine(GetPluginDirectory(), "Binaries", "Runtime", "Game", PlatformDirName);
	return LibsDir;
}

const TCHAR* FCSProcHelper::GetRuntimeIdentifier()
{
	return
#if PLATFORM_WINDOWS
	TEXT("win-x64")
#elif PLATFORM_MAC_ARM64
	TEXT("osx-arm64")
#elif PLATFORM_MAC
	TEXT("osx-x64")
#elif PLATFORM_ANDROID_ARM64
	TEXT("android-arm64")
#elif PLATFORM_ANDROID_X64
	TEXT("android-x64")
#elif PLATFORM_LINUXARM64
	TEXT("linux-arm64")
#elif PLATFORM_LINUX
	TEXT("linux-x64")
#else
#error Unsupported platform
#endif
	;
}

#else

FString FCSProcHelper::GetLatestHostFxrPath()
{
	FString DotNetRoot = GetDotNetDirectory();
	FString HostFxrRoot = FPaths::Combine(DotNetRoot, "host", "fxr");

	TArray<FString> Folders;
	IFileManager::Get().FindFiles(Folders, *(HostFxrRoot / "*"), true, true);

	FString HighestVersion = "0.0.0";
	for (const FString &Folder : Folders)
	{
		if (Folder > HighestVersion)
		{
			HighestVersion = Folder;
		}
	}

	if (HighestVersion == "0.0.0")
	{
		UE_LOG(LogUnrealSharpProcHelper, Fatal, TEXT("Failed to find hostfxr version in %s"), *HostFxrRoot);
		return "";
	}

	if (HighestVersion < DOTNET_MAJOR_VERSION)
	{
		UE_LOG(LogUnrealSharpProcHelper, Fatal, TEXT("Hostfxr version %s is less than the required version %s"), *HighestVersion, TEXT(DOTNET_MAJOR_VERSION));
		return "";
	}

#ifdef _WIN32
	return FPaths::Combine(HostFxrRoot, HighestVersion, HOSTFXR_WINDOWS);
#elif defined(__APPLE__)
	return FPaths::Combine(HostFxrRoot, HighestVersion, HOSTFXR_MAC);
#else
	return FPaths::Combine(HostFxrRoot, HighestVersion, HOSTFXR_LINUX);
#endif
}

FString FCSProcHelper::GetRuntimeHostPath()
{
#if WITH_EDITOR
	return GetLatestHostFxrPath();
#else
#ifdef _WIN32
	return FPaths::Combine(GetPluginAssembliesPath(), HOSTFXR_WINDOWS);
#elif defined(__APPLE__)
	return FPaths::Combine(GetPluginAssembliesPath(), HOSTFXR_MAC);
#else
	return FPaths::Combine(GetPluginAssembliesPath(), HOSTFXR_LINUX);
#endif
#endif
}

#endif

FString FCSProcHelper::GetPathToSolution()
{
	static FString SolutionPath = GetScriptFolderDirectory() / GetUserManagedProjectName() + ".sln";
	return SolutionPath;
}

FString FCSProcHelper::GetPluginAssembliesPath()
{
#if WITH_EDITOR
	return FPaths::Combine(GetPluginDirectory(), "Binaries", "Managed");
#else
	return GetUserAssemblyDirectory();
#endif
}

FString FCSProcHelper::GetUnrealSharpPluginsPath()
{
	return GetPluginAssembliesPath() / "UnrealSharp.Plugins.dll";
}

FString FCSProcHelper::GetUnrealSharpCorePath()
{
	return GetPluginAssembliesPath() / "UnrealSharp.dll";
}

FString FCSProcHelper::GetGlueLibraryPath()
{
	return GetUserAssemblyDirectory() / "ProjectGlue.dll";
}

FString FCSProcHelper::GetRuntimeConfigPath()
{
	return GetPluginAssembliesPath() / "UnrealSharp.runtimeconfig.json";
}

FString FCSProcHelper::GetUserAssemblyDirectory()
{
	// TODO: remove this hack
// #if WITH_SHIPPED_DOTNET
// 	static bool bIsEditorRunningAsGame = true;
// #else
// 	static bool bIsEditorRunningAsGame = false;
// #endif
//
// 	if (bIsEditorRunningAsGame)
// 	{
// 		return FPaths::Combine(GetPluginDirectory(), "Binaries", "Managed");
// 	}
// 	else
// 	{
// 		return FPaths::Combine(FPaths::ProjectDir(), "Binaries", "Managed");
// 	}

	return FPaths::Combine(FPaths::ProjectDir(), "Binaries", "Managed");
}

FString FCSProcHelper::GetUnrealSharpMetadataPath()
{
	return FPaths::Combine(GetUserAssemblyDirectory(), "UnrealSharp.metadata.json");
}

void FCSProcHelper::GetUserProjectNames(TArray<FString>& UserProjectNames)
{
	const FString ProjectMetadataPath = GetUnrealSharpMetadataPath();
	
	if (!FPaths::FileExists(ProjectMetadataPath))
	{
		// Can be null at the start of the project.
		return;
	}

	FString JsonString;
	if (!FFileHelper::LoadFileToString(JsonString, *ProjectMetadataPath))
	{
		UE_LOG(LogUnrealSharpProcHelper, Fatal, TEXT("Failed to load UnrealSharp metadata file at: %s"), *ProjectMetadataPath);
		return;
	}

	TSharedPtr<FJsonObject> JsonObject;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(JsonString), JsonObject) || !JsonObject.IsValid())
	{
		UE_LOG(LogUnrealSharpProcHelper, Fatal, TEXT("Failed to parse UnrealSharp metadata at: %s"), *ProjectMetadataPath);
		return;
	}

	for (const auto& ProjectName : JsonObject->GetArrayField(TEXT("AssemblyLoadingOrder")))
	{
		UserProjectNames.Add(ProjectName->AsString());
	}
}


void FCSProcHelper::GetAllUserAssemblyPaths(TArray<FString>& AssemblyPaths)
{
	FString AbsoluteFolderPath = GetUserAssemblyDirectory();
	IFileManager& FileManager = IFileManager::Get();
	
	TArray<FString> ProjectNames;
	GetUserProjectNames(ProjectNames);

	for (const FString& ProjectName : ProjectNames)
	{
		const FString MetaDataPath = FPaths::Combine(AbsoluteFolderPath, ProjectName + TEXT(".metadata.json"));

		// Continue if the metadata file does not exist.
		if (!FileManager.FileExists(*MetaDataPath))
		{
			continue;
		}

		const FString AssemblyPath = FPaths::Combine(AbsoluteFolderPath, ProjectName + TEXT(".dll"));
		AssemblyPaths.Add(AssemblyPath);
	}
}

void FCSProcHelper::GetAllProjectPaths(TArray<FString>& ProjectPaths)
{
	// Use the FileManager to find files matching the pattern
	IFileManager::Get().FindFilesRecursive(ProjectPaths,
		*GetScriptFolderDirectory(),
		TEXT("*.csproj"),
		true,
		false,
		false);
	
	for (int32 i = ProjectPaths.Num() - 1; i >= 0; i--)
	{
		if (!ProjectPaths[i].Contains("ProjectGlue.csproj"))
		{
			continue;
		}

		ProjectPaths.RemoveAt(i);
		return;
	}
}

void FCSProcHelper::GetAllAssemblyPaths(TArray<FString>& AssemblyPaths)
{
	// Use the FileManager to find files matching the pattern
	IFileManager::Get().FindFilesRecursive(AssemblyPaths,
		*GetUserAssemblyDirectory(),
		TEXT("*.dll"),
		true,
		false,
		false);
}

FString FCSProcHelper::GetUnrealSharpBuildToolPath()
{
	return FPaths::ConvertRelativePathToFull(GetPluginAssembliesPath() / "UnrealSharpBuildTool.dll");
}

#if WITH_EDITOR

FString FCSProcHelper::GetDotNetDirectory()
{
#if WITH_SHIPPED_DOTNET
	// TODO
#else
	const FString PathVariable = FPlatformMisc::GetEnvironmentVariable(TEXT("PATH"));

	TArray<FString> Paths;
	PathVariable.ParseIntoArray(Paths, FPlatformMisc::GetPathVarDelimiter());

#if defined(_WIN32)
	FString PathDotnet = "Program Files\\dotnet\\";
#elif defined(__APPLE__)
	FString PathDotnet = "/usr/local/share/dotnet/";
	return PathDotnet;
#endif
	for (FString &Path : Paths)
	{
		if (!Path.Contains(PathDotnet))
		{
			continue;
		}

		if (!FPaths::DirectoryExists(Path))
		{
			UE_LOG(LogUnrealSharpProcHelper, Warning, TEXT("Found path to DotNet, but the directory doesn't exist: %s"), *Path);
			break;
		}

		return Path;
	}
	return "";
#endif
}

FString FCSProcHelper::GetDotNetExecutablePath()
{
#if WITH_SHIPPED_DOTNET
	// TODO
#else
#if defined(_WIN32)
	return GetDotNetDirectory() + "dotnet.exe";
#else
	return GetDotNetDirectory() + "dotnet";
#endif
#endif
}

#endif

FString& FCSProcHelper::GetPluginDirectory()
{
	static FString PluginDirectory;

	if (PluginDirectory.IsEmpty())
	{
		TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(UE_PLUGIN_NAME);
		check(Plugin);
		PluginDirectory = Plugin->GetBaseDir();
	}

	return PluginDirectory;
}

FString FCSProcHelper::GetUnrealSharpDirectory()
{
	return FPaths::Combine(GetPluginDirectory(), "Managed", "UnrealSharp");
}

FString FCSProcHelper::GetGeneratedClassesDirectory()
{
	return FPaths::Combine(GetUnrealSharpDirectory(), "UnrealSharp", "Generated");
}

FString& FCSProcHelper::GetScriptFolderDirectory()
{
	static FString ScriptFolderDirectory = FPaths::ProjectDir() / "Script";
	return ScriptFolderDirectory;
}

FString& FCSProcHelper::GetProjectGlueFolderPath()
{
	static FString ProjectGlueFolderPath = GetScriptFolderDirectory() / "ProjectGlue";
	return ProjectGlueFolderPath;
}

FString FCSProcHelper::GetUserManagedProjectName()
{
	return FString::Printf(TEXT("Managed%s"), FApp::GetProjectName());
}
