param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('format-check', 'format', 'lint', 'header-check')]
    [string]$Mode,
    [string]$BuildDir = 'artifacts/cpp-build'
)

$ErrorActionPreference = 'Stop'

function Resolve-LlvmTool {
    param([Parameter(Mandatory = $true)][string]$ToolName)

    $cmd = Get-Command $ToolName -ErrorAction SilentlyContinue
    if ($null -ne $cmd) {
        return $cmd.Source
    }

    if ($IsWindows -or $env:OS -eq 'Windows_NT') {
        $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
        if (Test-Path $vswhere) {
            $vsPath = (& $vswhere -latest -products * -property installationPath | Select-Object -First 1)
            if (-not [string]::IsNullOrWhiteSpace($vsPath)) {
                $candidate = Join-Path $vsPath "VC\Tools\Llvm\x64\bin\$ToolName.exe"
                if (Test-Path $candidate) {
                    return $candidate
                }
            }
        }
    }

    throw "Could not locate '$ToolName' on PATH or in Visual Studio LLVM tools."
}

function Get-CppFiles {
    param(
        [string[]]$Roots,
        [string[]]$Extensions = @('*.hpp', '*.cpp')
    )
    $collected = @()
    foreach ($root in $Roots) {
        if (Test-Path $root) {
            $collected += Get-ChildItem -Path $root -Recurse -File -Include $Extensions |
                Select-Object -ExpandProperty FullName
        }
    }
    return $collected
}

function Resolve-Cmake {
    $cmd = Get-Command cmake -ErrorAction SilentlyContinue
    if ($IsWindows -or $env:OS -eq 'Windows_NT') {
        $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
        if (Test-Path $vswhere) {
            $vsPath = (& $vswhere -latest -products * -property installationPath | Select-Object -First 1)
            if (-not [string]::IsNullOrWhiteSpace($vsPath)) {
                $vsCmake = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
                if (Test-Path $vsCmake) {
                    return $vsCmake
                }
            }
        }
    }
    if ($null -ne $cmd) {
        return $cmd.Source
    }
    throw "Could not locate 'cmake'."
}

if ($Mode -eq 'header-check') {
    $cmakeExe = Resolve-Cmake
    & $cmakeExe -DINCLUDE_DIR=cpp/include -P cpp/cmake/CheckPublicHeaders.cmake
    exit $LASTEXITCODE
}

if ($Mode -eq 'format-check') {
    $clangFormat = Resolve-LlvmTool 'clang-format'
    $files = Get-CppFiles -Roots @('cpp/include', 'cpp/src', 'cpp/tests')
    if ($files.Count -eq 0) {
        exit 0
    }
    & $clangFormat --dry-run --Werror @files
    exit $LASTEXITCODE
}

if ($Mode -eq 'format') {
    $clangFormat = Resolve-LlvmTool 'clang-format'
    $files = Get-CppFiles -Roots @('cpp/include', 'cpp/src', 'cpp/tests')
    if ($files.Count -gt 0) {
        & $clangFormat -i @files
        exit $LASTEXITCODE
    }
    exit 0
}

if ($Mode -eq 'lint') {
    $clangTidy = Resolve-LlvmTool 'clang-tidy'
    $cc = Join-Path $BuildDir 'compile_commands.json'
    if (-not (Test-Path $cc)) {
        throw "Missing '$cc'. Configure CMake with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON first."
    }
    $sources = Get-CppFiles -Roots @('cpp/src', 'cpp/tests') -Extensions @('*.cpp')
    if ($sources.Count -eq 0) {
        exit 0
    }
    & $clangTidy -p $BuildDir --quiet --extra-arg=-Wno-unused-command-line-argument @sources
    exit $LASTEXITCODE
}
