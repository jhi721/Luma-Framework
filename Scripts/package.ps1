<#
.SYNOPSIS
    Package a Luma game addon locally, replicating the CI packaging
    (.github/workflows/build_and_release.yml "Create ZIP per addon").

.DESCRIPTION
    Produces the same layout the CI ships: a zip containing the addon at the
    root plus a "Luma/" folder (the shaders mount, filtered to this project),
    with the project-level (Core/Textures) folders only included when the
    project opts in via UseLumaFastNoise, plus the runtime DLLs the project
    needs (dxcompiler.dll for D3D12 projects, d3dcompiler_47.dll, ReShade as dxgi.dll,
    NGX DLSS when opted in). dgVoodoo games (UseDgVoodoo) also get dgVoodoo2,
    plus a "-Linux" zip with its Wine/Proton build (UseDgVoodooLinux),
    optionally behind the D3D9 VA Fix proxy (UseD3D9VAFix), with its CSMT layer on in
    the Windows zip (UseD3D9CSMT; untested under Wine).

.EXAMPLE
    .\scripts\package.ps1 -Project "Final Fantasy XV" -Config "Development-Release" -Platform "x64"
    .\scripts\package.ps1 -Project "Metro Redux" -Config "Publishing-Release" -Platform "x64"
#>
param(
    [string]$Project,
    [ValidateSet("Development-Debug", "Development-Release", "Test-Release", "Publishing-Release")]
    [string]$Config = "Development-Release",
    [ValidateSet("x64", "Win32")]
    [string]$Platform = "x64",
    [string]$OutDir = "",
    [string]$AddonPath = ""
)

$ErrorActionPreference = "Stop"
$repoRoot = Split-Path $PSScriptRoot -Parent

function Test-PropEnabled([string]$vcxprojPath, [string]$propName) {
    $content = Get-Content $vcxprojPath -Raw
    return $content -match "<$propName>\s*true\s*</$propName>"
}

function Find-ProjectDir {
    param([string]$RepoRoot, [string]$ProjectName)
    foreach ($rel in @("Source\Games\$ProjectName", "Source\Games\_$ProjectName", "Source\$ProjectName")) {
        $dir = Join-Path $RepoRoot $rel
        if (Test-Path $dir -PathType Container) { return $dir }
    }
    return $null
}

function Copy-PackageShaders {
    param([string]$Source, [string]$Destination, [string]$Mount, [string]$RelativePath = "")

    # Enumerate one level at a time so excluded directories are never entered.
    foreach ($entry in Get-ChildItem -LiteralPath $Source) {
        $relative = if ($RelativePath) { Join-Path $RelativePath $entry.Name } else { $entry.Name }
        $destinationPath = Join-Path $Destination $entry.Name
        if ($entry.PSIsContainer) {
            if ($Mount -eq $Project -and $entry.Name -like "Dump*") { continue }
            if ($entry.Name -in @("Unused", "Dev", "Sample", "Compiled")) { continue }
            if (-not $RelativePath -and $Mount -eq "Global" -and $entry.Name -eq "Textures" -and -not $useLumaFastNoise) { continue }
            Copy-PackageShaders -Source $entry.FullName -Destination $destinationPath -Mount $Mount -RelativePath $relative
            continue
        }

        # Exclude compiled dumps even when they sit inside a texture directory.
        if ($entry.Extension -ieq ".cso") { continue }
        # ".h" too, as some shaders include headers (e.g. Deus Ex Mankind Divided's "shared.h")
        $isShader = $entry.Extension -in @(".hlsl", ".hlsli", ".h")
        $isRecipe = $entry.Name.EndsWith('.recipe.yml', [System.StringComparison]::OrdinalIgnoreCase)
        $isTexture = $relative -match '(^|[\\/])Textures[\\/]'
        # Shader warm-up packs (Core "shader_warmup.h"), one per wrapper version
        $isWarmupPack = $relative -match '(^|[\\/])Warmup[\\/]' -and $entry.Extension -ieq ".bin"
        # Third party licenses that must ship with the shaders they cover (e.g. the Unreal Engine EULA)
        $isLicense = $entry.Name -match ' EULA\.(txt|md)$'
        if (-not ($isShader -or $isRecipe -or $isTexture -or $isWarmupPack -or $isLicense)) { continue }

        New-Item -ItemType Directory -Path $Destination -Force | Out-Null
        Copy-Item -LiteralPath $entry.FullName -Destination $destinationPath -Force
    }
}

$projectDir = Find-ProjectDir -RepoRoot $repoRoot -ProjectName $Project
if (-not $projectDir) {
    Write-Error "Project folder not found (or no vcxproj): Source\Games\$Project"
    exit 1
}
# The vcxproj filename doesn't always match the display name (e.g. _Template, _Generic Mod)
$vcxproj = Get-ChildItem -Path $projectDir -Filter "*.vcxproj" -File -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $vcxproj) {
    Write-Error "Project folder not found (or no vcxproj): $projectDir"
    exit 1
}
$vcxproj = $vcxproj.FullName

# Feature opt-ins, mirroring the CI scan
$useLumaFastNoise = Test-PropEnabled $vcxproj "UseLumaFastNoise"
$useLumaDXP = Test-PropEnabled $vcxproj "UseLumaDXP"
$useLumaNGX = Test-PropEnabled $vcxproj "UseLumaNGX"
$useLumaFSR = Test-PropEnabled $vcxproj "UseLumaFSR"
$useLumaXeSS = Test-PropEnabled $vcxproj "UseLumaXeSS"
$useLumaSRBridge = Test-PropEnabled $vcxproj "UseLumaSRBridge"
$useLumaFrameGeneration = (Test-PropEnabled $vcxproj "UseLumaFrameGeneration") -and ($Platform -eq "x64" -or $useLumaSRBridge)
$useLumaD3D12SR = Test-PropEnabled $vcxproj "UseLumaD3D12SR"
$useDgVoodoo = Test-PropEnabled $vcxproj "UseDgVoodoo"
$useDgVoodooLinux = Test-PropEnabled $vcxproj "UseDgVoodooLinux"
$useD3D9VAFix = Test-PropEnabled $vcxproj "UseD3D9VAFix"
$useD3D9CSMT = Test-PropEnabled $vcxproj "UseD3D9CSMT"
$isD3D12 = (Get-Content $vcxproj -Raw) -match "<LumaGraphicsAPI>\s*D3D12\s*</LumaGraphicsAPI>"
Write-Host "Opt-ins: UseLumaFastNoise=$useLumaFastNoise UseLumaDXP=$useLumaDXP UseLumaNGX=$useLumaNGX UseLumaFSR=$useLumaFSR UseLumaXeSS=$useLumaXeSS UseLumaSRBridge=$useLumaSRBridge UseLumaD3D12SR=$useLumaD3D12SR UseDgVoodoo=$useDgVoodoo UseDgVoodooLinux=$useDgVoodooLinux UseD3D9VAFix=$useD3D9VAFix UseD3D9CSMT=$useD3D9CSMT D3D12=$isD3D12"
if (($useDgVoodooLinux -or $useD3D9VAFix) -and -not $useDgVoodoo) {
    Write-Error "UseDgVoodooLinux and UseD3D9VAFix need UseDgVoodoo"
    exit 1
}
if ($useD3D9CSMT -and -not $useD3D9VAFix) {
    Write-Error "UseD3D9CSMT needs UseD3D9VAFix"
    exit 1
}

# Locate the addon. When packaging runs from the LumaPackage build target the
# exact build output is passed in (-AddonPath = $(TargetPath)); standalone runs
# scan this project's build output and the repo-root solution output instead.
$addonFile = $null
if (-not [string]::IsNullOrEmpty($AddonPath) -and (Test-Path $AddonPath)) {
    $addonFile = Get-Item $AddonPath
} else {
    $addonCandidates = @()
    $projectAddonDir = Join-Path $projectDir "Binaries\$Platform-$Config"
    foreach ($dir in @($projectAddonDir, (Join-Path $repoRoot "Binaries\$Platform-$Config"))) {
        if (Test-Path $dir) {
            $addonCandidates += Get-ChildItem -Path $dir -Filter "*.addon" -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -match "^Luma-_?$([regex]::Escape($Project.TrimStart('_')))\.addon$" }
        }
    }
    $addonFile = $addonCandidates | Sort-Object LastWriteTime -Descending | Select-Object -First 1
}
if (-not $addonFile) {
    Write-Error "Addon not found for '$Project' (build the project first)"
    exit 1
}
Write-Host "Using addon: $($addonFile.FullName) ($($addonFile.LastWriteTime))"

# Zip name, mirroring the CI
$zipName = "Luma-$Project"
if ($Config -eq "Test-Release") { $zipName += "-Test" }
if ($Config -eq "Development-Release") { $zipName += "-Dev" }
if ($Config -eq "Development-Debug") { $zipName += "-Dev-Dbg" }
if ($Platform -eq "Win32") { $zipName += "-x32" }
$zipName = $zipName -replace ' ', '_'

# Temp staging dir (unique per run, in the system temp so interrupted builds
# don't pollute the repo tree)
$tempDir = Join-Path $env:TEMP ("Luma-Package-" + [guid]::NewGuid().ToString("N"))
try {
    New-Item -ItemType Directory -Path "$tempDir\Luma" -Force | Out-Null

    # Copy only the three package mounts, filtering before copying any files.
    # Never enumerate other games or descend into this game's Dump directories.
    foreach ($mount in @("Global", "Includes", $Project) | Select-Object -Unique) {
        $source = Join-Path $repoRoot "Shaders\$mount"
        if (Test-Path -LiteralPath $source -PathType Container) {
            Write-Host "Staging shaders: $mount"
            Copy-PackageShaders -Source $source -Destination (Join-Path "$tempDir\Luma" $mount) -Mount $mount
        }
    }

    # The Decompile button is development-only. The standalone helper is x64 even for Win32 games.
    if ($Config -like "Development-*") {
        $toolDir = Join-Path $repoRoot "Shaders\Decompiler"
        $target = New-Item -ItemType Directory -Path "$tempDir\Luma\Decompiler" -Force
        $files = @(
            "cmd_Decompiler.exe", "d3dcompiler_47.dll",
            "Decompiler-NOTICE.txt", "AUTHORS.txt", "LICENSE.GPL.txt"
        )
        foreach ($file in $files) {
            Copy-Item -LiteralPath (Join-Path $toolDir $file) -Destination $target.FullName
        }
    }

    # Runtime DLLs
    $d3dCompilerSrc = if ($Platform -eq "Win32") { Join-Path $repoRoot "Shaders\Decompiler\d3dcompiler_47_x32.dll" }
                      else { Join-Path $repoRoot "Shaders\Decompiler\d3dcompiler_47.dll" }
    if (Test-Path $d3dCompilerSrc) { Copy-Item $d3dCompilerSrc -Destination "$tempDir\Luma" -Force }
    # D3D12 builds compile Luma's own passes (e.g. the display composition) as SM 6.0 with DXC. DXC 1.8.2502 and later
    # sign the DXIL themselves, so dxil.dll isn't needed. D3D11 projects only use FXC.
    if ($isD3D12) {
        $dxcSrc = Join-Path $repoRoot "Shaders\Decompiler\dxcompiler.dll"
        if (-not (Test-Path $dxcSrc)) {
            Write-Error "dxcompiler.dll not found: $dxcSrc"
            exit 1
        }
        Copy-Item $dxcSrc -Destination "$tempDir\Luma" -Force
    }
    $reshadeSrc = if ($Platform -eq "Win32") { Join-Path $repoRoot "Source\External\reshade\bin\Win32\Release\ReShade32.dll" }
                  else { Join-Path $repoRoot "Source\External\reshade\bin\x64\Release\ReShade64.dll" }
    if (Test-Path $reshadeSrc) { Copy-Item $reshadeSrc -Destination (Join-Path $tempDir "dxgi.dll") -Force }
    # The SR bridge's x64 helper (a Luma.sln project, built next to the Win32 addons), which also loads DLSS's dll
    if ($useLumaSRBridge) {
        $helperSrc = Join-Path $repoRoot "Binaries\Win32-$Config\Luma-Upscaler.exe"
        if (-not (Test-Path $helperSrc)) {
            Write-Error "Luma-Upscaler.exe not found: $helperSrc (build the ""SR Bridge Helper"" project)"
            exit 1
        }
        Copy-Item $helperSrc -Destination $tempDir -Force
    }
    if ($useLumaNGX -or $useLumaSRBridge -or $useLumaD3D12SR) {
        $ngxSrc = Join-Path $repoRoot "Source\External\NGX\bin\dev\nvngx_dlss.dll"
        if ($Config -notlike "Development*") { $ngxSrc = Join-Path $repoRoot "Source\External\NGX\bin\rel\nvngx_dlss.dll" }
        if (Test-Path $ngxSrc) { Copy-Item $ngxSrc -Destination $tempDir -Force }
    }

    # D3D12 FSR and the SR bridge's helper load AMD's signed FidelityFX API dlls from the game folder (D3D11 FSR is linked statically).
    # Without the (untracked) SDK the addon was built without FSR ("__has_include" in Source/Core/fsr/FSR.h).
    $ffxHeader = Join-Path $repoRoot "Source\External\FidelityFX-API\api\include\ffx_api.h"
    if ($useLumaFSR -and $isD3D12 -and -not (Test-Path $ffxHeader)) {
        Write-Warning "FidelityFX API SDK not found ($ffxHeader): the addon was built without D3D12 FSR, its dlls aren't shipped"
    } elseif (($useLumaFSR -and $isD3D12) -or $useLumaSRBridge -or $useLumaD3D12SR -or $useLumaFrameGeneration) {
        foreach ($ffxDll in @("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll") + @(if ($useLumaFrameGeneration) { "amd_fidelityfx_framegeneration_dx12.dll" })) {
            $ffxSrc = Join-Path $repoRoot "Source\External\FidelityFX-API\signedbin\$ffxDll"
            if (-not (Test-Path $ffxSrc)) {
                Write-Error "$ffxDll not found: $ffxSrc"
                exit 1
            }
            Copy-Item $ffxSrc -Destination $tempDir -Force
        }
    }

    # D3D12 XeSS and the SR bridge's helper load Intel's signed libxess.dll from the game folder, the D3D12 SR games' D3D11 XeSS (Intel GPUs) libxess_dx11.dll. Without the (untracked) SDK the addon was built without
    # XeSS ("__has_include" in Source/Core/xess/XeSS.h).
    $xessHeader = Join-Path $repoRoot "Source\External\XeSS\inc\xess\xess_d3d12.h"
    if ($useLumaXeSS -and $isD3D12 -and -not (Test-Path $xessHeader)) {
        Write-Warning "XeSS SDK not found ($xessHeader): the addon was built without XeSS, libxess.dll isn't shipped"
    } elseif (($useLumaXeSS -and $isD3D12) -or $useLumaSRBridge -or $useLumaD3D12SR) {
        foreach ($xessDll in @("libxess.dll") + @(if ($useLumaD3D12SR) { "libxess_dx11.dll" })) {
            $xessSrc = Join-Path $repoRoot "Source\External\XeSS\bin\$xessDll"
            if (-not (Test-Path $xessSrc)) {
                Write-Error "$xessDll not found: $xessSrc"
                exit 1
            }
            Copy-Item $xessSrc -Destination $tempDir -Force
        }
    }

    New-Item -ItemType Directory -Path "$tempDir\Licenses" -Force | Out-Null
    if ($useLumaFrameGeneration) {
        $externalDir = Join-Path $repoRoot "Source\External"
        # 32-bit games generate in the SR bridge's helper, which has no XeSS and runs DLSS without Streamline
        $isX64 = $Platform -eq "x64"
        $dlssgDlls = $(if ($isX64) { "*.dll" } else { "nvngx_dlssg.dll" })
        $dlssgLicenses = $(if ($isX64) { "*.license.txt" } else { "nvngx_dlss.license.txt" })
        if ($isX64) {
            foreach ($xefgDll in @("libxess_fg.dll", "libxell.dll")) {
                Copy-Item (Join-Path $externalDir "XeSS\bin\$xefgDll") -Destination $tempDir -Force -ErrorAction Stop
            }
            Copy-Item (Join-Path $externalDir "Streamline\license.txt") -Destination "$tempDir\Licenses\Streamline_LICENSE.txt" -Force -ErrorAction Stop
            Copy-Item (Join-Path $externalDir "XeSS\LICENSE.txt") -Destination "$tempDir\Licenses\XeSS_LICENSE.txt" -Force -ErrorAction Stop
        }
        # In its own folder: NGX loads every feature dll it finds next to the exe
        New-Item -ItemType Directory -Path "$tempDir\Streamline" -Force | Out-Null
        Copy-Item (Join-Path $externalDir "Streamline\bin\$dlssgDlls") -Destination "$tempDir\Streamline" -Force -ErrorAction Stop
        Copy-Item (Join-Path $externalDir "Streamline\bin\$dlssgLicenses") -Destination "$tempDir\Streamline" -Force -ErrorAction Stop
    }

    # The Luma license covers the shipped Luma shaders
    Copy-Item (Join-Path $repoRoot "LICENSE.md") -Destination "$tempDir\Licenses\Luma_LICENSE.md" -Force

    # Addon at the zip root, under the canonical Luma-<Project>.addon name
    Copy-Item $addonFile.FullName -Destination (Join-Path $tempDir "Luma-$Project.addon") -Force

    # dgVoodoo games ship the dgVoodoo build their shader hashes were taken from. Its license allows shipping
    # individual files with a game mod, not bundling it for general use. The Linux zip gets an older build, as
    # 2.87.x fails under Wine/Proton. 2.87.5, 2.87.6 and 2.87.8 emit the same shader hashes as 2.87.3.
    $dgVoodooVersion = "2.87.8"
    $dgVoodooLinuxVersion = "2.81.3"
    if ($useDgVoodoo) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $dgVoodooDir = Join-Path $repoRoot "Source\External\dgVoodoo"
        # The D3D9 VA Fix proxy goes in front of dgVoodoo as d3d9.dll, enabled by the flag file next to it
        $d3d9Path = Join-Path $tempDir "d3d9.dll"
        if ($useD3D9VAFix) {
            $vaFixSrc = Join-Path $repoRoot "Binaries\Win32-$Config\Luma-D3D9-VA-Fix.dll"
            if (-not (Test-Path $vaFixSrc)) {
                Write-Error "Luma-D3D9-VA-Fix.dll not found: $vaFixSrc (build the ""D3D9 VA Fix"" project)"
                exit 1
            }
            Copy-Item $vaFixSrc -Destination (Join-Path $tempDir "d3d9.dll") -Force
            New-Item -ItemType File -Path (Join-Path $tempDir "d3d9_vafix.on") -Force | Out-Null
            # The proxy's CSMT layer (D3D9 calls replayed on a worker thread), enabled by its flag file too
            if ($useD3D9CSMT) {
                New-Item -ItemType File -Path (Join-Path $tempDir "d3d9_csmt.on") -Force | Out-Null
                # The cheaper device lock is written for the Windows zip's dgVoodoo build (its offsets are version specific)
                New-Item -ItemType File -Path (Join-Path $tempDir "d3d9_fastlock.on") -Force | Out-Null
            }
            $d3d9Path = Join-Path $tempDir "d3d9_chain.dll"
        }
        $cplPath = Join-Path $tempDir "dgVoodooCpl.exe"
        $confPath = Join-Path $tempDir "dgVoodoo.conf"
        $stageDgVoodoo = {
            param([string]$Version)
            $archive = [IO.Compression.ZipFile]::OpenRead((Join-Path $dgVoodooDir ("dgVoodoo" + $Version.Replace('.', '_') + ".zip")))
            try {
                # dgVoodoo's D3D9.dll must match the game's architecture (Tales from the Borderlands is x64)
                $dgVoodooArch = if ($Platform -eq "x64") { "x64" } else { "x86" }
                [IO.Compression.ZipFileExtensions]::ExtractToFile($archive.GetEntry("MS/$dgVoodooArch/D3D9.dll"), $d3d9Path, $true)
                [IO.Compression.ZipFileExtensions]::ExtractToFile($archive.GetEntry("dgVoodooCpl.exe"), $cplPath, $true)
            } finally {
                $archive.Dispose()
            }
            # One conf per build: an older build ignores a newer build's conf entirely
            Copy-Item (Join-Path $PSScriptRoot "dgVoodoo\dgVoodoo-$Version.conf") -Destination $confPath -Force
        }
        & $stageDgVoodoo $dgVoodooVersion
    }

    # Zip — next to the addon by default
    if ([string]::IsNullOrEmpty($OutDir)) { $OutDir = $addonFile.DirectoryName }
    $OutDir = $OutDir.TrimEnd('\')
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
    $zipPath = Join-Path $OutDir "$zipName.zip"
    # Same archive as "Compress-Archive", just faster
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    if (Test-Path $zipPath) { Remove-Item $zipPath -Force }
    [IO.Compression.ZipFile]::CreateFromDirectory($tempDir, $zipPath)
    Write-Host "Packaged: $zipPath"

    # The Linux zip only swaps the dgVoodoo files, so it updates a copy instead of compressing everything (DLSS's
    # dll included) again.
    if ($useDgVoodooLinux) {
        & $stageDgVoodoo $dgVoodooLinuxVersion
        $linuxZipPath = Join-Path $OutDir "$zipName-Linux.zip"
        Copy-Item $zipPath -Destination $linuxZipPath -Force
        Compress-Archive -Path $d3d9Path, $cplPath, $confPath -DestinationPath $linuxZipPath -Update
        # CSMT stays off under Wine: untested with the older dgVoodoo there
        if ($useD3D9CSMT) {
            $linuxArchive = [IO.Compression.ZipFile]::Open($linuxZipPath, [IO.Compression.ZipArchiveMode]::Update)
            try {
                $linuxArchive.GetEntry("d3d9_csmt.on").Delete()
                $linuxArchive.GetEntry("d3d9_fastlock.on").Delete()
            } finally {
                $linuxArchive.Dispose()
            }
        }
        Write-Host "Packaged: $linuxZipPath"
    }
} finally {
    # Only remove the unique staging directory created by this invocation.
    $resolvedTempDir = [IO.Path]::GetFullPath($tempDir)
    $tempRoot = [IO.Path]::GetFullPath($env:TEMP).TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
    if ($resolvedTempDir.StartsWith($tempRoot, [StringComparison]::OrdinalIgnoreCase) -and
        (Split-Path $resolvedTempDir -Leaf) -match '^Luma-Package-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $resolvedTempDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}
