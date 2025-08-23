#include "CSManager.h"
#include "CSManagedGCHandle.h"
#include "CSAssembly.h"
#include "UnrealSharpCore.h"
#include "Export/FunctionsExporter.h"
#include "TypeGenerator/CSClass.h"
#include "TypeGenerator/Register/CSGeneratedClassBuilder.h"
#include "Misc/Paths.h"
#include "Misc/App.h"
#include "UObject/Object.h"
#include "Misc/MessageDialog.h"
#include "Engine/Blueprint.h"
#include "UnrealSharpProcHelper/CSProcHelper.h"
#include <vector>

#include "CSNamespace.h"
#include "Logging/StructuredLog.h"
#include "TypeGenerator/Factories/CSPropertyFactory.h"

#ifdef _WIN32
	#define PLATFORM_STRING(string) string
#elif defined(__unix__)
	#define PLATFORM_STRING(string) TCHAR_TO_ANSI(string)
#elif defined(__APPLE__)
	#define PLATFORM_STRING(string) TCHAR_TO_ANSI(string)
#endif

UCSManager* UCSManager::Instance = nullptr;

UCSManager& UCSManager::GetOrCreate()
{
	if (!Instance)
	{
		Instance = NewObject<UCSManager>(GetTransientPackage(), TEXT("CSManager"), RF_Public | RF_MarkAsRootSet);
		Instance->Initialize();
	}

	return *Instance;
}

UCSManager& UCSManager::Get()
{
	return *Instance;
}

void UCSManager::Shutdown()
{
	Instance = nullptr;
}

UPackage* UCSManager::FindManagedPackage(const FCSNamespace Namespace)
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

void UCSManager::ForEachManagedPackage(const TFunction<void(UPackage*)>& Callback) const
{
	for (UPackage* Package : AllPackages)
	{
		Callback(Package);
	}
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

bool UCSManager::IsManagedPackage(const UPackage* Package) const
{
	return AllPackages.Contains(Package);
}

bool UCSManager::IsManagedField(const UObject* Field) const
{
	return IsManagedPackage(Field->GetOutermost());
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
			"Right-click on the .uproject file and select \"Generate Visual Studio project files\" to compile.\n"
		), *FullPath);
		FMessageDialog::Open(EAppMsgType::Ok, FText::FromString(DialogText));
		return;
	}
	
	TArray<FString> UserAssemblyPaths;
	FCSProcHelper::GetAllUserAssemblyPaths(UserAssemblyPaths);

	// Compile the C# project for any changes done outside the editor.
	if (!UserAssemblyPaths.IsEmpty() && !FApp::IsUnattended() && !FCSProcHelper::InvokeUnrealSharpBuildTool(BUILD_ACTION_BUILD_WEAVE))
	{
		Initialize();
		return;
	}
#endif

	// Initialize the C# runtime.
	if (!InitializeRuntime())
	{
		return;
	}

	GlobalUnrealSharpPackage = FindManagedPackage(FCSNamespace(TEXT("UnrealSharp")));

	// Initialize the property factory. This is used to create properties for managed structs/classes/functions.
	FCSPropertyFactory::Initialize();

	// Try to load the user assembly, can be null when the project is first created.
	LoadUserAssemblies();
}

bool UCSManager::InitializeRuntime()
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
	load_assembly_and_get_function_pointer_fn LoadAssemblyAndGetFunctionPointer;
	
#if WITH_EDITOR
	LoadAssemblyAndGetFunctionPointer = InitializeHostfxr();
#else
	LoadAssemblyAndGetFunctionPointer = InitializeHostfxrSelfContained();
#endif
	
	if (!LoadAssemblyAndGetFunctionPointer)
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to initialize Runtime Host"));
		return false;
	}

	// Load assembly and get function pointer.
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

	if (InitializeUnrealSharp == nullptr)
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to create function pointer for function '%s' in '%s'!"), *EntryPointFunctionName, *EntryPointClassName);
		return false;
	}

	// Entry point to C# to initialize UnrealSharp
	if (!InitializeUnrealSharp(*UserWorkingDirectory,
		*UnrealSharpLibraryAssembly,
		&ManagedPluginsCallbacks,
		&FCSManagedCallbacks::ManagedCallbacks,
		(const void*)&UFunctionsExporter::StartExportingAPI))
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

bool UCSManager::LoadUserAssemblies()
{
	TArray<FString> UserAssemblyPaths;
	FCSProcHelper::GetAllUserAssemblyPaths(UserAssemblyPaths);

	if (UserAssemblyPaths.IsEmpty())
	{
		return true;
	}

	for (const FString& UserAssemblyPath : UserAssemblyPaths)
	{
		if (!LoadAssemblyByPath(UserAssemblyPath))
		{
			UE_LOG(LogUnrealSharp, Error, TEXT("Failed to load plugin %s!"), *UserAssemblyPath);
			return false;
		}
	}

	OnAssembliesLoaded.Broadcast();
	return true;
}

#if WITH_SHIPPED_DOTNET

bool UCSManager::FCoreClrBinding::Initialize()
{
	FString RuntimeHostPath = FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDllPath());

	if (!FPaths::FileExists(RuntimeHostPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("Couldn't find coreclr.dll at %s"), *RuntimeHostPath);
		return false;
	}

	RuntimeHost = FPlatformProcess::GetDllHandle(*RuntimeHostPath);

	if (RuntimeHost == nullptr)
	{
		UE_LOG(LogUnrealSharp, Fatal, TEXT("Failed to get the RuntimeHost DLL handle!"));
		return false;
	}

	void* Func = nullptr;

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_initialize"));
	Coreclr_Initialize = static_cast<coreclr_initialize_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_set_error_writer"));
	Coreclr_Set_Error_Writer = static_cast<coreclr_set_error_writer_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_shutdown_2"));
	Coreclr_Shutdown_2 = static_cast<coreclr_shutdown_2_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_create_delegate"));
	Coreclr_Create_Delegate = static_cast<coreclr_create_delegate_ptr>(Func);

	Func = FPlatformProcess::GetDllExport(RuntimeHost, TEXT("coreclr_execute_assembly"));
	Coreclr_Execute_Assembly = static_cast<coreclr_execute_assembly_ptr>(Func);

	return Coreclr_Initialize && Coreclr_Shutdown_2 && Coreclr_Create_Delegate && Coreclr_Execute_Assembly;
}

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
	};
	constexpr int32 PropertyCount = UE_ARRAY_COUNT(PropertyNameMapping);

	if (Binding.Coreclr_Set_Error_Writer != nullptr)
	{
		Binding.Coreclr_Set_Error_Writer(&FCoreClrInstance::OnError);
	}

	TArray<FAnsiString> PropValueArray;

	{
		const TCHAR* PathDelim = FCSProcHelper::GetPathDelimiter();

		// TRUSTED_PLATFORM_ASSEMBLIES
		{
			FString BaseDir = FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDirectory());

			IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
			// DLLs are flattened by default, so no need to recursively find files
			TArray<FString> FoundFiles;
			PlatformFile.FindFiles(FoundFiles, *BaseDir, TEXT(".dll"));

			for (FString& FileName : FoundFiles)
			{
				FCSProcHelper::NormalizeWindowsPathSlashes(FileName);
			}

			FString Value = FString::Join(FoundFiles, PathDelim);
			PropValueArray.Add(TCHAR_TO_ANSI(*Value));
		}

		// NATIVE_DLL_SEARCH_DIRECTORIES
		{
			TArray<FString> SearchDirs;

			SearchDirs.Add(FPaths::GetPath(FPlatformProcess::ExecutablePath()));
			SearchDirs.Add(FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDirectory()));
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
			SearchDirs.Add(FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDirectory()));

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
			SearchDirs.Add(FPaths::ConvertRelativePathToFull(FCSProcHelper::GetCoreClrDirectory()));

			for (FString& DirName : SearchDirs)
			{
				FCSProcHelper::NormalizeWindowsPathSlashes(DirName);
			}

			FString Value = FString::Join(SearchDirs, PathDelim);
			PropValueArray.Add(TCHAR_TO_ANSI(*Value));
		}

		// RUNTIME_IDENTIFIER
		PropValueArray.Add(TCHAR_TO_ANSI(FCSProcHelper::GetRuntimeIdentifier()));
	}

	check(PropValueArray.Num() == PropertyCount);
	
	TArray<const ANSICHAR*> RawPropValuePtrs;
	RawPropValuePtrs.Reserve(PropertyCount);

	for (const FAnsiString& PropValue : PropValueArray)
	{
		const ANSICHAR* PropValuePtr = *PropValue;
		RawPropValuePtrs.Add(PropValuePtr);
	}

	FString ExePath = FPlatformProcess::ExecutablePath();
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

#else

load_assembly_and_get_function_pointer_fn UCSManager::InitializeHostfxr() const
{
	hostfxr_handle HostFXR_Handle = nullptr;
	FString RuntimeConfigPath =  FCSProcHelper::GetRuntimeConfigPath();

	if (!FPaths::FileExists(RuntimeConfigPath))
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("No runtime config found"));
		return nullptr;
	}

	FString DotNetPath = FCSProcHelper::GetDotNetDirectory();
	FString RuntimeHostPath =  FCSProcHelper::GetRuntimeHostPath();

	UE_LOG(LogUnrealSharp, Log, TEXT("DotNetPath: %s"), *DotNetPath);
	UE_LOG(LogUnrealSharp, Log, TEXT("RuntimeHostPath: %s"), *RuntimeHostPath);

#if defined(_WIN32)
	hostfxr_initialize_parameters InitializeParameters;
	InitializeParameters.dotnet_root = PLATFORM_STRING(*DotNetPath);
	InitializeParameters.host_path = PLATFORM_STRING(*RuntimeHostPath);
	
	int32 ErrorCode = Hostfxr_Initialize_For_Runtime_Config(PLATFORM_STRING(*RuntimeConfigPath), &InitializeParameters, &HostFXR_Handle);
#else
	int32 ErrorCode = Hostfxr_Initialize_For_Runtime_Config(PLATFORM_STRING(*RuntimeConfigPath), nullptr, &HostFXR_Handle);
#endif
	
	if (ErrorCode != 0)
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("hostfxr_initialize_for_runtime_config failed with code: %d"), ErrorCode);
		return nullptr;
	}

	void* LoadAssemblyAndGetFunctionPointer = nullptr;
	ErrorCode = Hostfxr_Get_Runtime_Delegate(HostFXR_Handle, hdt_load_assembly_and_get_function_pointer, &LoadAssemblyAndGetFunctionPointer);

	Hostfxr_Close(HostFXR_Handle);

	if (ErrorCode != 0 || LoadAssemblyAndGetFunctionPointer == nullptr)
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("hostfxr_get_runtime_delegate failed with code: %d"), ErrorCode);
		return nullptr;
	}

#if defined(_WIN32)
	return static_cast<load_assembly_and_get_function_pointer_fn>(LoadAssemblyAndGetFunctionPointer);
#else
	return (load_assembly_and_get_function_pointer_fn)LoadAssemblyAndGetFunctionPointer;
#endif
}

load_assembly_and_get_function_pointer_fn UCSManager::InitializeHostfxrSelfContained() const
{
	FString MainAssemblyPath = FPaths::ConvertRelativePathToFull(FCSProcHelper::GetUnrealSharpPluginsPath());
	std::vector Args { PLATFORM_STRING(*MainAssemblyPath) };
	
	hostfxr_handle HostFXR_Handle = nullptr;
	FString DotNetPath = FCSProcHelper::GetPluginAssembliesPath();
	FString RuntimeHostPath =  FCSProcHelper::GetRuntimeHostPath();

	hostfxr_initialize_parameters InitializeParameters;
	InitializeParameters.dotnet_root = PLATFORM_STRING(*DotNetPath);
	InitializeParameters.host_path = PLATFORM_STRING(*RuntimeHostPath);
	
#if defined(_WIN32)
	int ReturnCode = Hostfxr_Initialize_For_Dotnet_Command_Line(Args.size(), Args.data(), &InitializeParameters, &HostFXR_Handle);
#else
	int ReturnCode = Hostfxr_Initialize_For_Dotnet_Command_Line(Args.size(), const_cast<const char**>(Args.data()), &InitializeParameters, &HostFXR_Handle);
#endif
	
	if (ReturnCode != 0 || HostFXR_Handle == nullptr)
	{
		Hostfxr_Close(HostFXR_Handle);
	}

	void* Load_Assembly_And_Get_Function_Pointer = nullptr;
	ReturnCode = Hostfxr_Get_Runtime_Delegate(HostFXR_Handle, hdt_load_assembly_and_get_function_pointer, &Load_Assembly_And_Get_Function_Pointer);
	
	if (ReturnCode != 0 || Load_Assembly_And_Get_Function_Pointer == nullptr)
	{
		UE_LOG(LogUnrealSharp, Error, TEXT("hostfxr_get_runtime_delegate failed with code: %d"), ReturnCode);
	}

	Hostfxr_Close(HostFXR_Handle);

#if defined(_WIN32)
	return static_cast<load_assembly_and_get_function_pointer_fn>(Load_Assembly_And_Get_Function_Pointer);
#else
	return (load_assembly_and_get_function_pointer_fn)Load_Assembly_And_Get_Function_Pointer;
#endif
}

#endif

TSharedPtr<FCSAssembly> UCSManager::LoadAssemblyByPath(const FString& AssemblyPath, bool bIsCollectible)
{
	TSharedPtr<FCSAssembly> NewAssembly = MakeShared<FCSAssembly>(AssemblyPath);
	LoadedAssemblies.Add(NewAssembly->GetAssemblyName(), NewAssembly);
	
	if (!NewAssembly->LoadAssembly(bIsCollectible))
	{
		return nullptr;
	}
	
	OnManagedAssemblyLoaded.Broadcast(NewAssembly->GetAssemblyName());
 
	UE_LOG(LogUnrealSharp, Display, TEXT("Successfully loaded AssemblyHandle with path %s."), *AssemblyPath);
	return NewAssembly;
}

TSharedPtr<FCSAssembly> UCSManager::LoadUserAssemblyByName(const FName AssemblyName, bool bIsCollectible)
{
	FString AssemblyPath = FPaths::Combine(FCSProcHelper::GetUserAssemblyDirectory(), AssemblyName.ToString() + ".dll");
	return LoadAssemblyByPath(AssemblyPath, bIsCollectible);
}

TSharedPtr<FCSAssembly> UCSManager::LoadPluginAssemblyByName(const FName AssemblyName, bool bIsCollectible)
{
	FString AssemblyPath = FPaths::Combine(FCSProcHelper::GetPluginAssembliesPath(), AssemblyName.ToString() + ".dll");
	return LoadAssemblyByPath(AssemblyPath, bIsCollectible);
}

TSharedPtr<FCSAssembly> UCSManager::FindOwningAssembly(const UObject* Object) const
{
	return FindOwningAssembly(Object->GetClass());
}

TSharedPtr<FCSAssembly> UCSManager::FindAssembly(const FName AssemblyName) const
{
	TSharedPtr<FCSAssembly> Assembly = LoadedAssemblies.FindRef(AssemblyName);
	return Assembly;
}

TSharedPtr<FCSAssembly> UCSManager::FindOrLoadAssembly(const FName AssemblyName)
{
	if (TSharedPtr<FCSAssembly> Assembly = FindAssembly(AssemblyName))
	{
		return Assembly;
	}
	
	return LoadUserAssemblyByName(AssemblyName);
}

TSharedPtr<FCSAssembly> UCSManager::FindOwningAssembly(UClass* Class) const
{
	if (UCSClass* FirstManagedClass = FCSGeneratedClassBuilder::GetFirstManagedClass(Class))
	{
		// Fast access to the owning assembly for managed classes.
		return FirstManagedClass->GetOwningAssembly();
	}

	// Slow path for native classes.
	for (const TTuple<FName, TSharedPtr<FCSAssembly>>& Assembly : LoadedAssemblies)
	{
		TSharedPtr<FGCHandle> TypeHandle = Assembly.Value->TryFindTypeHandle(Class);
		if (TypeHandle.IsValid() && !TypeHandle->IsNull())
		{
			return Assembly.Value;
		}
	}

	return nullptr;
}

FGCHandle UCSManager::FindManagedObject(UObject* Object) const
{
	if (!IsValid(Object))
	{
		return FGCHandle();
	}
	
	TSharedPtr<FCSAssembly> OwningAssembly = FindOwningAssembly(Object);

	if (!OwningAssembly.IsValid())
	{
		return FGCHandle();
	}
	
	return OwningAssembly->FindManagedObject(Object);
}