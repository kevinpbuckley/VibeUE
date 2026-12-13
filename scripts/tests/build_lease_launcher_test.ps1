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
# On entry it notes a running commandlet of this test's project (probe.ps1; other projects' commandlets do not count).
Set-Content "$engine\Engine\Build\BatchFiles\probe.ps1" -Encoding ascii -Value @'
$p = $args[0]
$hit = @(Get-CimInstance Win32_Process -Filter "Name = 'UnrealEditor-Cmd.exe'" | Where-Object { $_.CommandLine -and $_.CommandLine.IndexOf($p, [StringComparison]::OrdinalIgnoreCase) -ge 0 })
if ($hit.Count -gt 0) { "FAKE-UBT: a commandlet was running" }
'@
Set-Content "$engine\Engine\Build\BatchFiles\Build.bat" -Encoding ascii -Value @'
@echo off
echo %* >> "%FAKE_UBT_RUNS%"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0probe.ps1" "%~f4"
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
# Fake commandlet: cmd.exe copied as UnrealEditor-Cmd.exe (listed as UnrealEditor*, like Game IQ's background index
# update or a cook): no window, no MCP, a command line naming a project and -run=, alive for $Seconds.
$fakeBin = Join-Path $root "fakebin"
New-Item -ItemType Directory -Path $fakeBin -Force | Out-Null
Copy-Item "$env:SystemRoot\System32\cmd.exe" "$fakeBin\UnrealEditor-Cmd.exe"
function Start-FakeCommandlet([string]$Uproject, [int]$Seconds) {
    return Start-Process "$fakeBin\UnrealEditor-Cmd.exe" -WindowStyle Hidden -PassThru `
        -ArgumentList "/c ping -n $($Seconds + 1) 127.0.0.1 >nul & rem `"$Uproject`" -run=FakeCommandlet -unattended"
}
function Stop-FakeCommandlet($Process) {
    if ($Process -and -not $Process.HasExited) { try { taskkill /F /T /PID $Process.Id 2>$null | Out-Null } catch { } }
}
# Fake editor: cmd.exe copied as UnrealEditor.exe, hidden (no window), naming the project, running $Command. Its health
# file says MCP is not listening (on an unused port), so the script never contacts any editor's MCP server.
Copy-Item "$env:SystemRoot\System32\cmd.exe" "$fakeBin\UnrealEditor.exe"
function Start-FakeEditor([string]$Command, [bool]$SlowTask) {
    $p = Start-Process "$fakeBin\UnrealEditor.exe" -WindowStyle Hidden -PassThru -ArgumentList "/c $Command"
    Set-FakeHealth $p.Id $SlowTask
    return $p
}
function Set-FakeHealth([int]$ProcessId, [bool]$SlowTask) {
    $h = @{ pid = $ProcessId; updatedUtc = [DateTime]::UtcNow.ToString("o"); slowTask = $SlowTask; slowTaskText = "fake";
            modal = $false; mcpPort = 1; mcpListening = $false } | ConvertTo-Json -Compress
    [IO.File]::WriteAllText("$proj\Saved\VibeUE\Signals\editor-$ProcessId-health.json", $h)
}
function Wait-Until([scriptblock]$Condition, [int]$Seconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) { if ($sw.Elapsed.TotalSeconds -ge $Seconds) { return $false }; Start-Sleep -Milliseconds 200 }
    return $true
}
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

    # 8. a commandlet of the project (UnrealEditor-Cmd -run=...): not an editor to close (it has no MCP and no window,
    #    so it used to be refused with exit 5 after the real editor was already closed); the build waits for it to exit
    Reset-Runs
    $cl = Start-FakeCommandlet "$proj\FakeProj.uproject" 9
    Start-Sleep -Seconds 1
    $a = Start-Invocation "t8" "-NoLaunch" 1
    Start-Sleep -Seconds 5
    $during = "$((Lease).status)/$((Lease).phase)"
    $code = Wait-Invocation $a
    Stop-FakeCommandlet $cl
    Check "commandlet: exit 0" 0 $code
    Check "commandlet: lease says waiting while it runs" "running/waiting-for-commandlets" $during
    Check "commandlet: one UBT run" 1 (Runs)
    Check "commandlet: UBT ran only after it exited" 0 (Count "t8" 'FAKE-UBT: a commandlet was running')
    Check "commandlet: the wait is reported" $true ((Count "t8" 'Waiting for .*commandlet') -ge 1)

    # 9. a commandlet that outlasts -CommandletTimeoutSec: exit 8, nothing closed or built
    Reset-Runs
    $cl = Start-FakeCommandlet "$proj\FakeProj.uproject" 20
    Start-Sleep -Seconds 1
    $code = Wait-Invocation (Start-Invocation "t9" "-NoLaunch -CommandletTimeoutSec 3" 0)
    Stop-FakeCommandlet $cl
    Check "commandlet timeout: exit 8" 8 $code
    Check "commandlet timeout: no UBT run" 0 (Runs)
    Check "commandlet timeout: lease refused, exit 8" "refused/8" "$((Lease).status)/$((Lease).exitCode)"

    # 10. another project's commandlet is left alone and not waited for
    Reset-Runs
    $cl = Start-FakeCommandlet "$root\other\Other.uproject" 10
    Start-Sleep -Seconds 1
    $code = Wait-Invocation (Start-Invocation "t10" "-NoLaunch" 0)
    Stop-FakeCommandlet $cl
    Check "other project's commandlet: exit 0" 0 $code
    Check "other project's commandlet: not waited for" 0 (Count "t10" 'Waiting for .*commandlet')


    # A backup whose file name starts with our entire project path belongs to another project.
    $cl = Start-FakeCommandlet "$proj\FakeProj.uproject.backup.uproject" 16
    Start-Sleep -Seconds 1
    $code = Wait-Invocation (Start-Invocation "prefix" "-NoLaunch -CommandletTimeoutSec 1" 0)
    Stop-FakeCommandlet $cl
    Check "similar project path: exit 0" 0 $code
    Check "similar project path: no wait" 0 (Count "prefix" 'Waiting for .*commandlet')
    # 11. "-run=" inside another argument ("-ExecCmds=echo -run=Cook") is not a commandlet: the process is an editor
    #     (here one that cannot be asked over MCP and has no window: it gets -QuitTimeoutSec to exit by itself, issue
    #     #761, and is then refused with exit 5; it is not waited for as a commandlet)
    $ed = Start-FakeEditor "ping -n 30 127.0.0.1 >nul & rem `"$proj\FakeProj.uproject`" `"-ExecCmds=echo -run=Cook`"" $false
    Start-Sleep -Seconds 1
    $code = Wait-Invocation (Start-Invocation "t11" "-NoLaunch -CommandletTimeoutSec 3 -QuitTimeoutSec 3" 0)
    Stop-FakeCommandlet $ed
    Check "-run= inside another argument: an editor (exit 5)" 5 $code
    Check "-run= inside another argument: not waited for" 0 (Count "t11" 'Waiting for .*commandlet')

    # 12. -Force kills an editor that cannot be asked (after the -QuitTimeoutSec it gets to exit by itself, issue #761),
    #     but not the commandlet it started (its child) while it was busy;
    #     the build then waits for that commandlet (phase waiting-for-commandlets) and gives up with exit 8, editor closed
    Reset-Runs
    $go = Join-Path $root "go.txt"
    Set-Content "$root\linger.cmd" -Encoding ascii -Value '@ping -n %1 127.0.0.1 >nul'
    Set-Content "$root\spawn.cmd" -Encoding ascii -Value @"
@echo off
:wait
if not exist "$go" (ping -n 2 127.0.0.1 >nul & goto wait)
start "" /b "$fakeBin\UnrealEditor-Cmd.exe" /c call "$root\linger.cmd" 40 "$proj\FakeProj.uproject" -run="FakeCommandlet"
ping -n 60 127.0.0.1 >nul
"@
    $ed = Start-FakeEditor "call `"$root\spawn.cmd`" & rem `"$proj\FakeProj.uproject`"" $true
    $a = Start-Invocation "t12" "-NoLaunch -Force -CommandletTimeoutSec 4 -QuitTimeoutSec 10" 0
    $closing = Wait-Until { (Test-Path $lease) -and (Lease).phase -eq "closing-editors" } 30
    Set-Content $go "go"
    $child = $null
    Wait-Until { $script:child = Get-CimInstance Win32_Process -Filter "Name = 'UnrealEditor-Cmd.exe' AND ParentProcessId = $($ed.Id)"; [bool]$script:child } 15 | Out-Null
    Set-FakeHealth $ed.Id $false
    $phase2 = Wait-Until { $l = Lease; $l.phase -eq "waiting-for-commandlets" -or $l.status -ne "running" } 30
    $during = (Lease).phase
    $code = Wait-Invocation $a
    $childAlive = [bool]($child -and (Get-Process -Id $child.ProcessId -ErrorAction SilentlyContinue))
    $editorGone = $ed.HasExited
    if ($childAlive) { try { taskkill /F /T /PID $child.ProcessId 2>$null | Out-Null } catch { } }
    Stop-FakeCommandlet $ed
    Check "child commandlet: lease reached closing-editors" $true $closing
    Check "child commandlet: started by the editor" $true ([bool]$child)
    Check "child commandlet: editor killed (-Force)" $true $editorGone
    Check "child commandlet: commandlet left running" $true $childAlive
    Check "child commandlet: second wait in the lease" "waiting-for-commandlets" $during
    Check "child commandlet: exit 8" 8 $code
    Check "child commandlet: lease says the editor was closed" $true ((Lease).diagnostic -like "*the editor was closed*")
    Check "child commandlet: no UBT run" 0 (Runs)
} finally {
    Remove-Item $root -Recurse -Force -ErrorAction SilentlyContinue
}
"RESULT: $($script:pass) passed, $($script:fail) failed"
if ($script:fail -gt 0) { exit 1 }
exit 0
