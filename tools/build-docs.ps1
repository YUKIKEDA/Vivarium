# Build the Docusaurus user documentation site (GitHub Pages and offline file:// bundle).
# Usage: ./tools/build-docs.ps1 [-SkipInstall] [-SkipMermaid] [-SkipApiGen] [-CheckApiDocs] [-ArchivePath <zip-path>]
param(
    [switch] $SkipInstall,
    [switch] $SkipMermaid,
    [switch] $SkipApiGen,
    [switch] $CheckApiDocs,
    [string] $ArchivePath = ""
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$siteDir = Join-Path $repoRoot "website"
$offlineDir = Join-Path $siteDir "build-files"

if (-not $SkipApiGen) {
    $dotnetCmd = Get-Command dotnet -ErrorAction SilentlyContinue
    if ($null -eq $dotnetCmd) {
        throw ".NET SDK is required to generate XML documentation files for API reference docs."
    }

    $pythonExe = $null
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        foreach ($candidate in @("python3", "python")) {
            $cmd = Get-Command $candidate -ErrorAction SilentlyContinue
            if ($null -ne $cmd) {
                & $cmd.Source -c "import sys; sys.exit(0 if sys.version_info >= (3, 11) else 1)" 1>$null 2>$null
                if ($LASTEXITCODE -eq 0) {
                    $pythonExe = $cmd.Source
                    break
                }
            }
        }
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if ($null -eq $pythonExe) {
        throw "Python 3.11 or later is required to run tools/generate-api-docs.py."
    }

    $apiProjects = @(
        (Join-Path $repoRoot "src/Vivarium.Abstractions/Vivarium.Abstractions.csproj"),
        (Join-Path $repoRoot "src/Vivarium.Runtime/Vivarium.Runtime.csproj")
    )
    foreach ($csproj in $apiProjects) {
        & $dotnetCmd.Source build $csproj -c Release --nologo -v minimal
        if ($LASTEXITCODE -ne 0) {
            throw "dotnet build $csproj failed with exit code $LASTEXITCODE."
        }
    }

    $genScript = Join-Path $repoRoot "tools/generate-api-docs.py"
    $genArgs = @($genScript, "--configuration", "Release")
    if ($CheckApiDocs) {
        $genArgs += "--check"
    }
    & $pythonExe @genArgs
    if ($LASTEXITCODE -ne 0) {
        throw "tools/generate-api-docs.py failed with exit code $LASTEXITCODE."
    }
}

$nodeCmd = Get-Command node -ErrorAction SilentlyContinue
if ($null -eq $nodeCmd) {
    throw "Node.js 22 or later is required to build the documentation site."
}

$nodeVersion = (& node --version).Trim().TrimStart("v")
$nodeMajor = [int](($nodeVersion -split '\.')[0])
if ($nodeMajor -lt 22) {
    throw "Node.js 22 or later is required; found $nodeVersion."
}

$pnpmCmd = Get-Command pnpm -ErrorAction SilentlyContinue
$useCorepack = $false
if ($null -eq $pnpmCmd) {
    $corepackCmd = Get-Command corepack -ErrorAction SilentlyContinue
    if ($null -eq $corepackCmd) {
        throw "pnpm (or corepack) is required to build the documentation site."
    }
    $useCorepack = $true
}

function Invoke-Pnpm {
    param([string[]] $Arguments)
    if ($useCorepack) {
        & corepack pnpm @Arguments
    }
    else {
        & pnpm @Arguments
    }
    if ($LASTEXITCODE -ne 0) {
        throw "pnpm $($Arguments -join ' ') failed with exit code $LASTEXITCODE."
    }
}

Push-Location $siteDir
try {
    if (-not $SkipInstall) {
        Invoke-Pnpm -Arguments @("install", "--frozen-lockfile")
    }

    $previousForFiles = $env:VIVARIUM_SITE_FOR_FILES
    try {
        Remove-Item Env:VIVARIUM_SITE_FOR_FILES -ErrorAction SilentlyContinue
        Invoke-Pnpm -Arguments @("run", "build")

        if (-not $SkipMermaid) {
            & node "check-mermaid.mjs"
            if ($LASTEXITCODE -ne 0) {
                throw "check-mermaid.mjs failed with exit code $LASTEXITCODE."
            }
        }

        if (Test-Path $offlineDir) {
            Remove-Item -Recurse -Force $offlineDir
        }

        $env:VIVARIUM_SITE_FOR_FILES = "1"
        Invoke-Pnpm -Arguments @("exec", "docusaurus", "build", "--out-dir", $offlineDir)
    }
    finally {
        if ($null -eq $previousForFiles) {
            Remove-Item Env:VIVARIUM_SITE_FOR_FILES -ErrorAction SilentlyContinue
        }
        else {
            $env:VIVARIUM_SITE_FOR_FILES = $previousForFiles
        }
    }

    $offlineIndex = Join-Path $offlineDir "index.html"
    if (-not (Test-Path $offlineIndex)) {
        throw "Expected offline documentation entry page at $offlineIndex."
    }

    if (-not $SkipMermaid) {
        & node "check-mermaid.mjs" "--offline" $offlineDir
        if ($LASTEXITCODE -ne 0) {
            throw "check-mermaid.mjs --offline failed with exit code $LASTEXITCODE."
        }
    }

    if (-not [string]::IsNullOrWhiteSpace($ArchivePath)) {
        $resolvedArchive = if ([System.IO.Path]::IsPathRooted($ArchivePath)) {
            $ArchivePath
        }
        else {
            Join-Path $repoRoot $ArchivePath
        }

        $archiveParent = Split-Path -Parent $resolvedArchive
        if (-not [string]::IsNullOrWhiteSpace($archiveParent) -and -not (Test-Path $archiveParent)) {
            New-Item -ItemType Directory -Path $archiveParent -Force | Out-Null
        }

        if (Test-Path $resolvedArchive) {
            Remove-Item -Force $resolvedArchive
        }

        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [System.IO.Compression.ZipFile]::CreateFromDirectory($offlineDir, $resolvedArchive)

        $zip = [System.IO.Compression.ZipFile]::OpenRead($resolvedArchive)
        try {
            $entries = @($zip.Entries | ForEach-Object { $_.FullName })
        }
        finally {
            $zip.Dispose()
        }

        if ($entries -notcontains "index.html") {
            throw "Documentation archive $resolvedArchive does not contain index.html at the root."
        }

        Write-Host "Created documentation archive $resolvedArchive ($($entries.Count) entries)."
    }
}
finally {
    Pop-Location
}

Write-Host "build-docs.ps1 completed successfully."
