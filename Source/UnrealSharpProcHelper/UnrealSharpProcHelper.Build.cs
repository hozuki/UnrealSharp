using UnrealBuildTool;

public class UnrealSharpProcHelper : ModuleRules
{
    public UnrealSharpProcHelper(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

        PublicDependencyModuleNames.AddRange(
            new string[]
            {
                "Core",
            }
        );

        PrivateDependencyModuleNames.AddRange(
            new string[]
            {
                "CoreUObject",
                "Engine",
                "Slate",
                "SlateCore",
                "Projects",
                "Json",
                "XmlParser",
            }
        );

        PublicDefinitions.Add("SkipGlueGeneration");

        if (Target.bBuildEditor)
        {
            // TODO: remove hack later
            UseShippedDotnetRuntime = false;
        }

        bool bWithMono = DotnetRuntimeIsMonoFlavor;
        if (Target.Platform == UnrealTargetPlatform.Win64)
        {
            bWithMono = false;
        }

        bool bUseShippedRuntime = UseShippedDotnetRuntime;
        if (Target.bBuildEditor)
        {
            bUseShippedRuntime = false;
        }

        PublicDefinitions.Add($"WITH_MONO={(bWithMono ? "1" : "0")}");
        PublicDefinitions.Add($"WITH_SHIPPED_DOTNET={(bUseShippedRuntime ? "1" : "0")}");
    }

    /// <summary>
    /// Whether the application should use a local .NET runtime shipped with the project, instead of the one installed on this computer.
    /// </summary>
    public bool UseShippedDotnetRuntime { get; set; } = true;
    
    /// <summary>
    /// Whether the .NET runtime is in Mono flavor.
    /// </summary>
    /// <remarks>
    /// .NET runtime can be built with two flavors, CoreCLR (default) or Mono. The Mono flavor provides features compatible to the legacy Mono runtime.
    /// </remarks>
    public bool DotnetRuntimeIsMonoFlavor { get; set; } = true;
}
