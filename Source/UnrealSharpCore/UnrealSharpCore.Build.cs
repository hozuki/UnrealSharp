using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using UnrealBuildTool;

public class UnrealSharpCore : ModuleRules
{
	private readonly string _managedPath;
	private readonly string _managedBinariesPath;
	private readonly string _engineGluePath;
	
	public UnrealSharpCore(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		_managedPath = Path.Combine(PluginDirectory, "Managed");
		_managedBinariesPath = Path.Combine(PluginDirectory, "Binaries", "Managed");
		_engineGluePath = Path.Combine(_managedPath, "UnrealSharp", "UnrealSharp", "Generated");
		
		PublicDefinitions.Add("GENERATED_GLUE_PATH=" + _engineGluePath.Replace("\\","/"));
		PublicDefinitions.Add("PLUGIN_PATH=" + PluginDirectory.Replace("\\","/"));
		PublicDefinitions.Add("BUILDING_EDITOR=" + (Target.bBuildEditor ? "1" : "0"));
		
		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"UnrealSharpProcHelper",
			}
			);
		
		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"CoreUObject",
				"Engine",
				"ApplicationCore",
				"Slate",
				"SlateCore", 
				"Boost", 
				"XmlParser",
				"Json", 
				"Projects",
				"UMG", 
				"DeveloperSettings",
				"EnhancedInput", 
				"UnrealSharpUtilities",
				"GameplayTags", 
				"AIModule",
				"UnrealSharpBinds",
				"FieldNotification",
				"InputCore",
			}
			);

        PublicIncludePaths.AddRange(new string[] { ModuleDirectory });
        PublicDefinitions.Add("ForceAsEngineGlue=1");

        IncludeDotNetHeaders();

		if (Target.bBuildEditor)
		{
			PrivateDependencyModuleNames.AddRange(new string[]
			{
				"UnrealEd", 
				"EditorSubsystem",
				"BlueprintGraph",
				"BlueprintEditorLibrary"
			});
			
			PublishSolution(Path.Combine(_managedPath, "UnrealSharpPrograms"));
		}
		
		if (Target.bGenerateProjectFiles && Directory.Exists(_engineGluePath))
		{
			PublishSolution(Path.Combine(_managedPath, "UnrealSharp"));
		}
		
		AddPlatformDotnetRuntimeLibraries(Target);
	}
	
	private void IncludeDotNetHeaders()
	{
		PublicSystemIncludePaths.Add(Path.Combine(_managedPath, "DotNetRuntime", "inc"));
	}
	
	public static string FindDotNetExecutable()
	{
		const string DOTNET_WIN = "dotnet.exe";
		const string DOTNET_UNIX = "dotnet";

		string dotnetExe = OperatingSystem.IsWindows() ? DOTNET_WIN : DOTNET_UNIX;

		string pathVariable = Environment.GetEnvironmentVariable("PATH");
    
		if (pathVariable == null)
		{
			return null;
		}
    
		string[] paths = pathVariable.Split(Path.PathSeparator);
    
		foreach (string path in paths)
		{
			// This is a hack to avoid using the dotnet.exe from the Unreal Engine installation directory.
			// Can't use the dotnet.exe from the Unreal Engine installation directory because it's .NET 6.0
			if (!path.Contains(@"\dotnet\"))
			{
				continue;
			}
			
			var dotnetExePath = Path.Combine(path, dotnetExe);
			
			if (File.Exists(dotnetExePath))
			{
				return dotnetExePath;
			}
		}

		if ( OperatingSystem.IsMacOS() ) 
		{
			if (File.Exists("/usr/local/share/dotnet/dotnet")) 
			{
				return "/usr/local/share/dotnet/dotnet";
			}
			if (File.Exists("/opt/homebrew/bin/dotnet")) 
			{
				return "/opt/homebrew/bin/dotnet";
			}
		}

		throw new Exception($"Couldn't find {dotnetExe} in PATH!");
	}

	void PublishSolution(string projectRootDirectory)
	{
		if (!Directory.Exists(projectRootDirectory))
		{
			throw new Exception($"Couldn't find project root directory: {projectRootDirectory}");
		}

        Console.WriteLine($"Start publish solution: {projectRootDirectory}");

        string dotnetPath = FindDotNetExecutable();
		
		Process process = new Process();
		process.StartInfo.FileName = dotnetPath;
		process.StartInfo.WorkingDirectory = projectRootDirectory;
		
		process.StartInfo.ArgumentList.Add("publish");
		process.StartInfo.ArgumentList.Add($"\"{projectRootDirectory}\"");
		
		process.StartInfo.ArgumentList.Add($"-p:PublishDir=\"{_managedBinariesPath}\"");
		
		process.Start();
		process.WaitForExit();
		
		if (process.ExitCode != 0)
		{
			Console.WriteLine($"Failed to publish solution: {projectRootDirectory}");
		}
	}

	void AddPlatformDotnetRuntimeLibraries(ReadOnlyTargetRules target)
	{
		if (target.Platform == UnrealTargetPlatform.Android)
		{
			AddAndroidDotnetRuntimeLibraries(target);
		}
	}

	void AddAndroidDotnetRuntimeLibraries(ReadOnlyTargetRules target)
	{
		// https://www.cnblogs.com/shiroe/p/15511343.html
		// https://blog.csdn.net/weixin_41364246/article/details/133880323
		
		// https://forums.unrealengine.com/t/including-shared-object-library-in-android/57840

		// https://forums.unrealengine.com/t/error-loading-a-library-for-mac-universal-build-logic-needs-to-be-updated/1856400
		List<string> archNames = new List<string>();

		if (target.Architectures.Contains(UnrealArch.Arm64))
		{
			archNames.Add("arm64-v8a");
		}

		if (target.Architectures.Contains(UnrealArch.X64))
		{
			archNames.Add("x86_64");
		}
		
		string[] monoRuntimeLibs =
		{
			"libmono-component-debugger.so",
			"libmono-component-diagnostics_tracing.so",
			"libmono-component-hot_reload.so",
			"libmono-component-marshal-ilgen.so",
			"libmonosgen-2.0.so",
			// "System.Private.CoreLib.dll",
		};
		
		string[] bclRuntimeLibs =
		{
			"libSystem.Globalization.Native.so",
            "libSystem.IO.Compression.Native.so",
            "libSystem.IO.Ports.Native.so",
            "libSystem.Native.so",
            "libSystem.Security.Cryptography.Native.Android.so",
		};

		// System.Private.CoreLib.dll cannot be added to the runtime libraries (RuntimeDependencies),
		// otherwise it will be staged, and placed at /(App)/Binaries/Android in the packaged OBB.
		// This DLL will be copied to /libs/(Arch) in APK, in UPL XML.

		foreach (var archName in archNames)
		{
			foreach (var libFileName in monoRuntimeLibs.Concat(bclRuntimeLibs))
			{
				var sourceDllPath = Path.Combine(PluginDirectory, "Dotnet", "android", "libs", archName, libFileName);
				var targetDllPath = $"$(TargetOutputDir)/{archName}/{libFileName}";
				AddNativeRuntimeLibrary(sourceDllPath, targetDllPath, StagedFileType.SystemNonUFS);
			}
		}

		var buildPath = Utils.MakePathRelativeTo(PluginDirectory, target.RelativeEnginePath);
		AdditionalPropertiesForReceipt.Add("AndroidPlugin", Path.Combine(buildPath, "Dotnet", "android", "AndroidPlugin_UPL.xml"));
	}

	void AddNativeRuntimeLibrary(string sourceDllPath, string targetDllPath, StagedFileType fileType = StagedFileType.NonUFS)
	{
		// var dllFileName = Path.GetFileName(sourceDllPath);
		// PublicDelayLoadDLLs.Add(dllFileName);
		RuntimeDependencies.Add(targetDllPath, sourceDllPath, fileType);
	}
}


