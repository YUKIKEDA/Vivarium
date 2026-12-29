param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('format-check', 'format', 'lint', 'header-check', 'doc-check')]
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
        [string[]]$Extensions = @('*.hpp', '*.h', '*.cpp')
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

function Resolve-Python {
    foreach ($candidate in @('.venv\Scripts\python.exe', '.venv/bin/python')) {
        if (Test-Path $candidate) {
            return (Resolve-Path $candidate).Path
        }
    }
    foreach ($name in @('python3', 'python')) {
        $cmd = Get-Command $name -ErrorAction SilentlyContinue
        if ($null -ne $cmd) {
            return $cmd.Source
        }
    }
    throw "Could not locate 'python'."
}

function Resolve-Doxygen {
    $cmd = Get-Command doxygen -ErrorAction SilentlyContinue
    if ($null -ne $cmd) {
        return $cmd.Source
    }
    if ($IsWindows -or $env:OS -eq 'Windows_NT') {
        $candidate = 'C:\Program Files\doxygen\bin\doxygen.exe'
        if (Test-Path $candidate) {
            return $candidate
        }
    }
    throw "Could not locate 'doxygen' on PATH or at C:\Program Files\doxygen\bin\doxygen.exe."
}

if ($Mode -eq 'doc-check') {
    $pythonExe = Resolve-Python
    & $pythonExe tools/check-cpp-docs.py --self-test
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
    & $pythonExe tools/check-cpp-docs.py
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }

    $doxygenExe = Resolve-Doxygen
    New-Item -ItemType Directory -Force -Path artifacts/doxygen | Out-Null
    $baseDoxy = Get-Content -Raw -Path cpp/Doxyfile
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    foreach ($predef in @('_WIN32=1', '__linux__=1', '__APPLE__=1')) {
        Write-Host "Running Doxygen with PREDEFINED = $predef"
        $tag = $predef -replace '[^A-Za-z0-9_]', '_'
        $tmpDoxy = Join-Path 'artifacts/doxygen' "Doxyfile.$tag"
        [System.IO.File]::WriteAllText((Join-Path (Get-Location) $tmpDoxy), ($baseDoxy + "`nPREDEFINED = $predef`n"), $utf8NoBom)
        & $doxygenExe $tmpDoxy
        if ($LASTEXITCODE -ne 0) {
            exit $LASTEXITCODE
        }
    }
    exit 0
}

if ($Mode -eq 'header-check') {
    $cmakeExe = Resolve-Cmake
    & $cmakeExe -DINCLUDE_DIR=cpp/include -P cpp/cmake/CheckPublicHeaders.cmake
    exit $LASTEXITCODE
}

if ($Mode -eq 'format-check') {
    $clangFormat = Resolve-LlvmTool 'clang-format'
    $files = Get-CppFiles -Roots @('cpp/include', 'cpp/src', 'cpp/tests', 'samples/Vivarium.CppSample')
    if ($files.Count -eq 0) {
        exit 0
    }
    & $clangFormat --dry-run --Werror @files
    exit $LASTEXITCODE
}

if ($Mode -eq 'format') {
    $clangFormat = Resolve-LlvmTool 'clang-format'
    $files = Get-CppFiles -Roots @('cpp/include', 'cpp/src', 'cpp/tests', 'samples/Vivarium.CppSample')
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
