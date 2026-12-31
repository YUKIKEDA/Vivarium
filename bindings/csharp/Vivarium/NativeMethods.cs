using System.Reflection;
using System.Runtime.InteropServices;

namespace Vivarium;

/// <summary>SafeHandle guarding ownership and ref-counted teardown of a native <c>vivarium_host_t*</c>.</summary>
internal sealed class VivariumHostHandle : SafeHandle
{
    /// <summary>Creates an uninitialized owning host handle.</summary>
    public VivariumHostHandle() : base(nint.Zero, ownsHandle: true) { }

    /// <summary>Returns whether the underlying native host pointer is null.</summary>
    public override bool IsInvalid => handle == nint.Zero;

    /// <summary>Frees the native host once all <c>DangerousAddRef</c> guards have exited.</summary>
    /// <returns><see langword="true"/> after calling <c>vivarium_host_destroy</c>.</returns>
    protected override bool ReleaseHandle()
    {
        NativeMethods.HostDestroy(handle);
        return true;
    }
}

/// <summary>SafeHandle guarding ownership of a native <c>vivarium_shm_pin_t*</c> mapping pin.</summary>
internal sealed class VivariumShmPinHandle : SafeHandle
{
    /// <summary>Creates an uninitialized owning shared-memory pin handle.</summary>
    public VivariumShmPinHandle() : base(nint.Zero, ownsHandle: true) { }

    /// <summary>Returns whether the underlying native pin pointer is null.</summary>
    public override bool IsInvalid => handle == nint.Zero;

    /// <summary>Drops the native pin reference keeping the OS mapping alive.</summary>
    /// <returns><see langword="true"/> after calling <c>vivarium_shm_pin_destroy</c>.</returns>
    protected override bool ReleaseHandle()
    {
        NativeMethods.ShmPinDestroy(handle);
        return true;
    }
}

/// <summary>Resolver and UTF-8 marshaling helpers paired with generated <c>NativeFfi.g.cs</c> P/Invokes.</summary>
internal static unsafe partial class NativeMethods
{
    /// <summary>Logical shared library name resolved by the .NET native loader.</summary>
    private const string LibName = "vivarium_ffi";

    /// <summary>Guards one-time <see cref="NativeLibrary.SetDllImportResolver"/> registration.</summary>
    private static int _resolverRegistered;

    /// <summary>Registers the custom native library resolver before the first P/Invoke executes.</summary>
    static NativeMethods()
    {
        InitializeResolver();
    }

    /// <summary>Installs <see cref="ResolveNativeLibrary"/> once for the <c>Vivarium</c> assembly.</summary>
    internal static void InitializeResolver()
    {
        if (Interlocked.Exchange(ref _resolverRegistered, 1) != 0)
        {
            return;
        }
        try
        {
            NativeLibrary.SetDllImportResolver(typeof(NativeMethods).Assembly, ResolveNativeLibrary);
        }
        catch (InvalidOperationException)
        {
            // Ignore if a host process already installed a resolver for this assembly.
        }
    }

    /// <summary>Returns the platform-specific filename for <c>vivarium_ffi</c>.</summary>
    /// <returns>Shared library basename matching the current operating system.</returns>
    private static string GetLibraryFileName()
    {
        if (OperatingSystem.IsWindows())
        {
            return "vivarium_ffi.dll";
        }
        if (OperatingSystem.IsMacOS())
        {
            return "libvivarium_ffi.dylib";
        }
        return "libvivarium_ffi.so";
    }

    /// <summary>Returns the canonical .NET RID for the active OS and process architecture.</summary>
    /// <returns>RID string such as <c>win-x64</c>, <c>linux-x64</c>, or <c>osx-arm64</c>.</returns>
    private static string GetCanonicalHostRid()
    {
        string os = OperatingSystem.IsWindows()
            ? "win"
            : OperatingSystem.IsMacOS()
                ? "osx"
                : "linux";
        string arch = RuntimeInformation.ProcessArchitecture switch
        {
            Architecture.X64 => "x64",
            Architecture.Arm64 => "arm64",
            Architecture.X86 => "x86",
            Architecture.Arm => "arm",
            _ => RuntimeInformation.ProcessArchitecture.ToString().ToLowerInvariant(),
        };
        return $"{os}-{arch}";
    }

    /// <summary>Resolves <c>vivarium_ffi</c> from env overrides, app base directory, or packaged <c>runtimes/&lt;rid&gt;/native</c>.</summary>
    /// <param name="libraryName">Logical library name requested by <see cref="LibraryImportAttribute"/>.</param>
    /// <param name="assembly">Requesting assembly.</param>
    /// <param name="searchPath">Default search path hint from the runtime.</param>
    /// <returns>Loaded module handle, or <see cref="IntPtr.Zero"/> to fall back to default runtime probing.</returns>
    private static IntPtr ResolveNativeLibrary(string libraryName, Assembly assembly, DllImportSearchPath? searchPath)
    {
        if (!string.Equals(libraryName, LibName, StringComparison.Ordinal))
        {
            return IntPtr.Zero;
        }

        string? envLib = Environment.GetEnvironmentVariable("VIVARIUM_FFI_LIB");
        if (!string.IsNullOrEmpty(envLib) && NativeLibrary.TryLoad(envLib, out IntPtr envHandle))
        {
            return envHandle;
        }

        string fileName = GetLibraryFileName();
        string? envDir = Environment.GetEnvironmentVariable("VIVARIUM_FFI_LIB_DIR");
        if (!string.IsNullOrEmpty(envDir))
        {
            string dirCandidate = Path.Combine(envDir, fileName);
            if (NativeLibrary.TryLoad(dirCandidate, out IntPtr dirHandle))
            {
                return dirHandle;
            }
        }

        string baseDir = AppContext.BaseDirectory;
        string baseCandidate = Path.Combine(baseDir, fileName);
        if (NativeLibrary.TryLoad(baseCandidate, out IntPtr baseHandle))
        {
            return baseHandle;
        }

        string runtimeRid = RuntimeInformation.RuntimeIdentifier;
        if (!string.IsNullOrEmpty(runtimeRid))
        {
            string ridCandidate = Path.Combine(baseDir, "runtimes", runtimeRid, "native", fileName);
            if (NativeLibrary.TryLoad(ridCandidate, out IntPtr ridHandle))
            {
                return ridHandle;
            }
        }

        string canonicalRid = GetCanonicalHostRid();
        if (!string.Equals(canonicalRid, runtimeRid, StringComparison.Ordinal))
        {
            string canonCandidate = Path.Combine(baseDir, "runtimes", canonicalRid, "native", fileName);
            if (NativeLibrary.TryLoad(canonCandidate, out IntPtr canonHandle))
            {
                return canonHandle;
            }
        }

        return IntPtr.Zero;
    }

    /// <summary>Copies an owned UTF-8 C string into managed memory and immediately frees it.</summary>
    /// <param name="ptr">Owned pointer returned by <c>vivarium_ffi</c>, or null.</param>
    /// <returns>Decoded managed string, or empty when <paramref name="ptr"/> is null.</returns>
    internal static string TakeOwnedUtf8(byte* ptr)
    {
        if (ptr is null)
        {
            return string.Empty;
        }
        try
        {
            return Marshal.PtrToStringUTF8((nint)ptr) ?? string.Empty;
        }
        finally
        {
            // Always free the Rust-allocated buffer even if UTF-8 decoding throws.
            StringFree(ptr);
        }
    }

    /// <summary>Copies a borrowed UTF-8 C string into managed memory without freeing it.</summary>
    /// <param name="ptr">Borrowed pointer valid for the duration of the call, or null.</param>
    /// <returns>Decoded managed string, or empty when <paramref name="ptr"/> is null.</returns>
    internal static string BorrowedUtf8(byte* ptr) =>
        ptr is null ? string.Empty : (Marshal.PtrToStringUTF8((nint)ptr) ?? string.Empty);

    /// <summary>Reads the thread-local error diagnostic message from the last failed FFI call.</summary>
    /// <returns>Error text string, or empty when none is recorded.</returns>
    internal static string GetLastErrorText() => BorrowedUtf8(LastErrorMessage());

    /// <summary>Throws <see cref="InvalidOperationException"/> when a native call returns a non-OK status.</summary>
    /// <param name="status">Return code from a <c>vivarium_ffi</c> function.</param>
    /// <param name="operation">Symbolic name of the native entry point for diagnostics.</param>
    internal static void ThrowIfError(int status, string operation)
    {
        if (status != VivariumStatus.Ok)
        {
            throw new InvalidOperationException($"{operation} failed (status={status}): {GetLastErrorText()}");
        }
    }
}
