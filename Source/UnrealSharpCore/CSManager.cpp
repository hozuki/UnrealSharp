#include "CSManager.h"
#include "CSManagedGCHandle.h"
#include "CSAssembly.h"
#include "UnrealSharpCore.h"
#include "TypeGenerator/CSClass.h"
#include "Misc/Paths.h"
#include "Misc/App.h"
#include "UObject/Object.h"
#include "Misc/MessageDialog.h"
#include "Engine/Blueprint.h"
#include "UnrealSharpProcHelper/CSProcHelper.h"
#include <vector>
#include "CSBindsManager.h"
#include "CSNamespace.h"
#include "CSUnrealSharpSettings.h"
#include "Logging/StructuredLog.h"
#include "TypeGenerator/CSInterface.h"
#include "TypeGenerator/Factories/CSPropertyFactory.h"
#include "TypeGenerator/Register/CSBuilderManager.h"
#include "TypeGenerator/Register/TypeInfo/CSClassInfo.h"
#include "Utils/CSClassUtilities.h"

#if PLATFORM_ANDROID
#include "Platforms/CSAndroidPlatformHelpers.h"
#endif

#if WITH_MONO
#include <mono/metadata/image.h>
#include <mono/metadata/assembly.h>
#endif

#ifdef _WIN32
	#define PLATFORM_STRING(string) string
#elif defined(__unix__)
	#define PLATFORM_STRING(string) TCHAR_TO_ANSI(string)
#elif defined(__APPLE__)
	#define PLATFORM_STRING(string) TCHAR_TO_ANSI(string)
#endif

#if defined(__clang__) && !PLATFORM_ANDROID
#pragma clang diagnostic ignored "-Wdangling-assignment"
#endif

UCSManager* UCSManager::Instance = nullptr;

UPackage* UCSManager::FindOrAddManagedPackage(const FCSNamespace Namespace)
{
	if (UPackage* NativePackage = Namespace.TryGetAsNativePackage())
	{
		return NativePackage;
	}

	FCSNamespace CurrentNamespace = Namespace;
	TArray<FCSNamespace> ParentNamespaces;
	while (true)
	{
		ParentNamespaces.Add(CurrentNamespace);

		if (!CurrentNamespace.GetParentNamespace(CurrentNamespace))
		{
			break;
		}
	}

	UPackage* ParentPackage = nullptr;
	for (int32 i = ParentNamespaces.Num() - 1; i >= 0; i--)
	{
		FCSNamespace ParentNamespace = ParentNamespaces[i];
		FName PackageName = ParentNamespace.GetPackageName();

		for (UPackage* Package : AllPackages)
		{
			if (PackageName == Package->GetFName())
			{
				ParentPackage = Package;
				break;
			}
		}

		if (!ParentPackage)
		{
			ParentPackage = NewObject<UPackage>(nullptr, PackageName, RF_Public);
			ParentPackage->SetPackageFlags(PKG_CompiledIn);
			AllPackages.Add(ParentPackage);
		}
	}

	return ParentPackage;
}

void UCSManager::ForEachManagedField(const TFunction<void(UObject*)>& Callback) const
{
	for (UPackage* Package : AllPackages)
	{
		ForEachObjectWithPackage(Package, [&Callback](UObject* Object)
		{
			Callback(Object);
			return true;
		}, false);
	}
}

UPackage* UCSManager::GetPackage(const FCSNamespace Namespace)
{
	UPackage* FoundPackage;
	if (GetDefault<UCSUnrealSharpSettings>()->HasNamespaceSupport())
	{
		FoundPackage = FindOrAddManagedPackage(Namespace);
	}
	else
	{
		FoundPackage = GetGlobalManagedPackage();
	}

	return FoundPackage;
}

bool UCSManager::IsLoadingAnyAssembly() const
{
	for (const TPair<FName, TObjectPtr<UCSAssembly>>& LoadedAssembly : LoadedAssemblies)
	{
		UCSAssembly* AssemblyPtr = LoadedAssembly.Value;
		if (IsValid(AssemblyPtr) && AssemblyPtr->IsLoading())
		{
			return true;
		}
	}

	return false;
}

void UCSManager::AddDynamicSubsystemClass(TSubclassOf<UDynamicSubsystem> SubsystemClass)
{
	if (!IsValid(SubsystemClass))
	{
		UE_LOG(LogUnrealSharp, Warning, TEXT("Tried to add an invalid dynamic subsystem class"));
		return;
	}

	if (!PendingDynamicSubsystemClasses.Contains(SubsystemClass))
	{
		PendingDynamicSubsystemClasses.Add(SubsystemClass);
	}

	TryInitializeDynamicSubsystems();
}

void UCSManager::Initialize()
{
#if WITH_EDITOR
	FString DotNetInstallationPath = FCSProcHelper::GetDotNetDirectory();
	if (DotNetInstallationPath.IsEmpty())
	{
		FString DialogText = FString::Printf(TEXT("UnrealSharp can't be initialized. An installation of .NET %s SDK can't be found on your system."), TEXT(DOTNET_MAJOR_VERSION));
		FMessageDialog::Open(EAppMsgType::Ok, FText::FromString(DialogText));
		return;
	}

	FString UnrealSharpLibraryPath = FCSProcHelper::GetUnrealSharpPluginsPath();
	if (!FPaths::FileExists(UnrealSharpLibraryPath))
	{
		FString FullPath = FPaths::ConvertRelativePathToFull(UnrealSharpLibraryPath);
		FString DialogText = FString::Printf(TEXT(
			"The bindings library could not be found at the following location:\n%s\n\n"
			"Most likely, the bindings library failed to build due to invalid generated glue."
		), *FullPath);

		FMessageDialog::Open(EAppMsgType::Ok, FText::FromString(DialogText));
		return;
	}

	TArray<FString> ProjectPaths;
	FCSProcHelper::GetAllProjectPaths(ProjectPaths);

	// Compile the C# project for any changes done outside the editor.
	if (!ProjectPaths.IsEmpty() && !FApp::IsUnattended() && !FCSProcHelper::InvokeUnrealSharpBuildTool(BUILD_ACTION_BUILD_WEAVE))
	{
		Initialize();
		return;
	}

	// Remove this listener when the engine is shutting down.
	// Otherwise, we'll get a crash when the GC cleans up all the UObject.
	FCoreDelegates::OnPreExit.AddUObject(this, &UCSManager::OnEnginePreExit);
#endif

	TypeBuilderManager = NewObject<UCSTypeBuilderManager>(this);
	TypeBuilderManager->Initialize();

	GUObjectArray.AddUObjectDeleteListener(this);

	// Initialize the C# runtime.
	if (!InitializeDotNetRuntime())
	{
		return;
	}

	GlobalManagedPackage = FindOrAddManagedPackage(FCSNamespace(TEXT("UnrealSharp")));

	// Initialize the property factory. This is used to create properties for managed structs/classes/functions.
	FCSPropertyFactory::Initialize();

	// Try to load the user assembly. Can be empty if the user hasn't created any csproj yet.
	LoadAllUserAssemblies();

	FModuleManager::Get().OnModulesChanged().AddUObject(this, &UCSManager::OnModulesChanged);
}

bool UCSManager::InitializeDotNetRuntime()
{
#if WITH_SHIPPED_DOTNET
	if (!CoreClrBinding.Initialize())
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to load Runtime Host"));
		return false;
	}
#else
	if (!LoadRuntimeHost())
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to load Runtime Host"));
		return false;
	}
#endif

	FInitializeRuntimeHost InitializeUnrealSharp = nullptr;

#if WITH_SHIPPED_DOTNET && WITH_MONO
	const FString EntryPointClassName = TEXT("UnrealSharp.Plugins.Main");
#else
	const FString EntryPointClassName = TEXT("UnrealSharp.Plugins.Main, UnrealSharp.Plugins");
#endif
	const FString EntryPointFunctionName = TEXT("InitializeUnrealSharp");

	FString UnrealSharpLibraryAssembly = FPaths::ConvertRelativePathToFull(FCSProcHelper::GetUnrealSharpPluginsPath());
	FString UserWorkingDirectory = FPaths::ConvertRelativePathToFull(FCSProcHelper::GetUserAssemblyDirectory());

	FCSProcHelper::NormalizeWindowsPathSlashes(UnrealSharpLibraryAssembly);
	FCSProcHelper::NormalizeWindowsPathSlashes(UserWorkingDirectory);

#if WITH_SHIPPED_DOTNET
	CoreClrInstance = MakeUnique<FCoreClrInstance>(CoreClrBinding);

	if (CoreClrInstance->Initialize() != 0)
	{
		CoreClrInstance.Reset();
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to initialize Runtime Host"));
		return false;
	}

	int32 ErrorCode = CoreClrInstance->LoadAssemblyAndGetFunctionPointer(
		*UnrealSharpLibraryAssembly,
		*EntryPointClassName,
		*EntryPointFunctionName,
		reinterpret_cast<void**>(&InitializeUnrealSharp));
	if (ErrorCode != 0)
	{
		UE_LOGFMT(LogUnrealSharp, Fatal, "Failed to load assembly: {0}", ErrorCode);
		CoreClrInstance.Reset();
		return false;
	}
#else
	load_assembly_and_get_function_pointer_fn LoadAssemblyAndGetFunctionPointer = InitializeNativeHost();

	if (!LoadAssemblyAndGetFunctionPointer)
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to initialize Runtime Host. Check logs for more details."));
		return false;
	}

	const int32 ErrorCode = LoadAssemblyAndGetFunctionPointer(PLATFORM_STRING(*UnrealSharpLibraryAssembly),
		PLATFORM_STRING(*EntryPointClassName),
		PLATFORM_STRING(*EntryPointFunctionName),
		UNMANAGEDCALLERSONLY_METHOD,
		nullptr,
		reinterpret_cast<void**>(&InitializeUnrealSharp));

	if (ErrorCode != 0)
	{
		UE_LOGFMT(LogUnrealSharp, Fatal, "Failed to load assembly: {0}", ErrorCode);
		return false;
	}
#endif

	// Entry point to C# to initialize UnrealSharp
	if (!InitializeUnrealSharp(*UserWorkingDirectory,
		*UnrealSharpLibraryAssembly,
		&ManagedPluginsCallbacks,
		(const void*)&FCSBindsManager::GetBoundFunction,
		&FCSManagedCallbacks::ManagedCallbacks))
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to initialize UnrealSharp!"));
		return false;
	}

	return true;
}

#if !WITH_SHIPPED_DOTNET
bool UCSManager::LoadRuntimeHost()
{
	const FString RuntimeHostPath = FCSProcHelper::GetRuntimeHostPath();
	if (!FPaths::FileExists(RuntimeHostPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("Couldn't find Hostfxr.dll"));
		return false;
	}

	RuntimeHost = FPlatformProcess::GetDllHandle(*RuntimeHostPath);
	if (RuntimeHost == nullptr)
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to get the RuntimeHost DLL handle!"));
		return false;
	}

#if defined(_WIN32)
	void* DLLHandle = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("hostfxr_initialize_for_dotnet_command_line"));
	Hostfxr_Initialize_For_Dotnet_Command_Line = static_cast<hostfxr_initialize_for_dotnet_command_line_fn>(DLLHandle);

	DLLHandle = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("hostfxr_initialize_for_runtime_config"));
	Hostfxr_Initialize_For_Runtime_Config = static_cast<hostfxr_initialize_for_runtime_config_fn>(DLLHandle);

	DLLHandle = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("hostfxr_get_runtime_delegate"));
	Hostfxr_Get_Runtime_Delegate = static_cast<hostfxr_get_runtime_delegate_fn>(DLLHandle);

	DLLHandle = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("hostfxr_close"));
	Hostfxr_Close = static_cast<hostfxr_close_fn>(DLLHandle);
#else
	Hostfxr_Initialize_For_Dotnet_Command_Line = (hostfxr_initialize_for_dotnet_command_line_fn)FPlatformProcess::GetDllExport(RuntimeHost, TEXT("hostfxr_initialize_for_dotnet_command_line"));

	Hostfxr_Initialize_For_Runtime_Config = (hostfxr_initialize_for_runtime_config_fn)FPlatformProcess::GetDllExport(RuntimeHost, TEXT("hostfxr_initialize_for_runtime_config"));

	Hostfxr_Get_Runtime_Delegate = (hostfxr_get_runtime_delegate_fn)FPlatformProcess::GetDllExport(RuntimeHost, TEXT("hostfxr_get_runtime_delegate"));

	Hostfxr_Close = (hostfxr_close_fn)FPlatformProcess::GetDllExport(RuntimeHost, TEXT("hostfxr_close"));
#endif

	return Hostfxr_Initialize_For_Dotnet_Command_Line && Hostfxr_Get_Runtime_Delegate && Hostfxr_Close && Hostfxr_Initialize_For_Runtime_Config;
}
#endif

bool UCSManager::LoadAllUserAssemblies()
{
	TArray<FString> UserAssemblyPaths;
	FCSProcHelper::GetAssemblyPathsByLoadOrder(UserAssemblyPaths, true);

	if (UserAssemblyPaths.IsEmpty())
	{
		return true;
	}
	
	for (const FString& UserAssemblyPath : UserAssemblyPaths)
	{
		LoadAssemblyByPath(UserAssemblyPath);
	}

	OnAssembliesLoaded.Broadcast();
	return true;
}

#if WITH_SHIPPED_DOTNET

bool UCSManager::FCoreClrBinding::Initialize()
{
	FString RuntimeHostPath = FCSProcHelper::GetCoreClrDllPath();

#if !PLATFORM_ANDROID
	IPlatformFile& PhysPlatformFile = FPlatformFileManager::Get().GetPlatformPhysical();
	if (!PhysPlatformFile.FileExists(*RuntimeHostPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("Couldn't find coreclr.dll at %s"), *RuntimeHostPath);
		return false;
	}
#endif

	RuntimeHost = FPlatformProcess::GetDllHandle(*RuntimeHostPath);

	if (RuntimeHost == nullptr)
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to get the RuntimeHost DLL handle!"));
		return false;
	}

	void* Func = nullptr;

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_initialize"));
	Coreclr_Initialize = reinterpret_cast<coreclr_initialize_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_set_error_writer"));
	Coreclr_Set_Error_Writer = reinterpret_cast<coreclr_set_error_writer_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_shutdown_2"));
	Coreclr_Shutdown_2 = reinterpret_cast<coreclr_shutdown_2_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_create_delegate"));
	Coreclr_Create_Delegate = reinterpret_cast<coreclr_create_delegate_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_execute_assembly"));
	Coreclr_Execute_Assembly = reinterpret_cast<coreclr_execute_assembly_ptr>(Func);
	
#if WITH_MONO
	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("mono_install_assembly_preload_hook"));
	Mono_Install_Assembly_Preload_Hook = reinterpret_cast<mono_install_assembly_preload_hook_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("mono_assembly_name_get_name"));
	Mono_Assembly_Name_Get_Name = reinterpret_cast<mono_assembly_name_get_name_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("mono_image_open_from_data_full"));
	Mono_Image_Open_From_Data_Full = reinterpret_cast<mono_image_open_from_data_full_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("mono_image_addref"));
	Mono_Image_Addref = reinterpret_cast<mono_image_addref_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("mono_image_close"));
	Mono_Image_Close = reinterpret_cast<mono_image_close_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("mono_assembly_load_from_full"));
	Mono_Assembly_Load_From_Full = reinterpret_cast<mono_assembly_load_from_full_ptr>(Func);
#endif

	return Coreclr_Initialize && Coreclr_Shutdown_2 && Coreclr_Create_Delegate && Coreclr_Execute_Assembly
#if WITH_MONO
		&& Mono_Install_Assembly_Preload_Hook && Mono_Assembly_Name_Get_Name && Mono_Image_Open_From_Data_Full && Mono_Image_Addref && Mono_Image_Close && Mono_Assembly_Load_From_Full
#endif
	;
}

#if WITH_MONO
// https://www.cnblogs.com/eniac1946/p/7485173.html
MonoAssembly* UCSManager::OnMonoAssemblyPreload(MonoAssemblyName* AssemblyName, char** AssembliesPath, void* UserData)
{
	if (AssemblyName == nullptr)
	{
		return nullptr;
	}
	UCSManager& Manager = UCSManager::Get();

	const char* AssemblyNameStr = Manager.CoreClrBinding.Mono_Assembly_Name_Get_Name(AssemblyName);
	FString WideAssemblyName = AssemblyNameStr;

	if (WideAssemblyName.EndsWith(TEXT(".dll")))
	{
		WideAssemblyName.MidInline(0, WideAssemblyName.Len() - 4);
	}

	static const FString SystemCoreAssemblies[] =
	{
		TEXT("System.Private.CoreLib"), // this is a semi-native library and must be used immediately when initializing .NET runtime
	};

	bool bIsSystemCoreAssembly = false;
	for (const FString& KnownAsmName : SystemCoreAssemblies)
	{
		if (WideAssemblyName.Equals(KnownAsmName))
		{
			bIsSystemCoreAssembly = true;
			break;
		}
	}

	FString ExpectedFileLocation;
	TArray<uint8> LoadedImageData;

	if (bIsSystemCoreAssembly)
	{
#if PLATFORM_ANDROID
		static const TCHAR* ArchName =
#if PLATFORM_ANDROID_X64
			TEXT("x86_64")
#elif PLATFORM_ANDROID_ARM64
			TEXT("arm64-v8a")
#elif PLATFORM_ANDROID_X86
			TEXT("x86")
#elif PLATFORM_ANDROID_ARM
			TEXT("armeabi-v7a")
#else
#error Unknown Android platform architecture
#endif
		;

		ExpectedFileLocation = FString::Printf(TEXT("Managed/%s/%s.dll"), ArchName, *WideAssemblyName); // Load the file in `assets` directory in the APK (TODO: if failed, search in more user locations)

		if (!FCSAndroidPlatformHelpers::LoadApkAssetToArray(ExpectedFileLocation, LoadedImageData))
		{
#if !UE_BUILD_SHIPPING
			UE_LOG(LogUnrealSharp, Warning, TEXT("[MonoPreload] Failed to find core assembly '%s' at '%s', skipping"), *WideAssemblyName, *ExpectedFileLocation);
#endif
			return nullptr;
		}
#else
#error Not implemented yet
#endif
	}
	else
	{
#if PLATFORM_ANDROID
		ExpectedFileLocation = FPaths::ProjectContentDir() / FString::Printf(TEXT("Managed/%s.dll"), *WideAssemblyName); // TODO: better searching;

		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
		if (!PlatformFile.FileExists(*ExpectedFileLocation))
		{
#if !UE_BUILD_SHIPPING
			UE_LOG(LogUnrealSharp, Warning, TEXT("[MonoPreload] Failed to find assembly '%s' at '%s', skipping"), *WideAssemblyName, *ExpectedFileLocation);
#endif
			return nullptr;
		}

		if (!FFileHelper::LoadFileToArray(LoadedImageData, *ExpectedFileLocation))
		{
#if !UE_BUILD_SHIPPING
			UE_LOG(LogUnrealSharp, Error, TEXT("[MonoPreload] Failed to load image data '%s' at '%s'"), *WideAssemblyName, *ExpectedFileLocation);
#endif
			return nullptr;
		}
#else
#error Not implemented yet
#endif
	}

	MonoImageOpenStatus ImageOpenStatus = MONO_IMAGE_OK;
	MonoImage* Image = Manager.CoreClrBinding.Mono_Image_Open_From_Data_Full(reinterpret_cast<char*>(LoadedImageData.GetData()), LoadedImageData.Num(), true, &ImageOpenStatus, false);

	if (!(Image != nullptr && ImageOpenStatus == MONO_IMAGE_OK))
	{
#if !UE_BUILD_SHIPPING
		UE_LOG(LogUnrealSharp, Error, TEXT("[MonoPreload] Failed to open image '%s' at '%s', skipping"), *WideAssemblyName, *ExpectedFileLocation);
#endif
		return nullptr;
	}

	// Manager.CoreClrBinding.Mono_Image_Addref(Image);

	MonoAssembly* Assembly = nullptr;
	{
		FString DllName = FString::Printf(TEXT("%s.dll"), *WideAssemblyName);
		Assembly = Manager.CoreClrBinding.Mono_Assembly_Load_From_Full(Image, TCHAR_TO_UTF8(*DllName), &ImageOpenStatus, false);
	}

	if (!(Assembly != nullptr && ImageOpenStatus == MONO_IMAGE_OK))
	{
		Manager.CoreClrBinding.Mono_Image_Close(Image);
#if !UE_BUILD_SHIPPING
		UE_LOG(LogUnrealSharp, Error, TEXT("[MonoPreload] Failed to load assembly '%s' at '%s'"), *WideAssemblyName, *ExpectedFileLocation);
#endif
		return nullptr;
	}

#if !UE_BUILD_SHIPPING
	UE_LOG(LogUnrealSharp, Log, TEXT("[MonoPreload] Loaded assembly '%s' at '%s'"), *WideAssemblyName, *ExpectedFileLocation);
#endif

	return Assembly;
}
#endif

UCSManager::FCoreClrInstance::FCoreClrInstance(const FCoreClrBinding& InBinding)
	: Binding(InBinding)
{
}

UCSManager::FCoreClrInstance::~FCoreClrInstance()
{
	if (IsValid())
	{
		Shutdown();
	}
}

int32 UCSManager::FCoreClrInstance::Initialize()
{
	// https://stackoverflow.com/questions/69817006/what-parameters-to-call-coreclr-initialize-with
	// https://learn.microsoft.com/en-us/dotnet/core/dependency-loading/default-probing
	// https://stackoverflow.com/questions/78419370/embedding-modern-net-mono-in-a-native-application
	// These properties can be accessed in .NET with AppContext class.
	static const char* PropertyNameMapping[] =
	{
		"TRUSTED_PLATFORM_ASSEMBLIES",
		"NATIVE_DLL_SEARCH_DIRECTORIES",
		"PLATFORM_RESOURCE_ROOTS",
		"APP_CONTEXT_BASE_DIRECTORY",
		"APP_PATHS",
		"RUNTIME_IDENTIFIER",
		"DONT_USE_HOST_POLICY_RESOLVER", // custom settings
	};
	constexpr int32 PropertyCount = UE_ARRAY_COUNT(PropertyNameMapping);

	if (Binding.Coreclr_Set_Error_Writer != nullptr)
	{
		Binding.Coreclr_Set_Error_Writer(&FCoreClrInstance::OnError);
	}

#if WITH_MONO
	Binding.Mono_Install_Assembly_Preload_Hook(&UCSManager::OnMonoAssemblyPreload, nullptr);
#endif

	TArray<FAnsiString> PropValueArray;

	{
		const TCHAR* PathDelim = FCSProcHelper::GetPathDelimiter();

		// TRUSTED_PLATFORM_ASSEMBLIES
		{
			TArray<FString> TPABaseDirs;

#if PLATFORM_ANDROID
			{
				TPABaseDirs.Add(TEXT(".")); // "assets" dir in APK
			}
#else
			{
				FString BaseDir = FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDirectory());
				TPABaseDirs.Add(BaseDir);
			}
#endif

			IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
			// DLLs are flattened by default, so no need to recursively find files
			TArray<FString> FoundFiles;

			for (const FString& BaseDir : TPABaseDirs)
			{
				PlatformFile.FindFiles(FoundFiles, *BaseDir, TEXT(".dll"));

				for (FString& FileName : FoundFiles)
				{
					FCSProcHelper::NormalizeWindowsPathSlashes(FileName);
				}
			}

			FString Value = FString::Join(FoundFiles, PathDelim);
			PropValueArray.Add(TCHAR_TO_ANSI(*Value));
		}

		// NATIVE_DLL_SEARCH_DIRECTORIES
		{
			TArray<FString> SearchDirs;

#if PLATFORM_ANDROID
			SearchDirs.Add(TEXT(".")); // "assets" dir in APK
#else
			SearchDirs.Add(FPaths::GetPath(FPlatformProcess::ExecutablePath()));
			SearchDirs.Add(FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDirectory()));
#endif
			// TODO: add other search dirs according to settings

			for (FString& DirName : SearchDirs)
			{
				FCSProcHelper::NormalizeWindowsPathSlashes(DirName);
			}

			FString Value = FString::Join(SearchDirs, PathDelim);
			PropValueArray.Add(TCHAR_TO_ANSI(*Value));
		}

		// PLATFORM_RESOURCE_ROOTS
		{
			TArray<FString> SearchDirs;

			SearchDirs.Add(FPaths::ConvertRelativePathToFull(FCSProcHelper::GetUserAssemblyDirectory()));
#if !PLATFORM_ANDROID
			SearchDirs.Add(FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDirectory()));
#endif

			for (FString& DirName : SearchDirs)
			{
				FCSProcHelper::NormalizeWindowsPathSlashes(DirName);
			}

			FString Value = FString::Join(SearchDirs, PathDelim);
			PropValueArray.Add(TCHAR_TO_ANSI(*Value));
		}

		// APP_CONTEXT_BASE_DIRECTORY
		{
			FString Dir = FPaths::ConvertRelativePathToFull(FCSProcHelper::GetUserAssemblyDirectory());
			FCSProcHelper::NormalizeWindowsPathSlashes(Dir);
			PropValueArray.Add(TCHAR_TO_ANSI(*Dir));
		}

		// APP_PATHS
		{
			TArray<FString> SearchDirs;
			SearchDirs.Add(FPaths::ConvertRelativePathToFull(FCSProcHelper::GetUserAssemblyDirectory()));
#if !PLATFORM_ANDROID
			SearchDirs.Add(FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDirectory()));
#endif

			for (FString& DirName : SearchDirs)
			{
				FCSProcHelper::NormalizeWindowsPathSlashes(DirName);
			}

			FString Value = FString::Join(SearchDirs, PathDelim);
			PropValueArray.Add(TCHAR_TO_ANSI(*Value));
		}

		// RUNTIME_IDENTIFIER
		PropValueArray.Add(TCHAR_TO_ANSI(FCSProcHelper::GetRuntimeIdentifier()));

		// DONT_USE_HOST_POLICY_RESOLVER
		{
			const ANSICHAR* Value = "true";
			PropValueArray.Add(Value);
		}
	}

	check(PropValueArray.Num() == PropertyCount);
	
	TArray<const ANSICHAR*> RawPropValuePtrs;
	RawPropValuePtrs.Reserve(PropertyCount);

	for (const FAnsiString& PropValue : PropValueArray)
	{
		const ANSICHAR* PropValuePtr = *PropValue;
		RawPropValuePtrs.Add(PropValuePtr);
	}

	FString ExePath;
#if PLATFORM_ANDROID
	ExePath = TEXT("");
#else
	ExePath = FPlatformProcess::ExecutablePath();
#endif
	int32 HR = Binding.Coreclr_Initialize(
		TCHAR_TO_ANSI(*ExePath),
		"UnrealSharpDomain0",
		PropertyCount,
		PropertyNameMapping,
		RawPropValuePtrs.GetData(),
		&HostHandle,
		&DomainId
	);

	if (HR == 0)
	{
		bIsInitialized = true;
	}
	else
	{
		HostHandle = nullptr;
		DomainId = 0;
	}

#if !UE_BUILD_SHIPPING
	UE_LOG(LogUnrealSharp, Log, TEXT("CoreCLR initialization returned: %d, HostHandle: 0x%p, DomainID: %u"), HR, HostHandle, DomainId);
#endif

	return HR;
}

int32 UCSManager::FCoreClrInstance::Shutdown()
{
	if (!IsValid())
	{
		return 0;
	}

	int32 ExitCode = 0;
	int32 HR = Binding.Coreclr_Shutdown_2(HostHandle, DomainId, &ExitCode);

	HostHandle = nullptr;
	DomainId = 0;
	bIsInitialized = false;

	return HR;
}

int32 UCSManager::FCoreClrInstance::LoadAssemblyAndGetFunctionPointer(const TCHAR* AssemblyPath, const TCHAR* TypeName, const TCHAR* MethodName, void** OutDelegate) const
{
	if (!IsValid())
	{
		return -1;
	}

 	FString AssumedAssemblyName = FPaths::GetBaseFilename(AssemblyPath);

#if !UE_BUILD_SHIPPING
 	UE_LOG(LogUnrealSharp, Log, TEXT("Loading assembly delegate: %s, %s, %s"), *AssumedAssemblyName, TypeName, MethodName);
#endif

	return Binding.Coreclr_Create_Delegate(HostHandle, DomainId, TCHAR_TO_ANSI(*AssumedAssemblyName), TCHAR_TO_ANSI(TypeName), TCHAR_TO_ANSI(MethodName), OutDelegate);
}

void UCSManager::FCoreClrInstance::OnError(const char* Message)
{
	FString Msg = ANSI_TO_TCHAR(Message);
	UE_LOG(LogUnrealSharp, Error, TEXT("[CoreClr] %s"), *Msg);
}

#endif

void UCSManager::NotifyUObjectDeleted(const UObjectBase* Object, int32 Index)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UCSManager::NotifyUObjectDeleted);

	TSharedPtr<FGCHandle> Handle;
	if (!ManagedObjectHandles.RemoveAndCopyValueByHash(Index, Index, Handle))
	{
		return;
	}

	UCSAssembly* Assembly = FindOwningAssembly(Object->GetClass());
	if (!IsValid(Assembly))
	{
		FString ObjectName = Object->GetFName().ToString();
		FString ClassName = Object->GetClass()->GetFName().ToString();
		UE_LOG(LogUnrealSharp, Error, TEXT("Failed to find owning assembly for object %s with class %s. Will cause managed memory leak."), *ObjectName, *ClassName);
		return;
	}

	TSharedPtr<const FGCHandle> AssemblyHandle = Assembly->GetManagedAssemblyHandle();
	Handle->Dispose(AssemblyHandle->GetHandle());

    TMap<uint32, TSharedPtr<FGCHandle>>* FoundHandles = ManagedInterfaceWrappers.FindByHash(Index, Index);
	if (FoundHandles == nullptr)
	{
		return;
	}

	for (auto &[Key, Value] : *FoundHandles)
	{
		Value->Dispose(AssemblyHandle->GetHandle());
	}
	
	FoundHandles->Empty();
	ManagedInterfaceWrappers.Remove(Index);
}

void UCSManager::OnModulesChanged(FName InModuleName, EModuleChangeReason InModuleChangeReason)
{
	if (InModuleChangeReason != EModuleChangeReason::ModuleLoaded)
	{
		return;
	}

	TryInitializeDynamicSubsystems();
}

void UCSManager::TryInitializeDynamicSubsystems()
{
	// Try to activate Editor/EngineSubsystems
	for (int32 i = PendingDynamicSubsystemClasses.Num() - 1; i >= 0; --i)
	{
		TSubclassOf<UDynamicSubsystem> SubsystemClass = PendingDynamicSubsystemClasses[i];
		if (!IsValid(SubsystemClass))
		{
			UE_LOG(LogUnrealSharp, Warning, TEXT("Tried to activate an invalid dynamic subsystem class"));
			PendingDynamicSubsystemClasses.RemoveAt(i);
			continue;
		}

		FSubsystemCollectionBase::ActivateExternalSubsystem(SubsystemClass);

		// Unfortunately no better way to check if the subsystems actually registered.
		{
			if (SubsystemClass->IsChildOf(UEngineSubsystem::StaticClass()))
			{
				if (IsValid(GEngine) && GEngine->GetEngineSubsystemBase(SubsystemClass.Get()))
				{
					PendingDynamicSubsystemClasses.RemoveAt(i);
				}
			}
#if WITH_EDITOR
			else if (SubsystemClass->IsChildOf(UEditorSubsystem::StaticClass()))
			{
				if (IsValid(GEditor) && GEditor->GetEditorSubsystemBase(SubsystemClass.Get()))
				{
					PendingDynamicSubsystemClasses.RemoveAt(i);
				}
			}
#endif
		}
	}
}

#if !WITH_SHIPPED_DOTNET
load_assembly_and_get_function_pointer_fn UCSManager::InitializeNativeHost() const
{
#if WITH_EDITOR
	FString DotNetPath = FCSProcHelper::GetDotNetDirectory();
#else
	FString DotNetPath = FCSProcHelper::GetPluginAssembliesPath();
#endif

	if (!FPaths::DirectoryExists(DotNetPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("Dotnet directory does not exist at: %s"), *DotNetPath);
		return nullptr;
	}

	FString RuntimeHostPath =  FCSProcHelper::GetRuntimeHostPath();
	if (!FPaths::FileExists(RuntimeHostPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("Runtime host path does not exist at: %s"), *RuntimeHostPath);
		return nullptr;
	}

	UE_LOG(LogUnrealSharp, Log, TEXT("DotNetPath: %s"), *DotNetPath);
	UE_LOG(LogUnrealSharp, Log, TEXT("RuntimeHostPath: %s"), *RuntimeHostPath);

	hostfxr_initialize_parameters InitializeParameters;
	InitializeParameters.dotnet_root = PLATFORM_STRING(*DotNetPath);
	InitializeParameters.host_path = PLATFORM_STRING(*RuntimeHostPath);
	InitializeParameters.size = sizeof(hostfxr_initialize_parameters);

	hostfxr_handle HostFXR_Handle = nullptr;
	int32 ErrorCode = 0;
#if WITH_EDITOR
	FString RuntimeConfigPath = FCSProcHelper::GetRuntimeConfigPath();

	if (!FPaths::FileExists(RuntimeConfigPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("No runtime config found"));
		return nullptr;
	}
#if defined(_WIN32)
	ErrorCode = Hostfxr_Initialize_For_Runtime_Config(PLATFORM_STRING(*RuntimeConfigPath), &InitializeParameters, &HostFXR_Handle);
#else
	ErrorCode = Hostfxr_Initialize_For_Runtime_Config(PLATFORM_STRING(*RuntimeConfigPath), nullptr, &HostFXR_Handle);
#endif

#else
	FString PluginAssemblyPath = FCSProcHelper::GetUnrealSharpPluginsPath();

	if (!FPaths::FileExists(PluginAssemblyPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("UnrealSharp.Plugins.dll does not exist at: %s"), *PluginAssemblyPath);
		return nullptr;
	}

	std::vector Args { PLATFORM_STRING(*PluginAssemblyPath) };

#if defined(_WIN32)
	ErrorCode = Hostfxr_Initialize_For_Dotnet_Command_Line(Args.size(), Args.data(), &InitializeParameters, &HostFXR_Handle);
#else
	ErrorCode = Hostfxr_Initialize_For_Dotnet_Command_Line(Args.size(), const_cast<const char**>(Args.data()), &InitializeParameters, &HostFXR_Handle);
#endif

#endif

	if (ErrorCode != 0)
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("hostfxr_initialize_for_runtime_config failed with code: %d"), ErrorCode);
		return nullptr;
	}

	void* LoadAssemblyAndGetFunctionPointer = nullptr;
	ErrorCode = Hostfxr_Get_Runtime_Delegate(HostFXR_Handle, hdt_load_assembly_and_get_function_pointer, &LoadAssemblyAndGetFunctionPointer);
	Hostfxr_Close(HostFXR_Handle);

	if (ErrorCode != 0 || !LoadAssemblyAndGetFunctionPointer)
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("hostfxr_get_runtime_delegate failed with code: %d"), ErrorCode);
		return nullptr;
	}

	return (load_assembly_and_get_function_pointer_fn)LoadAssemblyAndGetFunctionPointer;
}
#endif

UCSAssembly* UCSManager::LoadAssemblyByPath(const FString& AssemblyPath, bool bIsCollectible)
{
	if (!FPaths::FileExists(AssemblyPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("Assembly path does not exist: %s"), *AssemblyPath);
		return nullptr;
	}

	FString AssemblyName = FPaths::GetBaseFilename(AssemblyPath);
	UCSAssembly* ExistingAssembly = FindAssembly(FName(*AssemblyName));
	
	if (IsValid(ExistingAssembly) && ExistingAssembly->IsValidAssembly())
	{
		UE_LOGFMT(LogUnrealSharp, Display, "Assembly {AssemblyName} is already loaded.", *AssemblyName);
		return ExistingAssembly;
	}
	
	UCSAssembly* NewAssembly = NewObject<UCSAssembly>(this, *AssemblyName);
	NewAssembly->SetAssemblyPath(AssemblyPath);
	
	LoadedAssemblies.Add(NewAssembly->GetAssemblyName(), NewAssembly);

	if (!NewAssembly->LoadAssembly(bIsCollectible))
	{
		return nullptr;
	}

	OnManagedAssemblyLoaded.Broadcast(NewAssembly->GetAssemblyName());

	UE_LOGFMT(LogUnrealSharp, Display, "Successfully loaded AssemblyHandle with path {AssemblyPath}.", *AssemblyPath);
	return NewAssembly;
}

UCSAssembly* UCSManager::LoadUserAssemblyByName(const FName AssemblyName, bool bIsCollectible)
{
	FString AssemblyPath = FPaths::Combine(FCSProcHelper::GetUserAssemblyDirectory(), AssemblyName.ToString() + ".dll");
	return LoadAssemblyByPath(AssemblyPath, bIsCollectible);
}

UCSAssembly* UCSManager::LoadPluginAssemblyByName(const FName AssemblyName, bool bIsCollectible)
{
	FString AssemblyPath = FPaths::Combine(FCSProcHelper::GetPluginAssembliesPath(), AssemblyName.ToString() + ".dll");
	return LoadAssemblyByPath(AssemblyPath, bIsCollectible);
}

UCSAssembly* UCSManager::FindOwningAssembly(UClass* Class)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UCSManager::FindOwningAssembly);
	
	if (ICSManagedTypeInterface* ManagedType = FCSClassUtilities::GetManagedType(Class))
	{
		// Fast access to the owning assembly for managed types.
		return ManagedType->GetOwningAssembly();
	}

	Class = FCSClassUtilities::GetFirstNativeClass(Class);
	uint32 ClassID = Class->GetUniqueID();
	TObjectPtr<UCSAssembly> Assembly = NativeClassToAssemblyMap.FindOrAddByHash(ClassID, ClassID);

	if (IsValid(Assembly))
	{
		return Assembly;
	}

	// Slow path for native classes. This runs once per new native class.
	FCSFieldName ClassName = FCSFieldName(Class);

	for (TPair<FName, TObjectPtr<UCSAssembly>>& LoadedAssembly : LoadedAssemblies)
	{
		TSharedPtr<FGCHandle> TypeHandle = LoadedAssembly.Value->TryFindTypeHandle(ClassName);

		if (!TypeHandle.IsValid() || TypeHandle->IsNull())
		{
			continue;
		}

		Assembly = LoadedAssembly.Value;
		break;
	}

	return Assembly;
}

FGCHandle UCSManager::FindManagedObject(const UObject* Object)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(UCSManager::FindManagedObject);

	if (!IsValid(Object))
	{
		return FGCHandle::Null();
	}

	uint32 ObjectID = Object->GetUniqueID();
	if (TSharedPtr<FGCHandle>* FoundHandle = ManagedObjectHandles.FindByHash(ObjectID, ObjectID))
	{
#if WITH_EDITOR
		// During full hot reload only the managed objects are GCd as we reload the assemblies.
		// So the C# counterpart can be invalid even if the handle can be found, so we need to create a new one.
		TSharedPtr<FGCHandle> HandlePtr = *FoundHandle;
		if (HandlePtr.IsValid() && !HandlePtr->IsNull())
		{
			return *HandlePtr;
		}
#else
		return **FoundHandle;
#endif
	}

	// No existing handle found, we need to create a new managed object.
	UCSAssembly* OwningAssembly = FindOwningAssembly(Object->GetClass());
	if (!IsValid(OwningAssembly))
	{
		UE_LOGFMT(LogUnrealSharp, Error, "Failed to find assembly for {0}", *Object->GetName());
		return FGCHandle::Null();
	}

	return *OwningAssembly->CreateManagedObject(Object);
}

FGCHandle UCSManager::FindOrCreateManagedInterfaceWrapper(UObject* Object, UClass* InterfaceClass)
{
	if (!Object->GetClass()->ImplementsInterface(InterfaceClass))
	{
		return FGCHandle::Null();
	}

	// No existing handle found, we need to create a new managed object.
	UCSAssembly* OwningAssembly = FindOwningAssembly(InterfaceClass);
	if (!IsValid(OwningAssembly))
	{
		UE_LOGFMT(LogUnrealSharp, Error, "Failed to find assembly for {0}", *InterfaceClass->GetName());
		return FGCHandle::Null();
	}
	
	TSharedPtr<FGCHandle> FoundHandle = OwningAssembly->FindOrCreateManagedInterfaceWrapper(Object, InterfaceClass);
	if (!FoundHandle.IsValid())
	{
		return FGCHandle::Null();
	}

	return *FoundHandle;
}
