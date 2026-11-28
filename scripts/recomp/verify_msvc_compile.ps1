param(
    [int]$MaxFiles = 0
)

$ErrorActionPreference = "Stop"

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    . "F:\SH3 REMASTERED\open_dev_shell.ps1"
}

$GenDir = "S:\src\recomp\gen"
$ObjDir = "S:\build\recomp\obj"
$Manual = "S:\src\recomp\manual_overrides.c"

New-Item -ItemType Directory -Force -Path $ObjDir | Out-Null

$cFiles = @(Get-ChildItem -Path $GenDir -Filter "*.c" | Sort-Object Name | Select-Object -ExpandProperty FullName)
if ($cFiles.Count -eq 0) {
    throw "No generated .c files found in $GenDir"
}
if ($MaxFiles -gt 0 -and $cFiles.Count -gt $MaxFiles) {
    $cFiles = $cFiles[0..($MaxFiles - 1)]
}
if (Test-Path $Manual) {
    $cFiles += $Manual
}

$rspPath = "S:\build\recomp\msvc_verify.rsp"
$rspLines = @(
    "/nologo",
    "/c",
    "/O2",
    "/w",
    "/MP",
    "/std:c11",
    "/IS:\src\recomp\gen",
    "/FoS:\build\recomp\obj\"
) + $cFiles
$rspLines | Set-Content -Path $rspPath -Encoding ASCII

Write-Host "[msvc-gate] Compiling $($cFiles.Count) C files with MSVC x64 (/O2 /std:c11 /w /MP)..." -ForegroundColor Cyan
$sw = [System.Diagnostics.Stopwatch]::StartNew()
& cl.exe "@$rspPath"
$exitCode = $LASTEXITCODE
$sw.Stop()

if ($exitCode -ne 0) {
    throw "MSVC compile verification failed with exit code $exitCode after $([math]::Round($sw.Elapsed.TotalSeconds, 1))s"
}

$objCount = (Get-ChildItem -Path $ObjDir -Filter "*.obj").Count
Write-Host "[msvc-gate] PASS: Compiled $($cFiles.Count) translation units -> $objCount .obj files in $([math]::Round($sw.Elapsed.TotalSeconds, 1))s (0 errors)." -ForegroundColor Green
