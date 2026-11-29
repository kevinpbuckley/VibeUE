# Offline regression for BuildAndLaunchGame.ps1 -NoLaunch and the build lease (issue #721). No Unreal Engine is used:
# the test builds a throwaway project and a fake engine (a Build.bat stub that counts its runs, sleeps and fails on
# request) in a temp folder, copies the script into the project's Plugins\VibeUE, and runs it with -UnrealEnginePath.
# No editor is closed or started: none names the throwaway project.
#
#     powershell -NoProfile -ExecutionPolicy Bypass -File scripts\tests\build_lease_launcher_test.ps1
#
# Prints PASS / FAIL lines and "RESULT: n passed, m failed"; exit 0 when every check passes. Takes about a minute.
$ErrorActionPreference = "Stop"
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$root = Join-Path ([IO.Path]::GetTempPath()) ("vibeue-lease-" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
$proj = Join-Path $root "proj"
$engine = Join-Path $root "engine"
$out = Join-Path $root "out"
foreach ($d in @("$proj\Source\FakeProj", "$proj\Plugins\VibeUE", "$engine\Engine\Build\BatchFiles", $out)) { New-Item -ItemType Directory -Path $d -Force | Out-Null }
Set-Content "$proj\FakeProj.uproject" '{"FileVersion":3,"EngineAssociation":"0.0"}' -Encoding ascii
Set-Content "$proj\Source\FakeProjEditor.Target.cs" 'public class FakeProjEditorTarget : TargetRules {}' -Encoding ascii
$cpp = "$proj\Source\FakeProj\x.cpp"
Set-Content $cpp 'int x = 0;' -Encoding ascii
# Fake UBT: counts its runs, sleeps FAKE_BUILD_SECONDS, fails when x.cpp says BREAK or the configuration is Bogus.
Set-Content "$engine\Engine\Build\BatchFiles\Build.bat" -Encoding ascii -Value @'
@echo off
echo %* >> "%FAKE_UBT_RUNS%"
echo Building %1 (%3) [fake]
set /a FAKE_PINGS=%FAKE_BUILD_SECONDS%+1
ping -n %FAKE_PINGS% 127.0.0.1 >nul
if /I "%3"=="Bogus" (
  echo No configurations specified for target
  echo.
  echo Result: Failed ^(OtherCompilationError^)
  exit /b 6
)
findstr /C:BREAK "%~dp4Source\FakeProj\x.cpp" >nul
if not errorlevel 1 (
  echo [1/2] Compile x.cpp
  echo %~dp4Source\FakeProj\x.cpp^(1,9^): error C2065: 'BREAK': undeclared identifier
  echo %~dp4Source\FakeProj\x.cpp^(1,9^): error C2065: 'BREAK': undeclared identifier
  echo Result: Failed ^(OtherCompilationError^)
  exit /b 6
)
echo [1/2] Compile x.cpp
echo Result: Succeeded
exit /b 0
'@
Copy-Item (Join-Path $repo "BuildAndLaunchGame.ps1") "$proj\Plugins\VibeUE\BuildAndLaunchGame.ps1"
$script = "$proj\Plugins\VibeUE\BuildAndLaunchGame.ps1"
$lease = "$proj\Saved\VibeUE\Signals\build.json"
$env:FAKE_UBT_RUNS = Join-Path $root "ubt_runs.txt"
Set-Content $env:FAKE_UBT_RUNS "" -NoNewline

$script:pass = 0; $script:fail = 0
function Check([string]$Name, $Expected, $Actual) {
    if ("$Expected" -eq "$Actual") { "PASS $Name"; $script:pass++ } else { "FAIL ${Name}: expected [$Expected] got [$Actual]"; $script:fail++ }
}
function Runs { @(Get-Content $env:FAKE_UBT_RUNS | Where-Object { $_.Trim() }).Count }
function Reset-Runs { Set-Content $env:FAKE_UBT_RUNS "" -NoNewline }
function Lease { Get-Content $lease -Raw | ConvertFrom-Json }
# Starts one invocation in its own process; returns the process (log in $out\<name>.log).
function Start-Invocation([string]$Name, [string]$Arguments, [int]$Seconds) {
    $env:FAKE_BUILD_SECONDS = "$Seconds"
    $cmd = "& '$script' -UnrealEnginePath '$engine' $Arguments *>&1 | Out-File -FilePath '$out\$Name.log' -Encoding utf8; exit `$LASTEXITCODE"
    return Start-Process powershell -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", $cmd) -WindowStyle Hidden -PassThru
}
function Wait-Invocation($Process) { $Process.WaitForExit(); return $Process.ExitCode }
function Count([string]$Name, [string]$Pattern) { @(Select-String -LiteralPath "$out\$Name.log" -Pattern $Pattern).Count }

try {
    # 1. one -NoLaunch build
    $code = Wait-Invocation (Start-Invocation "t1" "-NoLaunch" 2)
    Check "single build exits 0" 0 $code
    Check "single build: one UBT run" 1 (Runs)
    Check "single build: lease succeeded" "succeeded" (Lease).status
    Check "single build: BUILD-RESULT line" 1 (Count "t1" '^BUILD-RESULT: status=succeeded exit=0 .*reused=false')
    Check "single build: lease file has no BOM" 123 ([IO.File]::ReadAllBytes($lease)[0])

    # 2. two at once (the second as -BuildOnly): one UBT run, the second reports the first's result
    Reset-Runs; Set-Content $cpp 'int x = 1;' -Encoding ascii
    $a = Start-Invocation "t2a" "-NoLaunch" 6
    Start-Sleep -Seconds 2
    $b = Start-Invocation "t2b" "-BuildOnly" 6
    Start-Sleep -Seconds 3
    $during = "$((Lease).status)/$((Lease).phase)"
    $ea = Wait-Invocation $a; $eb = Wait-Invocation $b
    Check "twin: both exit 0" "0 0" "$ea $eb"
    Check "twin: one UBT run" 1 (Runs)
    Check "twin: lease running during the build" "running/compiling" $during
    Check "twin: second reused the first" 1 (Count "t2b" '^BUILD-RESULT: status=succeeded .*reused=true')

    # 3. compile error: both fail, one UBT run, the error reported by each
    Reset-Runs; Set-Content $cpp 'int x = BREAK;' -Encoding ascii
    $a = Start-Invocation "t3a" "-NoLaunch" 5
    Start-Sleep -Seconds 2
    $b = Start-Invocation "t3b" "-NoLaunch" 5
    $ea = Wait-Invocation $a; $eb = Wait-Invocation $b
    Check "error twin: both exit 1" "1 1" "$ea $eb"
    Check "error twin: one UBT run" 1 (Runs)
    Check "error twin: errors=1 (deduplicated)" 1 (Count "t3a" '^BUILD-RESULT: status=failed exit=6 .*errors=1 reused=false')
    Check "error twin: second reports the error" 1 (Count "t3b" "^BUILD-ERROR: .*error C2065: 'BREAK': undeclared identifier")
    Check "error twin: lease failed" "failed" (Lease).status

    # 4. a source edit during the first build: the waiter builds again
    Reset-Runs; Set-Content $cpp 'int x = 4;' -Encoding ascii
    $a = Start-Invocation "t4a" "-NoLaunch" 7
    Start-Sleep -Seconds 2
    $b = Start-Invocation "t4b" "-NoLaunch" 1
    Start-Sleep -Seconds 3
    Set-Content $cpp 'int x = 5;' -Encoding ascii
    $ea = Wait-Invocation $a; $eb = Wait-Invocation $b
    Check "edit during build: both exit 0" "0 0" "$ea $eb"
    Check "edit during build: two UBT runs" 2 (Runs)
    Check "edit during build: the waiter says why" 1 (Count "t4b" 'changed: building again')

    # 5. a lock held by a live process times out with exit 7 (this test holds it)
    $held = [IO.File]::Open("$proj\Saved\VibeUE\Signals\build.lock", 'OpenOrCreate', 'ReadWrite', 'None')
    try { $code = Wait-Invocation (Start-Invocation "t5" "-NoLaunch -LeaseTimeoutSec 3" 0) } finally { $held.Dispose() }
    Check "held lock: exit 7 after -LeaseTimeoutSec" 7 $code

    # 6. a failure without compiler errors reports the end of UBT's output
    $code = Wait-Invocation (Start-Invocation "t6" "-NoLaunch -Mode Bogus" 0)
    Check "no compiler error: exit 1" 1 $code
    Check "no compiler error: BUILD-OUTPUT tail" 1 (Count "t6" '^BUILD-OUTPUT: No configurations specified for target')
    Check "no compiler error: UBT result parsed" 1 (Count "t6" 'ubt="Failed \(OtherCompilationError\)"')

    # 7. -NoLaunch with -SkipBuild is refused
    $code = Wait-Invocation (Start-Invocation "t7" "-NoLaunch -SkipBuild" 0)
    Check "-NoLaunch -SkipBuild: exit 1" 1 $code
} finally {
    Remove-Item $root -Recurse -Force -ErrorAction SilentlyContinue
}
"RESULT: $($script:pass) passed, $($script:fail) failed"
if ($script:fail -gt 0) { exit 1 }
exit 0
