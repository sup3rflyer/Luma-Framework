<#
.SYNOPSIS
    Package a Luma game addon locally, replicating the CI packaging
    (.github/workflows/build_and_release.yml "Create ZIP per addon").

.DESCRIPTION
    Produces the same layout the CI ships: a zip containing the addon at the
    root plus a "Luma/" folder (the shaders mount, filtered to this project),
    with the project-level (Core/Textures) folders only included when the
    project opts in via UseLumaFastNoise, plus the runtime DLLs the project
    needs (dxcompiler.dll for DXP, d3dcompiler_47.dll, ReShade as dxgi.dll,
    NGX DLSS and the FidelityFX DX12 dlls for FSR 4 when opted in).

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
            # DXR SM 6.5 shaders ship precompiled in root DXR\*.cso; omit duplicate .hlsl sources & dev-only Luma_BR_DXR_Viewport.hlsl from release zips.
            if ($Mount -eq "Blue Reflection" -and -not $RelativePath -and $entry.Name -eq "DXR" -and $Config -notlike "Development-*") { continue }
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
        # Third party licenses that must ship with the shaders they cover (e.g. the Unreal Engine EULA)
        $isLicense = $entry.Name -match ' EULA\.(txt|md)$'
        if (-not ($isShader -or $isRecipe -or $isTexture -or $isLicense)) { continue }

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
$useLumaFSR4 = (Test-PropEnabled $vcxproj "UseLumaFSR") -and (Test-PropEnabled $vcxproj "UseLumaFSR4")
$useLumaXeSS = Test-PropEnabled $vcxproj "UseLumaXeSS"
$useLumaSRBridge = ($Platform -eq "Win32") -and (Test-PropEnabled $vcxproj "UseLumaSRBridge")
Write-Host "Opt-ins: UseLumaFastNoise=$useLumaFastNoise UseLumaDXP=$useLumaDXP UseLumaNGX=$useLumaNGX UseLumaFSR4=$useLumaFSR4 UseLumaXeSS=$useLumaXeSS UseLumaSRBridge=$useLumaSRBridge"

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
                Where-Object { $_.Name -match [regex]::Escape($Project) }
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
$zipName += ".zip"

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

    # Runtime DLLs (dxcompiler.dll is intentionally not shipped: Luma only uses the
    #    SM5 recipe path, which is native — DXC/DXIL is only needed once SM6 is used)
    $d3dCompilerSrc = if ($Platform -eq "Win32") { Join-Path $repoRoot "Shaders\Decompiler\d3dcompiler_47_x32.dll" }
                      else { Join-Path $repoRoot "Shaders\Decompiler\d3dcompiler_47.dll" }
    if (Test-Path $d3dCompilerSrc) { Copy-Item $d3dCompilerSrc -Destination "$tempDir\Luma" -Force }
    # ReShade: built from the submodule, or else the one that is staged next to the repo
    $reshadeName = if ($Platform -eq "Win32") { "ReShade32.dll" } else { "ReShade64.dll" }
    $reshadeCandidates = @(
        (Join-Path $repoRoot "Source\External\reshade\bin\$Platform\Release\$reshadeName"),
        (Join-Path (Split-Path $repoRoot -Parent) "stage\$reshadeName")
    )
    $reshadeSrc = $reshadeCandidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    if (-not $reshadeSrc) {
        Write-Error "ReShade not found, the addon can't load without it. Looked for: $($reshadeCandidates -join ', ')"
        exit 1
    }
    Write-Host "Using ReShade: $reshadeSrc"
    Copy-Item -LiteralPath $reshadeSrc -Destination (Join-Path $tempDir "dxgi.dll") -Force

    if ($Project -eq "Blue Reflection") {
        # Compiled ahead of time (SM 6.5), and loaded from "DXR" next to the addon
        $dxrSource = Join-Path $repoRoot "Shaders\$Project\DXR"
        $dxrShaders = @(
            "Luma_BR_DXR_UnpackSkin.cso", "Luma_BR_RTShadows.cso", "Luma_BR_RTReflections.cso", "Luma_BR_RTGI.cso",
            "Luma_BR_DXR_Denoise.cso", "Luma_BR_DXR_DenoiseDual.cso", "Luma_BR_DXR_CamCollide.cso"
        )
        $missing = @($dxrShaders | Where-Object { -not (Test-Path -LiteralPath (Join-Path $dxrSource $_) -PathType Leaf) })
        if ($missing.Count -gt 0) {
            Write-Error "Compiled DXR shaders not found in ${dxrSource}: $($missing -join ', ')"
            exit 1
        }
        New-Item -ItemType Directory -Path "$tempDir\DXR" -Force | Out-Null
        foreach ($file in $dxrShaders) { Copy-Item -LiteralPath (Join-Path $dxrSource $file) -Destination "$tempDir\DXR" -Force }

        # Optional button icons, loaded from "ControllerPrompts" next to the addon. Without them the game's stay
        $promptsSource = Join-Path (Split-Path (Split-Path $repoRoot -Parent) -Parent) "Mods\Blue_Reflection\TexturePack\assets\controller_prompts"
        foreach ($family in @("xbox", "playstation", "switch")) {
            $pack = Join-Path $promptsSource "$family\x0_cmn_btn.kslt"
            if (-not (Test-Path -LiteralPath $pack -PathType Leaf)) {
                Write-Host "No controller prompts for ${family}: $pack"
                continue
            }
            New-Item -ItemType Directory -Path "$tempDir\ControllerPrompts\$family" -Force | Out-Null
            Copy-Item -LiteralPath $pack -Destination "$tempDir\ControllerPrompts\$family" -Force
        }

        # Curated per-shot Cutscene DoF overrides (loaded from next to the addon; user-editable & hot-reloadable)
        $cutsceneDofSrc = Join-Path $projectDir "Luma-BlueReflection-CutsceneDoF.txt"
        if (Test-Path -LiteralPath $cutsceneDofSrc -PathType Leaf) {
            Copy-Item -LiteralPath $cutsceneDofSrc -Destination (Join-Path $tempDir "Luma-BlueReflection-CutsceneDoF.txt") -Force
        }
    }
    # The SR bridge's x64 helper (a Luma.sln project, built next to the Win32 addons), which loads the dlls below
    if ($useLumaSRBridge) {
        $helperSrc = Join-Path $repoRoot "Binaries\Win32-$Config\Luma-Upscaler.exe"
        if (-not (Test-Path $helperSrc)) {
            Write-Error "Luma-Upscaler.exe not found: $helperSrc (build the ""SR Bridge Helper"" project)"
            exit 1
        }
        Copy-Item $helperSrc -Destination $tempDir -Force
    }
    if ($useLumaNGX -or $useLumaSRBridge) {
        $ngxBinDir = Join-Path $repoRoot ("Source\External\NGX\bin\" + $(if ($Config -notlike "Development*") { "rel" } else { "dev" }))
        $ngxSrc = Join-Path $ngxBinDir "nvngx_dlss.dll"
        if (Test-Path $ngxSrc) {
            Copy-Item $ngxSrc -Destination $tempDir -Force
            $ngxDlssgSrc = Join-Path $ngxBinDir "nvngx_dlssg.dll"
            if (Test-Path $ngxDlssgSrc) { Copy-Item $ngxDlssgSrc -Destination $tempDir -Force }
            # The license of the DLSS SDK only allows the dlls as a part of an application, together with these terms
            New-Item -ItemType Directory -Path "$tempDir\Licenses" -Force | Out-Null
            Copy-Item (Join-Path $repoRoot "Source\External\NGX\LICENSE.txt") -Destination "$tempDir\Licenses\NVIDIA_DLSS_LICENSE.txt" -Force -ErrorAction Stop
        }
    }
    # FSR 4 loads them from next to the addon (x64 only), and so does the SR bridge's helper
    if (($useLumaFSR4 -and $Platform -ne "Win32") -or $useLumaSRBridge) {
        $ffxDir = Join-Path $repoRoot "Source\External\FidelityFX\bin"
        Copy-Item (Join-Path $ffxDir "*.dll") -Destination $tempDir -Force
        New-Item -ItemType Directory -Path "$tempDir\Licenses" -Force | Out-Null
        Copy-Item (Join-Path $ffxDir "FidelityFX_LICENSE.md") -Destination "$tempDir\Licenses" -Force
    }
    # XeSS loads them from next to the addon (x64 only), and so does the SR bridge's helper
    if (($useLumaXeSS -and $Platform -ne "Win32") -or $useLumaSRBridge) {
        $xessDir = Join-Path $repoRoot "Source\External\XeSS"
        foreach ($dll in @("libxess.dll", "libxess_dx11.dll", "libxess_fg.dll", "libxell.dll")) {
            $dllPath = Join-Path $xessDir "bin\$dll"
            if (Test-Path -LiteralPath $dllPath -PathType Leaf) { Copy-Item -LiteralPath $dllPath -Destination $tempDir -Force }
        }
        New-Item -ItemType Directory -Path "$tempDir\Licenses" -Force | Out-Null
        Copy-Item (Join-Path $xessDir "LICENSE.txt") -Destination "$tempDir\Licenses\XeSS_LICENSE.txt" -Force
        Copy-Item (Join-Path $xessDir "third-party-programs.txt") -Destination "$tempDir\Licenses\XeSS_third-party-programs.txt" -Force
    }

    # The Luma license covers the shipped Luma shaders
    New-Item -ItemType Directory -Path "$tempDir\Licenses" -Force | Out-Null
    Copy-Item (Join-Path $repoRoot "LICENSE.md") -Destination "$tempDir\Licenses\Luma_LICENSE.md" -Force
    # ReShade is shipped as a dll, and the others are a part of it or of the addon. All of them ask for their notice to come along
    $notices = [ordered]@{
        "ReShade_LICENSE.md"     = "Source\External\reshade\LICENSE.md"
        "DearImGui_LICENSE.txt"  = "Source\External\reshade\deps\imgui\LICENSE.txt"
        "MinHook_LICENSE.txt"    = "Source\External\reshade\deps\minhook\LICENSE.txt"
        "SafetyHook_LICENSE.txt" = "Source\External\safetyhook\LICENSE"
        "Zydis_LICENSE.txt"      = "Source\External\zydis\LICENSE"
        "Zycore_LICENSE.txt"     = "Source\External\zydis\dependencies\zycore\LICENSE"
        "NVAPI_LICENSE.txt"      = "Source\External\NVAPI\License.txt"
        "FidelityFX_FSR3_LICENSE.txt" = "Source\External\FidelityFX\FidelityFX\host\backends\dx12\license.txt"
        "THIRD_PARTY_NOTICES.txt" = "Source\Games\$Project\THIRD_PARTY_NOTICES.txt"
    }
    foreach ($notice in $notices.GetEnumerator()) {
        $noticeSrc = Join-Path $repoRoot $notice.Value
        if (Test-Path -LiteralPath $noticeSrc -PathType Leaf) { Copy-Item -LiteralPath $noticeSrc -Destination (Join-Path "$tempDir\Licenses" $notice.Key) -Force }
        elseif ($notice.Key -ne "THIRD_PARTY_NOTICES.txt") { Write-Warning "License not found: $noticeSrc" }
    }

    # Addon at the zip root, under the canonical Luma-<Project>.addon name
    Copy-Item $addonFile.FullName -Destination (Join-Path $tempDir "Luma-$Project.addon") -Force
    $projectReadme = Join-Path $projectDir "README.md"
    if (Test-Path -LiteralPath $projectReadme -PathType Leaf) {
        Copy-Item -LiteralPath $projectReadme -Destination (Join-Path $tempDir "README.md") -Force
    }

    # Zip — next to the addon by default
    if ([string]::IsNullOrEmpty($OutDir)) { $OutDir = $addonFile.DirectoryName }
    $OutDir = $OutDir.TrimEnd('\')
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
    $zipPath = Join-Path $OutDir $zipName
    # Same archive as "Compress-Archive", just faster
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    if (Test-Path $zipPath) { Remove-Item $zipPath -Force }
    [IO.Compression.ZipFile]::CreateFromDirectory($tempDir, $zipPath)
    Write-Host "Packaged: $zipPath"
} finally {
    # Only remove the unique staging directory created by this invocation.
    $resolvedTempDir = [IO.Path]::GetFullPath($tempDir)
    $tempRoot = [IO.Path]::GetFullPath($env:TEMP).TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
    if ($resolvedTempDir.StartsWith($tempRoot, [StringComparison]::OrdinalIgnoreCase) -and
        (Split-Path $resolvedTempDir -Leaf) -match '^Luma-Package-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $resolvedTempDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}
