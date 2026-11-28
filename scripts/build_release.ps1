$ErrorActionPreference = "Stop"

. "F:\SH3 REMASTERED\open_dev_shell.ps1"

$Root        = "S:\"
$ReleaseBuild = "S:\build\release"
$StageDir    = "S:\build\release_stage"
$InstallerBld = "S:\build\installer"
$OutDir      = "S:\release"
$XdeltaExe   = "S:\tools\xdelta3\xdelta3.exe"
$SourceSh3   = "S:\game\sh3.exe"

Write-Host "`n=== [1/7] Ensuring static-CRT xdelta3.exe ===" -ForegroundColor Cyan
$needsXdelta = $true
if (Test-Path $XdeltaExe) {
    $deps = & dumpbin /dependents $XdeltaExe 2>&1 | Out-String
    if ($deps -notmatch "VCRUNTIME140\.dll") {
        $needsXdelta = $false
        Write-Host "Using existing static-CRT $XdeltaExe" -ForegroundColor DarkGray
    }
}
if ($needsXdelta) {
    $xdBuild = "S:\build\xdelta3_static"
    if (Test-Path $xdBuild) { Remove-Item $xdBuild -Recurse -Force }
    & cmake -S "S:\tools\deps\xdelta3\xdelta3" -B $xdBuild -G Ninja `
        -DCMAKE_BUILD_TYPE=Release `
        -DCMAKE_POLICY_DEFAULT_CMP0091=NEW `
        -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded `
        -DCMAKE_C_FLAGS_RELEASE="/MT /O2 /Ob2 /DNDEBUG"
    if ($LASTEXITCODE -ne 0) { throw "xdelta3 configure failed" }
    & cmake --build $xdBuild --target xdelta3
    if ($LASTEXITCODE -ne 0) { throw "xdelta3 build failed" }
    New-Item -ItemType Directory -Force -Path "S:\tools\xdelta3" | Out-Null
    Copy-Item "$xdBuild\xdelta3.exe" $XdeltaExe -Force
    Write-Host "Built static-CRT xdelta3.exe -> $XdeltaExe" -ForegroundColor Green
}

Write-Host "`n=== [2/7] Building Release SH3_Definitive.exe ===" -ForegroundColor Cyan
if (-not (Test-Path "$ReleaseBuild\build.ninja")) {
    & cmake -S "S:\" -B $ReleaseBuild -G Ninja -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE -ne 0) { throw "Release CMake configure failed" }
}
& cmake --build $ReleaseBuild --target SH3Recomp
if ($LASTEXITCODE -ne 0) { throw "Release SH3Recomp build failed" }

$TargetExe = "$ReleaseBuild\sh3de.exe"
if (-not (Test-Path $TargetExe)) { throw "Missing Release binary: $TargetExe" }

if (Test-Path $StageDir) { Remove-Item $StageDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Copy-Item $TargetExe "$StageDir\SH3_Definitive.exe" -Force

Write-Host "`n=== [3/7] Generating canonical sh3de.xdelta & verifying round-trip ===" -ForegroundColor Cyan
if (-not (Test-Path $SourceSh3)) { throw "Missing reference S:\game\sh3.exe" }
$sh3Bytes = [System.IO.File]::ReadAllBytes($SourceSh3)
if ($sh3Bytes.Length -ne 3338240) { throw "Unexpected S:\game\sh3.exe size: $($sh3Bytes.Length)" }
$canonOffset = 0x28A000
$canonLen = $sh3Bytes.Length - $canonOffset
$canonBytes = New-Object byte[] $canonLen
[System.Buffer]::BlockCopy($sh3Bytes, $canonOffset, $canonBytes, 0, $canonLen)
$CanonBin = "$StageDir\sh3_canon.bin"
[System.IO.File]::WriteAllBytes($CanonBin, $canonBytes)

$PatchFile = "$StageDir\sh3de.xdelta"
& $XdeltaExe -e -9 -f -s $CanonBin "$StageDir\SH3_Definitive.exe" $PatchFile
if ($LASTEXITCODE -ne 0) { throw "xdelta3 encode failed" }

$VerifyExe = "$StageDir\verify_roundtrip.exe"
& $XdeltaExe -d -f -s $CanonBin $PatchFile $VerifyExe
if ($LASTEXITCODE -ne 0) { throw "xdelta3 round-trip decode failed" }

$hOrig = (Get-FileHash "$StageDir\SH3_Definitive.exe" -Algorithm SHA256).Hash
$hVer  = (Get-FileHash $VerifyExe -Algorithm SHA256).Hash
if ($hOrig -ne $hVer) { throw "xdelta3 round-trip SHA-256 mismatch!" }
Remove-Item $VerifyExe -Force
Write-Host ("Patch verified bit-exact! sh3de.xdelta = {0:N2} MB (SHA-256: {1})" -f ((Get-Item $PatchFile).Length / 1MB), $hOrig.Substring(0, 16)) -ForegroundColor Green

Write-Host "`n=== [4/7] Building standalone SH3DE_Uninstall.exe ===" -ForegroundColor Cyan
& cmake -S "S:\installer" -B $InstallerBld -G Ninja -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE -ne 0) { throw "Installer CMake configure (uninstaller pass) failed" }
& cmake --build $InstallerBld --target SH3DE_Uninstall
if ($LASTEXITCODE -ne 0) { throw "SH3DE_Uninstall build failed" }
$UninstExe = "$InstallerBld\SH3DE_Uninstall.exe"

Write-Host "`n=== [5/7] Writing default sh3_definitive.ini (Classic Camera default) ===" -ForegroundColor Cyan
$DefaultIni = @"
resolution=1920x1080
render_resolution=4096x4096
screen_mode=borderless
vsync=0
fps_cap=2
widescreen_fix=1
modern_ui_widescreen=1
stretch_fill=0
overlay=0
modern_mode=1
camera_mode=0
free_aim=1
modern_hud=1
mouse_sensitivity=1.000
controller_sensitivity=1.900
invert_y=0
fov_ots=70.0
fov_aim=62.0
dx12_aniso_16x=1
dx12_postprocess=1
dx12_exposure=1.040
dx12_contrast=1.070
dx12_saturation=1.020
dx12_sharpen=0.250
dx12_vignette=0.160
dx12_flashlight_boost=1.250
dx12_gamma=1.050
dx12_mvec_enable=1
dx12_upscaler=0
dx12_upscale_quality=0
dx12_frame_gen=0
dx12_fg_backend=0
dx12_reflex=1
dx12_aa_mode=0
dx12_rt_shadows=0
dx12_rt_ao=0
dx12_rt_reflections=0
dx12_rt_pathtracing=0
dx12_rt_shadow_strength=0.780
dx12_rt_ao_strength=0.720
dx12_rt_refl_strength=0.520
master_volume=0.800
control_scheme=0
button_prompts=0
noise_effect=1
"@
$IniPath = "$StageDir\sh3_definitive.ini"
[System.IO.File]::WriteAllText($IniPath, $DefaultIni, [System.Text.UTF8Encoding]::new($false))

Write-Host "`n=== [6/7] Packing payload.zip (zero Konami files) ===" -ForegroundColor Cyan
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$PayloadZip = "$StageDir\payload.zip"
if (Test-Path $PayloadZip) { Remove-Item $PayloadZip -Force }

$zip = [System.IO.Compression.ZipFile]::Open($PayloadZip, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    function Add-ZipEntry($srcFile, $entryName) {
        if (-not (Test-Path $srcFile)) { throw "Missing payload file: $srcFile" }
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
            $zip, $srcFile, $entryName, [System.IO.Compression.CompressionLevel]::Optimal
        ) | Out-Null
    }

    Add-ZipEntry $PatchFile "sh3de.xdelta"
    Add-ZipEntry $XdeltaExe "xdelta3.exe"
    Add-ZipEntry $UninstExe "SH3DE_Uninstall.exe"
    Add-ZipEntry $IniPath   "sh3_definitive.ini"

    Get-ChildItem "S:\assets" -File | ForEach-Object {
        Add-ZipEntry $_.FullName ("assets/" + $_.Name)
    }

    $slDlls = @(
        "sl.interposer.dll",
        "sl.common.dll",
        "sl.dlss.dll",
        "sl.dlss_g.dll",
        "sl.reflex.dll",
        "sl.pcl.dll",
        "nvngx_dlss.dll",
        "nvngx_dlssg.dll"
    )
    foreach ($d in $slDlls) {
        Add-ZipEntry ("S:\tools\deps\streamline\bin\x64\$d") $d
    }

    $ffxDlls = @(
        "amd_fidelityfx_loader_dx12.dll",
        "amd_fidelityfx_upscaler_dx12.dll",
        "amd_fidelityfx_framegeneration_dx12.dll"
    )
    foreach ($d in $ffxDlls) {
        Add-ZipEntry ("S:\tools\deps\FidelityFX-SDK\Kits\FidelityFX\signedbin\$d") $d
    }
} finally {
    $zip.Dispose()
}

Write-Host ("Packed payload.zip = {0:N2} MB" -f ((Get-Item $PayloadZip).Length / 1MB)) -ForegroundColor Green

Write-Host "`n=== [7/7] Compiling single-EXE SH3DE_Setup.exe (RCDATA embedded) ===" -ForegroundColor Cyan
& cmake -S "S:\installer" -B $InstallerBld -G Ninja -DCMAKE_BUILD_TYPE=Release "-DSH3DE_PAYLOAD_ZIP=$PayloadZip"
if ($LASTEXITCODE -ne 0) { throw "Installer CMake configure (setup pass) failed" }
& cmake --build $InstallerBld --target SH3DE_Setup
if ($LASTEXITCODE -ne 0) { throw "SH3DE_Setup build failed" }

$FinalSetup = "$OutDir\SH3DE_Setup.exe"
Copy-Item "$InstallerBld\SH3DE_Setup.exe" $FinalSetup -Force

$setupInfo = Get-Item $FinalSetup
$setupHash = (Get-FileHash $FinalSetup -Algorithm SHA256).Hash
Write-Host "`n============================================================" -ForegroundColor Green
Write-Host "  BUILD COMPLETE: $FinalSetup" -ForegroundColor Green
Write-Host ("  Size   : {0:N2} MB ({1:N0} bytes)" -f ($setupInfo.Length / 1MB), $setupInfo.Length) -ForegroundColor White
Write-Host "  SHA-256: $setupHash" -ForegroundColor White
Write-Host "============================================================" -ForegroundColor Green
