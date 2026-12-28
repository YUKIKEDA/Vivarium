using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Text;

namespace Vivarium.Runtime.Internal;

[UnsupportedOSPlatform("windows")]
internal static unsafe class UnixDirectorySecurity
{
    private const int AtFdcwd = -100;
    private const int AtSymlinkNofollow = 0x100;
    private const uint StatxType = 0x0001;
    private const uint StatxMode = 0x0002;
    private const uint StatxUid = 0x0008;
    private const uint StatxBasic = StatxType | StatxMode | StatxUid;
    private const uint SIfmt = 0xF000;
    private const uint SIfdir = 0x4000;
    private const uint SIflnk = 0xA000;

    private const ushort AttrBitMapCount = 5;
    private const uint AttrCmnObjType = 0x00000008;
    private const uint AttrCmnOwnerId = 0x00008000;
    private const uint FsOptNofollow = 0x00000001u;
    private const uint VDir = 2;
    private const uint VLnk = 5;

    private const uint OwnerReadWriteModeOctal600 = 0x180;
    private const uint OwnerOnlyModeOctal700 = 0x1C0;
    private const int PosixEperm = 1;
    private const int PosixEexist = 17;
    private const int LinuxEnosys = 38;

    private const UnixFileMode OwnerOnlyDirectoryMode =
        UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute;

    public static void EnsureSecureDirectory(string path)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(path);

        string normalized = Path.TrimEndingDirectorySeparator(path);
        if (string.IsNullOrEmpty(normalized))
        {
            normalized = path;
        }

        if (TryGetLinkTarget(normalized) is not null)
        {
            throw new UnauthorizedAccessException(
                $"Refusing to use symbolic link '{normalized}' as a Vivarium private directory.");
        }

        string? parent = Path.GetDirectoryName(normalized);
        if (!string.IsNullOrEmpty(parent) && !Directory.Exists(parent))
        {
            Directory.CreateDirectory(parent, OwnerOnlyDirectoryMode);
        }

        byte[] utf8 = Encoding.UTF8.GetBytes(normalized + '\0');
        bool createdByCurrentProcess = false;
        fixed (byte* pathPtr = utf8)
        {
            int mkdirRc = LibcMkdir(pathPtr, OwnerOnlyModeOctal700);
            if (mkdirRc == 0)
            {
                createdByCurrentProcess = true;
            }
            else
            {
                int mkdirErr = Marshal.GetLastPInvokeError();
                if (mkdirErr != PosixEexist)
                {
                    Directory.CreateDirectory(normalized, OwnerOnlyDirectoryMode);
                }
            }

            VerifyNotSymlinkAndDirectory(normalized);
            VerifyOwnerUid(normalized, pathPtr, createdByCurrentProcess);
        }

        File.SetUnixFileMode(normalized, OwnerOnlyDirectoryMode);

        UnixFileMode actualMode = File.GetUnixFileMode(normalized);
        if ((actualMode & ~OwnerOnlyDirectoryMode) != 0 ||
            (actualMode & OwnerOnlyDirectoryMode) != OwnerOnlyDirectoryMode)
        {
            throw new UnauthorizedAccessException(
                $"Vivarium directory '{normalized}' has insecure permissions ({actualMode}); expected 0700.");
        }
    }

    public static void EnsureSecureChildDirectories(string parentDirectory, params string[] ownedChildSegments)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(parentDirectory);

        string current = parentDirectory;
        foreach (string entry in ownedChildSegments)
        {
            if (string.IsNullOrEmpty(entry))
            {
                continue;
            }

            string[] parts = entry.Split(['/', '\\'], StringSplitOptions.RemoveEmptyEntries);
            foreach (string segment in parts)
            {
                current = Path.Combine(current, segment);
                EnsureSecureDirectory(current);
            }
        }
    }

    public static void TryFchmodSocketBeforeBind(nint fd)
    {
        if (!OperatingSystem.IsLinux())
        {
            return;
        }

        _ = LibcFchmod((int)fd, OwnerReadWriteModeOctal600);
    }

    public static void DeleteSocketOrBrokenSymlinkIfExists(string socketPath)
    {
        if (File.Exists(socketPath) || TryGetLinkTarget(socketPath) is not null)
        {
            File.Delete(socketPath);
        }
    }

    private static string? TryGetLinkTarget(string path)
    {
        try
        {
            return new FileInfo(path).LinkTarget;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return null;
        }
    }

    private static void VerifyNotSymlinkAndDirectory(string path)
    {
        FileAttributes attrs = File.GetAttributes(path);
        if ((attrs & FileAttributes.ReparsePoint) != 0)
        {
            throw new UnauthorizedAccessException(
                $"Refusing to use symbolic link '{path}' as a Vivarium private directory.");
        }

        if ((attrs & FileAttributes.Directory) == 0)
        {
            throw new IOException($"Expected '{path}' to be a directory.");
        }
    }

    private static void VerifyOwnerUid(string path, byte* pathPtr, bool createdByCurrentProcess)
    {
        uint effectiveUid = LibcGetEuid();

        if (OperatingSystem.IsLinux())
        {
            int rc = LibcStatx(AtFdcwd, pathPtr, AtSymlinkNofollow, StatxBasic, out LinuxStatx statx);
            if (rc != 0)
            {
                int err = Marshal.GetLastPInvokeError();
                if (err is LinuxEnosys or PosixEperm)
                {
                    if (effectiveUid != 0 || createdByCurrentProcess)
                    {
                        return;
                    }

                    throw new IOException(
                        $"statx is blocked by the container seccomp policy or kernel (errno {err}) while running as UID 0; cannot verify ownership of pre-existing directory '{path}'.");
                }

                throw new IOException($"statx failed for '{path}' (errno {err}).");
            }

            uint fileType = statx.Mode & SIfmt;
            if (fileType == SIflnk)
            {
                throw new UnauthorizedAccessException(
                    $"Refusing to use symbolic link '{path}' as a Vivarium private directory.");
            }

            if (fileType != SIfdir)
            {
                throw new IOException($"Expected '{path}' to be a directory.");
            }

            if (statx.Uid != effectiveUid)
            {
                throw new UnauthorizedAccessException(
                    $"Vivarium directory '{path}' is owned by UID {statx.Uid}, expected effective UID {effectiveUid}.");
            }
        }
        else if (OperatingSystem.IsMacOS())
        {
            var attrList = new MacAttrList
            {
                BitmapCount = AttrBitMapCount,
                Reserved = 0,
                CommonAttr = AttrCmnObjType | AttrCmnOwnerId,
                VolAttr = 0,
                DirAttr = 0,
                FileAttr = 0,
                ForkAttr = 0,
            };

            int rc = LibcGetAttrList(pathPtr, ref attrList, out MacOwnerAttrBuf buf, (nuint)sizeof(MacOwnerAttrBuf), FsOptNofollow);
            if (rc != 0)
            {
                int err = Marshal.GetLastPInvokeError();
                throw new IOException($"getattrlist failed for '{path}' (errno {err}).");
            }

            if (buf.ObjType == VLnk)
            {
                throw new UnauthorizedAccessException(
                    $"Refusing to use symbolic link '{path}' as a Vivarium private directory.");
            }

            if (buf.ObjType != VDir)
            {
                throw new IOException($"Expected '{path}' to be a directory.");
            }

            if (buf.OwnerId != effectiveUid)
            {
                throw new UnauthorizedAccessException(
                    $"Vivarium directory '{path}' is owned by UID {buf.OwnerId}, expected effective UID {effectiveUid}.");
            }
        }
    }

    [DllImport("libc", EntryPoint = "geteuid")]
    private static extern uint LibcGetEuid();

    [DllImport("libc", EntryPoint = "mkdir", SetLastError = true)]
    private static extern int LibcMkdir(byte* pathname, uint mode);

    [DllImport("libc", EntryPoint = "fchmod", SetLastError = true)]
    private static extern int LibcFchmod(int fd, uint mode);

    [DllImport("libc", EntryPoint = "statx", SetLastError = true)]
    private static extern int LibcStatx(int dirfd, byte* pathname, int flags, uint mask, out LinuxStatx buf);

    [DllImport("libc", EntryPoint = "getattrlist", SetLastError = true)]
    private static extern int LibcGetAttrList(
        byte* path,
        ref MacAttrList attrList,
        out MacOwnerAttrBuf attrBuf,
        nuint attrBufSize,
        uint options);

    [StructLayout(LayoutKind.Explicit, Size = 256)]
    private struct LinuxStatx
    {
        [FieldOffset(0)]
        public uint Mask;

        [FieldOffset(20)]
        public uint Uid;

        [FieldOffset(28)]
        public ushort Mode;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct MacAttrList
    {
        public ushort BitmapCount;
        public ushort Reserved;
        public uint CommonAttr;
        public uint VolAttr;
        public uint DirAttr;
        public uint FileAttr;
        public uint ForkAttr;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct MacOwnerAttrBuf
    {
        public uint Length;
        public uint ObjType;
        public uint OwnerId;
    }
}
