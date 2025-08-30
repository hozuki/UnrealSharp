using System.Reflection;
using System.Runtime.Loader;

namespace UnrealSharp.Plugins;

public abstract class AssemblyResolver
{
    private protected AssemblyResolver()
    {
    }

    private static bool ShouldUseSystemResolver()
    {
        var configValue = AppContext.GetData("DONT_USE_HOST_POLICY_RESOLVER");
        if (configValue is string str)
        {
            if (str.ToLowerInvariant() is "true" or "1")
            {
                return false;
            }
        }

        // Use .NET default resolver by default
        return true;
    }

    public abstract string? ResolveAssemblyToPath(AssemblyName assemblyName);

    public abstract string? ResolveUnmanagedDllToPath(string unmanagedDllName);

    public static AssemblyResolver CreateResolver(string componentAssemblyPath)
    {
        var shouldSystemResolver = ShouldUseSystemResolver();
        return shouldSystemResolver ? new HostPolicyAssemblyResolver(componentAssemblyPath) : new SimpleAssemblyResolver(componentAssemblyPath);
    }

    /// <summary>
    /// A wrapper on <see cref="System.Runtime.Loader.AssemblyDependencyResolver"/>.
    /// </summary>
    private sealed class HostPolicyAssemblyResolver : AssemblyResolver
    {
        internal HostPolicyAssemblyResolver(string componentAssemblyPath)
        {
            _implementation = new AssemblyDependencyResolver(componentAssemblyPath);
        }

        public override string? ResolveAssemblyToPath(AssemblyName assemblyName)
        {
            return _implementation.ResolveAssemblyToPath(assemblyName);
        }

        public override string? ResolveUnmanagedDllToPath(string unmanagedDllName)
        {
            return _implementation.ResolveUnmanagedDllToPath(unmanagedDllName);
        }

        private readonly AssemblyDependencyResolver _implementation;
    }

    /// <summary>
    /// A simple implementation of <see cref="System.Runtime.Loader.AssemblyDependencyResolver"/>. This implementation does not depend on <c>hostpolicy</c> DLL.
    /// It directly uses the path values provided through <see cref="AppContext"/>.
    /// </summary>
    private sealed class SimpleAssemblyResolver : AssemblyResolver
    {
        internal SimpleAssemblyResolver(string componentAssemblyPath)
        {
            _componentAssemblyPath = componentAssemblyPath;
            _componentAssemblyDir = Path.GetDirectoryName(_componentAssemblyPath)!;
        }

        public override string? ResolveUnmanagedDllToPath(string unmanagedDllName)
        {
            // TODO: use UE's filesystem API
            if (File.Exists(unmanagedDllName))
            {
                return Path.GetFullPath(unmanagedDllName);
            }

            var context = DefaultContext.Instance;

            if (context.NativeDllSearchDirectories is { } natives)
            {
                foreach (var dir in natives)
                {
                    var fullPath = Path.GetFullPath(Path.Combine(dir, unmanagedDllName));
                    if (File.Exists(fullPath))
                    {
                        return fullPath;
                    }
                }
            }

            {
                var fullPath = Path.GetFullPath(Path.Combine(_componentAssemblyDir, unmanagedDllName));
                if (File.Exists(fullPath))
                {
                    return fullPath;
                }
            }

            return null;
        }

        public override string? ResolveAssemblyToPath(AssemblyName assemblyName)
        {
            var context = DefaultContext.Instance;

            if (context.TrustedPlatformAssemblies is { } trustedPlatformAssemblies)
            {
                // TODO: optimize
                foreach (var assemblyPath in trustedPlatformAssemblies)
                {
                    var baseName = Path.GetFileNameWithoutExtension(assemblyPath);
                    if (baseName.Equals(assemblyName.Name, StringComparison.OrdinalIgnoreCase))
                    {
                        return assemblyPath;
                    }
                }
            }

            {
                // TODO: optimize
                // TODO: use UE's filesystem API
                // TODO: support other extensions if necessary
                var dllFiles = Directory.GetFiles(_componentAssemblyDir, "*.dll");
                foreach (var dllFile in dllFiles)
                {
                    var baseName = Path.GetFileNameWithoutExtension(dllFile);
                    if (baseName.Equals(assemblyName.Name, StringComparison.OrdinalIgnoreCase))
                    {
                        return dllFile;
                    }
                }
            }

            return null;
        }

        private class DefaultContext
        {
            private DefaultContext()
            {
                var isWindows = OperatingSystem.IsWindows();
                var pathDelimiterChar = isWindows ? ';' : ':';

                {
                    var nativeDllDirs = AppContext.GetData("NATIVE_DLL_SEARCH_DIRECTORIES");
                    if (nativeDllDirs is string str)
                    {
                        NativeDllSearchDirectories = str.Split(pathDelimiterChar);
                    }
                }

                {
                    var appPaths = AppContext.GetData("APP_PATHS");
                    if (appPaths is string str)
                    {
                        AppPaths = str.Split(pathDelimiterChar);
                    }
                }

                {
                    var trustedPlatformAssemblies = AppContext.GetData("TRUSTED_PLATFORM_ASSEMBLIES");
                    if (trustedPlatformAssemblies is string str)
                    {
                        TrustedPlatformAssemblies = str.Split(pathDelimiterChar);
                    }
                }
            }

            public string[]? NativeDllSearchDirectories { get; }

            public string[]? AppPaths { get; }

            public string[]? TrustedPlatformAssemblies { get; }

            public static DefaultContext Instance => LazyInstance.Value;

            private static DefaultContext Create()
            {
                return new DefaultContext();
            }

            private static readonly Lazy<DefaultContext> LazyInstance = new(Create);
        }

        private readonly string _componentAssemblyPath;
        private readonly string _componentAssemblyDir;
    }
}
