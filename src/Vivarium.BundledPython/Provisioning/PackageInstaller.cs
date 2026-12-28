using System.ComponentModel;
using System.Diagnostics;
using System.Text;
using Vivarium.BundledPython.Manifest;

namespace Vivarium.BundledPython.Provisioning;

internal static class PackageInstaller
{
    public static bool CanHostExecuteRid(string hostRid, string targetRid) =>
        string.Equals(hostRid, targetRid, StringComparison.OrdinalIgnoreCase);

    public static async Task InstallPackagesAsync(
        string pythonDirectory,
        string targetRid,
        string hostRid,
        IReadOnlyList<string> packages,
        CancellationToken ct = default)
    {
        if (packages.Count == 0)
        {
            return;
        }

        if (!CanHostExecuteRid(hostRid, targetRid))
        {
            throw new ProvisioningException(
                "VIVPY003",
                $"Cannot install VivariumPythonPackages ({string.Join(", ", packages)}) because target RID '{targetRid}' cannot be executed on build host RID '{hostRid}'. " +
                "Build on a matching OS/architecture host or omit VivariumPythonPackages during cross-compilation.");
        }

        bool isTargetWindows = PythonManifest.IsWindowsRid(targetRid);
        string? exePath = ArchiveExtractor.FindPythonExecutable(pythonDirectory, isTargetWindows);
        if (exePath is null)
        {
            throw new ProvisioningException(
                "VIVPY005",
                $"Cannot run pip because the bundled Python executable was not found under '{pythonDirectory}'.");
        }

        var psi = new ProcessStartInfo
        {
            FileName = exePath,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true,
            StandardOutputEncoding = Encoding.UTF8,
            StandardErrorEncoding = Encoding.UTF8,
        };

        psi.ArgumentList.Add("-m");
        psi.ArgumentList.Add("pip");
        psi.ArgumentList.Add("install");
        psi.ArgumentList.Add("--no-warn-script-location");
        foreach (string pkg in packages)
        {
            psi.ArgumentList.Add(pkg);
        }

        psi.Environment.Remove("PYTHONHOME");
        psi.Environment["PYTHONNOUSERSITE"] = "1";
        psi.Environment["PIP_DISABLE_PIP_VERSION_CHECK"] = "1";
        psi.Environment["PYTHONUTF8"] = "1";

        Process? process;
        try
        {
            process = Process.Start(psi);
        }
        catch (Exception ex)
        {
            throw new ProvisioningException(
                "VIVPY006",
                $"Failed to start '{exePath}' to install packages [{string.Join(", ", packages)}]: {ex.Message}",
                ex);
        }

        if (process is null)
        {
            throw new ProvisioningException("VIVPY006", $"Failed to start '{exePath}' to install packages.");
        }

        using (process)
        {
            Task<string> stdoutTask = process.StandardOutput.ReadToEndAsync(CancellationToken.None);
            Task<string> stderrTask = process.StandardError.ReadToEndAsync(CancellationToken.None);
            try
            {
                await process.WaitForExitAsync(ct).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                await KillProcessTreeSafelyAsync(process).ConfigureAwait(false);
                await Task.WhenAny(Task.WhenAll(stdoutTask, stderrTask), Task.Delay(500, CancellationToken.None))
                    .ConfigureAwait(false);
                throw;
            }

            string stdout = await stdoutTask.ConfigureAwait(false);
            string stderr = await stderrTask.ConfigureAwait(false);

            if (process.ExitCode != 0)
            {
                string details = string.IsNullOrWhiteSpace(stderr) ? stdout.Trim() : stderr.Trim();
                throw new ProvisioningException(
                    "VIVPY006",
                    $"pip install failed with exit code {process.ExitCode} for packages [{string.Join(", ", packages)}]: {details}");
            }
        }
    }

    private static async Task KillProcessTreeSafelyAsync(Process process)
    {
        try
        {
            process.Kill(entireProcessTree: true);
        }
        catch (Exception ex) when (ex is InvalidOperationException or NotSupportedException or Win32Exception)
        {
        }

        using var waitCts = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        try
        {
            await process.WaitForExitAsync(waitCts.Token).ConfigureAwait(false);
        }
        catch (Exception ex) when (ex is OperationCanceledException or InvalidOperationException)
        {
        }
    }
}
