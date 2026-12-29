# Vivarium.BundledPython

Zero-dependency MSBuild provisioning package that downloads, SHA-256 verifies, extracts, and configures portable CPython alongside a Vivarium host application (`<OutputDir>/python/`) without adding runtime dependencies or compromising NativeAOT compatibility.

## Installation

```xml
<ItemGroup>
  <PackageReference Include="Vivarium.BundledPython" Version="0.1.0" PrivateAssets="all" />
</ItemGroup>
```

## Profiles & Built-In Versions

The default version is **`3.14.11`** (unified across both `embed` and `standalone`, actively receiving bugfix and security updates). **`3.15.3`** is also built in and can be selected with `<VivariumPythonVersion>3.15</VivariumPythonVersion>` (or `3.15.3`).

| Profile (`VivariumPythonDistribution`) | Target RIDs | Source | Notes |
| --- | --- | --- | --- |
| `embed` | `win-x64`, `win-arm64` | python.org Windows Embeddable `.zip` | Windows default when no packages are requested. Automatically enables `import site` in `python*._pth` and adds `sitecustomize.py` so `PYTHONPATH` works while isolating `PYTHONHOME` and user site-packages. |
| `standalone` | `win-x64`, `win-arm64`, `linux-x64`, `linux-arm64`, `osx-x64`, `osx-arm64` | Astral `python-build-standalone` `install_only_stripped.tar.gz` (`20261215`) | Default on Linux/macOS and automatically selected when `VivariumPythonPackages` is set. Includes `pip` and C extension support. |

## Key MSBuild Properties

| Property | Default | Description |
| --- | --- | --- |
| `VivariumBundlePython` | `true` | Master switch to enable/disable provisioning |
| `VivariumPythonVersion` | `3.14.11` | Built-in version (`3.14` / `3.14.11`, `3.15` / `3.15.3`) or custom version with `VivariumPythonArchivePath` |
| `VivariumPythonDistribution` | `embed` on Windows (or `standalone` when packages are specified), `standalone` on Unix | `embed` or `standalone` |
| `VivariumPythonRid` | `$(RuntimeIdentifier)` (host RID if empty) | Target RID (`win-x64`, `win-arm64`, `linux-x64`, `linux-arm64`, `osx-x64`, `osx-arm64`) |
| `VivariumPythonOutputSubdir` | `python` | Subdirectory under `$(OutDir)` and `$(PublishDir)` |
| `VivariumBundleOnBuild` | `true` | Provision during `Build` |
| `VivariumBundleOnPublish` | `true` | Provision during `Publish` (including NativeAOT) |
| `VivariumPythonPackages` | empty | Semicolon- or whitespace-separated packages installed via `pip` (fails with `VIVPY003` for cross-RID builds) |
| `VivariumPythonCacheDir` | OS user cache `Vivarium/python-cache` | Persistent verified archive cache |
| `VivariumPythonArchivePath` | empty | Local archive path for offline / air-gapped builds. Pair with `VivariumPythonArchiveSha256` when replacing a local archive in place (especially with an older `mtime` file) so `.rsp` invalidates and MSBuild re-provisions. |
| `VivariumPythonArchiveSha256` | Manifest SHA-256 | Expected 64-char hex SHA-256 digest (`VIVPY001` on mismatch) |

## Standalone Native CLI (CMake / Non-.NET Hosts)

`Vivarium.BundledPython` can also be published as a standalone NativeAOT CLI executable (`vivarium-bundled-python`) and invoked from CMake via `cpp/cmake/VivariumBundledPython.cmake`:

```bash
dotnet publish src/Vivarium.BundledPython/Vivarium.BundledPython.csproj -c Release /p:VivariumPublishStandaloneCli=true -o ./artifacts/bundled-cli
```

```cmake
vivarium_bundle_python(my_cpp_app
  PACKAGES numpy==2.2.1
  TOOL_EXECUTABLE /path/to/vivarium-bundled-python
)
```

## Licensing

Provisioning always preserves CPython's PSF license (`LICENSE.txt` or `LICENSE`) at `<OutputDir>/python/LICENSE.txt`. Keep this file when redistributing your application.
