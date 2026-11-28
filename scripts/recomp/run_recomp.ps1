param(
    [switch]$RecompOnly,
    [switch]$SkipGhidraSeeds,
    [int]$SplitSize = 250
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path "S:\")) {
    . "F:\SH3 REMASTERED\open_dev_shell.ps1"
}

$Root       = "S:\"
$Py         = "S:\.venv\Scripts\python.exe"
$XboxRecomp = "S:\tools\sh3-nx\third_party\xboxrecomp"
$ScriptsDir = "S:\scripts\recomp"
$ExePath    = "S:\game\sh3.exe"
$BuildDir   = "S:\build\recomp"
$GenDir     = "S:\src\recomp\gen"
$ManualC    = "S:\src\recomp\manual_overrides.c"
$Observed   = "S:\scripts\recomp\observed_seeds.txt"
$GhidraJson = Join-Path $BuildDir "ghidra_functions.json"

if (-not (Test-Path $Py))      { throw "Missing venv Python: $Py" }
if (-not (Test-Path $ExePath)) { throw "Missing target binary: $ExePath" }

New-Item -ItemType Directory -Force -Path $BuildDir, $GenDir | Out-Null

$XbePath      = Join-Path $BuildDir "sh3.xbe"
$ImportsJson  = Join-Path $BuildDir "imports.json"
$AnalysisJson = Join-Path $BuildDir "sh3_analysis.json"
$DisasmDir    = Join-Path $BuildDir "disasm"
$SeedsJson    = Join-Path $BuildDir "seeds.json"
$FuncIdDir    = Join-Path $BuildDir "func_id"
$AbiDir       = Join-Path $BuildDir "abi"
$RecompOutDir = Join-Path $BuildDir "recomp"

$swTotal = [System.Diagnostics.Stopwatch]::StartNew()

function Invoke-Step {
    param([string]$Label, [scriptblock]$Action)
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    Write-Host "`n[recomp] $Label..." -ForegroundColor Cyan
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        & $Action
        $rc = $LASTEXITCODE
    }
    finally {
        $ErrorActionPreference = $prevEap
    }
    if ($rc -ne 0) {
        throw "Step '$Label' failed with exit code $rc"
    }
    $sw.Stop()
    Write-Host "[recomp] $Label done in $([math]::Round($sw.Elapsed.TotalSeconds, 1))s" -ForegroundColor Green
}

$prevPythonPath = $env:PYTHONPATH
$env:PYTHONPATH = $XboxRecomp

try {
    if (-not $RecompOnly) {
        Invoke-Step "1/7 Wrap vanilla sh3.exe -> sh3.xbe + imports.json" {
            & $Py (Join-Path $ScriptsDir "pe2xbe.py") $ExePath $XbePath --imports $ImportsJson
        }

        Invoke-Step "2/7 Parse XBE layout (tools.xbe_parser)" {
            & $Py -m tools.xbe_parser $XbePath --json $AnalysisJson --quiet
        }

        Invoke-Step "3/7 Pass-1 disassembly (tools.disasm)" {
            & $Py -m tools.disasm $XbePath --text-only -o $DisasmDir --force *> (Join-Path $BuildDir "disasm_pass1.log")
        }

        Invoke-Step "4/7 Discover hidden/callback function seeds (seeds.py)" {
            $seedArgs = @(
                (Join-Path $ScriptsDir "seeds.py"),
                "--exe", $ExePath,
                "--disasm-dir", $DisasmDir,
                "--observed", $Observed,
                "--out", $SeedsJson
            )
            if (-not $SkipGhidraSeeds -and (Test-Path $GhidraJson)) {
                $seedArgs += @("--ghidra-functions", $GhidraJson)
            }
            & $Py @seedArgs
        }

        Invoke-Step "5/7 Pass-2 seeded disassembly + boundary repair" {
            & $Py -m tools.disasm $XbePath --text-only -o $DisasmDir --force --seed-functions $SeedsJson *> (Join-Path $BuildDir "disasm_pass2.log")
            if ($LASTEXITCODE -ne 0) { return }
            & $Py (Join-Path $ScriptsDir "fix_functions.py") $ExePath (Join-Path $DisasmDir "functions.json")
        }

        Invoke-Step "6/7 Function identification + ABI analysis" {
            & $Py -m tools.func_id $XbePath `
                --functions (Join-Path $DisasmDir "functions.json") `
                --strings   (Join-Path $DisasmDir "strings.json") `
                --xrefs     (Join-Path $DisasmDir "xrefs.json") `
                -o $FuncIdDir *> (Join-Path $BuildDir "func_id.log")
            if ($LASTEXITCODE -ne 0) { return }
            & $Py -m tools.abi_analysis $XbePath `
                --disasm-dir $DisasmDir `
                --func-id-dir $FuncIdDir `
                --output-dir $AbiDir *> (Join-Path $BuildDir "abi.log")
        }
    }

    Invoke-Step "7/7 Lift x86 -> C chunks into $GenDir (tools.recomp)" {
        $recompLog = Join-Path $BuildDir "recomp.log"
        & $Py -m tools.recomp $XbePath `
            --all `
            --split $SplitSize `
            --game-name sh3 `
            --gen-dir $GenDir `
            --setjmp 0x662954 `
            --longjmp 0x6628D8 `
            --exclude-manual $ManualC `
            --disasm-dir $DisasmDir `
            --func-id-dir $FuncIdDir `
            --abi-dir $AbiDir `
            -o $RecompOutDir *> $recompLog
        if ($LASTEXITCODE -eq 0) {
            Select-String -Path $recompLog -Pattern "functions \(|unresolved call targets|unimplemented|Split Translation Complete" |
                ForEach-Object { Write-Host "  $($_.Line)" -ForegroundColor Yellow }
            & $Py (Join-Path $ScriptsDir "apply_hooks.py")
        }
    }
}
finally {
    $env:PYTHONPATH = $prevPythonPath
}

$swTotal.Stop()
Write-Host "`n[recomp] Pipeline complete in $([math]::Round($swTotal.Elapsed.TotalSeconds, 1))s." -ForegroundColor Green
