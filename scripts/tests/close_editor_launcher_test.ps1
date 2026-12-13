# Offline regression for the way BuildAndLaunchGame.ps1 closes a running editor (issues #697 and #761). No Unreal
# Engine and no Unreal editor is used. The "editors" are stand-in processes this test starts: an executable named
# UnrealEditor.exe in a temp folder (a copy of cmd.exe, started hidden, so it has no main window; or a small form
# compiled here, which has one) whose command line names a throwaway project. The MCP endpoint is a stub on a free
# loopback port (a child PowerShell with a TcpListener) that answers the launcher's real requests: no answer, an
# answer listing unsaved packages, a clean answer, or the stand-in ending while the request is in flight. The script
# under test runs whole, as -NoLaunch against a fake engine: exit 0 with one fake UBT run means it went on once the
# editor was gone, exit 5 with none means it refused.
#
# The test stops only processes it started itself, by PID (the stub, the stand-ins); editors of real projects are
# left alone by the script as well (their command lines do not name the throwaway project).
#
#     powershell -NoProfile -ExecutionPolicy Bypass -File scripts\tests\close_editor_launcher_test.ps1
#
# Runs under Windows PowerShell 5.1 and PowerShell 7 (the script under test runs in the same one). Prints PASS / FAIL
# lines and "RESULT: n passed, m failed"; exit 0 when every check passes. Takes about two minutes.
$ErrorActionPreference = "Stop"
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$root = Join-Path ([IO.Path]::GetTempPath()) ("vibeue-close-" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
$proj = Join-Path $root "proj"
$engine = Join-Path $root "engine"
$out = Join-Path $root "out"
$fakeBin = Join-Path $root "fakebin"
$fakeWin = Join-Path $root "fakewin"
$signals = "$proj\Saved\VibeUE\Signals"
foreach ($d in @("$proj\Source\FakeProj", "$proj\Plugins\VibeUE", "$engine\Engine\Build\BatchFiles", $out, $fakeBin, $fakeWin, $signals)) { New-Item -ItemType Directory -Path $d -Force | Out-Null }
$uproject = "$proj\FakeProj.uproject"
Set-Content $uproject '{"FileVersion":3,"EngineAssociation":"0.0"}' -Encoding ascii
Set-Content "$proj\Source\FakeProjEditor.Target.cs" 'public class FakeProjEditorTarget : TargetRules {}' -Encoding ascii
Set-Content "$proj\Source\FakeProj\x.cpp" 'int x = 0;' -Encoding ascii
# Fake UBT: counts its runs and succeeds.
Set-Content "$engine\Engine\Build\BatchFiles\Build.bat" -Encoding ascii -Value @'
@echo off
echo %* >> "%FAKE_UBT_RUNS%"
echo Building %1 (%3) [fake]
echo Result: Succeeded
exit /b 0
'@
# A stand-in that ends by itself once a file appears (an editor that finishes its own shutdown).
Set-Content "$root\waitgo.cmd" -Encoding ascii -Value @'
@echo off
:wait
if exist %1 exit /b 0
ping -n 2 127.0.0.1 >nul
goto wait
'@

# The stub MCP endpoint. One request per connection. What tools/call does is read from $ModeFile on each request
# ({"mode": ..., "pid": ...}): "dirty" answers with two unsaved packages and no quit; "clean" answers with none and a
# quit, then ends the stand-in a second later (in place of quit_editor()); "exit" ends the stand-in and drops the
# connection without an answer (the editor finished exiting while it was asked); anything else drops the connection.
# It ends a process only when the request names it (expected_pid) AND the test named the same PID in $ModeFile.
Set-Content "$root\mcpstub.ps1" -Encoding ascii -Value @'
param([string]$PortFile, [string]$ModeFile, [string]$LogFile)
$ErrorActionPreference = "Stop"
$listener = New-Object Net.Sockets.TcpListener([Net.IPAddress]::Loopback, 0)
$listener.Start()
[IO.File]::WriteAllText($PortFile, "$($listener.LocalEndpoint.Port)")
function Send-Response($Stream, [string]$Status, [string]$Body) {
    $bytes = [Text.Encoding]::UTF8.GetBytes($Body)
    $head = [Text.Encoding]::ASCII.GetBytes("HTTP/1.1 $Status`r`nContent-Type: application/json`r`nMcp-Session-Id: stub`r`nContent-Length: $($bytes.Length)`r`nConnection: close`r`n`r`n")
    $Stream.Write($head, 0, $head.Length)
    $Stream.Write($bytes, 0, $bytes.Length)
    $Stream.Flush()
}
function Stop-StandIn([int]$ProcessId) {
    taskkill /F /T /PID $ProcessId 2>$null | Out-Null
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ((Get-Process -Id $ProcessId -ErrorAction SilentlyContinue) -and $sw.Elapsed.TotalSeconds -lt 10) { Start-Sleep -Milliseconds 100 }
}
while ($true) {
    $client = $listener.AcceptTcpClient()
    try {
        $stream = $client.GetStream()
        $stream.ReadTimeout = 10000
        $buffer = New-Object byte[] 65536
        $data = New-Object IO.MemoryStream
        $text = ""; $headerEnd = -1; $length = 0
        while ($true) {
            $n = $stream.Read($buffer, 0, $buffer.Length)
            if ($n -le 0) { break }
            $data.Write($buffer, 0, $n)
            $text = [Text.Encoding]::ASCII.GetString($data.ToArray())
            if ($headerEnd -lt 0) {
                $headerEnd = $text.IndexOf("`r`n`r`n")
                if ($headerEnd -ge 0) {
                    $m = [regex]::Match($text, '(?im)^Content-Length:\s*(\d+)')
                    if ($m.Success) { $length = [int]$m.Groups[1].Value }
                }
            }
            if ($headerEnd -ge 0 -and ($data.Length - ($headerEnd + 4)) -ge $length) { break }
        }
        $body = if ($headerEnd -ge 0) { $text.Substring($headerEnd + 4) } else { "" }
        $mode = Get-Content -LiteralPath $ModeFile -Raw | ConvertFrom-Json
        if ($body -match '"method":"initialize"') {
            Add-Content $LogFile "initialize"
            Send-Response $stream "200 OK" '{"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-06-18","capabilities":{},"serverInfo":{"name":"stub","version":"1"}}}'
        } elseif ($body -match '"method":"tools/call"') {
            $expected = [int][regex]::Match($body, 'expected_pid = (\d+)').Groups[1].Value
            $mine = ($expected -gt 0 -and $expected -eq [int]$mode.pid)
            Add-Content $LogFile "tools/call mode=$($mode.mode) expected_pid=$expected mine=$mine"
            if ($mode.mode -eq "exit") {
                if ($mine) { Stop-StandIn $expected }
            } elseif ($mode.mode -eq "dirty" -or $mode.mode -eq "clean") {
                $dirty = if ($mode.mode -eq "dirty") { '["/Game/Maps/Unsaved","/Game/Blueprints/BP_Unsaved"]' } else { '[]' }
                $quitting = if ($mode.mode -eq "clean") { 'true' } else { 'false' }
                $payload = '{"pid":' + $expected + ',"project":"stub","dirty":' + $dirty + ',"quitting":' + $quitting + '}'
                $b64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($payload)).Replace('+', '-').Replace('/', '_')
                Send-Response $stream "200 OK" ('{"jsonrpc":"2.0","id":2,"result":{"content":[{"type":"text","text":"VIBEUE697:' + $b64 + ':END"}],"isError":false}}')
                if ($mode.mode -eq "clean" -and $mine) { Start-Sleep -Seconds 1; Stop-StandIn $expected }
            }
        } else {
            Send-Response $stream "202 Accepted" ""
        }
    } catch {
        Add-Content $LogFile "error: $($_.Exception.Message)"
    } finally {
        $client.Close()
    }
}
'@

# The stand-in with a main window: a small form off screen, never activated, not on the taskbar. Arguments: the
# project, "close" (takes WM_CLOSE, then stays alive <seconds> with no window, like an editor releasing its modules)
# or "refuse" (ignores WM_CLOSE, like an editor behind a save prompt), <seconds>.
Set-Content "$root\standin.cs" -Encoding ascii -Value @'
using System;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Forms;
class StandIn : Form {
    [DllImport("user32.dll")] static extern bool ShowWindow(IntPtr window, int command);
    public bool Refuse;
    protected override bool ShowWithoutActivation { get { return true; } }
    protected override CreateParams CreateParams {
        get { CreateParams p = base.CreateParams; p.ExStyle |= 0x08000000 | 0x00000080; return p; }
    }
    protected override void OnShown(EventArgs e) { base.OnShown(e); ShowWindow(Handle, 4); }
    protected override void OnFormClosing(FormClosingEventArgs e) { if (Refuse) e.Cancel = true; base.OnFormClosing(e); }
    [STAThread] static void Main(string[] args) {
        StandIn form = new StandIn();
        form.Refuse = args.Length > 1 && args[1] == "refuse";
        int linger = args.Length > 2 ? int.Parse(args[2]) : 0;
        form.Text = "VibeUE test stand-in";
        form.StartPosition = FormStartPosition.Manual;
        form.Location = new System.Drawing.Point(-32000, -32000);
        form.Size = new System.Drawing.Size(160, 80);
        Application.Run(form);
        Thread.Sleep(linger * 1000);
    }
}
'@

Copy-Item "$env:SystemRoot\System32\cmd.exe" "$fakeBin\UnrealEditor.exe"
Copy-Item (Join-Path $repo "BuildAndLaunchGame.ps1") "$proj\Plugins\VibeUE\BuildAndLaunchGame.ps1"
$script = "$proj\Plugins\VibeUE\BuildAndLaunchGame.ps1"
$lease = "$signals\build.json"
$modeFile = Join-Path $root "stubmode.json"
$portFile = Join-Path $root "stubport.txt"
$env:FAKE_UBT_RUNS = Join-Path $root "ubt_runs.txt"
Set-Content $env:FAKE_UBT_RUNS "" -NoNewline
$psExe = (Get-Process -Id $PID).Path
$script:started = @()

$script:pass = 0; $script:fail = 0
function Check([string]$Name, $Expected, $Actual) {
    if ("$Expected" -eq "$Actual") { "PASS $Name"; $script:pass++ } else { "FAIL ${Name}: expected [$Expected] got [$Actual]"; $script:fail++ }
}
function Runs { @(Get-Content $env:FAKE_UBT_RUNS | Where-Object { $_.Trim() }).Count }
function Reset-Runs { Set-Content $env:FAKE_UBT_RUNS "" -NoNewline }
function Lease { Get-Content $lease -Raw | ConvertFrom-Json }
function Count([string]$Name, [string]$Pattern) { @(Select-String -LiteralPath "$out\$Name.log" -Pattern $Pattern).Count }
function Wait-Until([scriptblock]$Condition, [int]$Seconds) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) { if ($sw.Elapsed.TotalSeconds -ge $Seconds) { return $false }; Start-Sleep -Milliseconds 200 }
    return $true
}
# Starts one invocation of the script in its own process; returns the process (log in $out\<name>.log, lines not
# wrapped at the width of the hidden console, which Windows PowerShell 5.1 would do).
function Start-Invocation([string]$Name, [string]$Arguments) {
    if (Test-Path $lease) { Remove-Item $lease -Force }
    $cmd = "& '$script' -UnrealEnginePath '$engine' $Arguments *>&1 | Out-File -FilePath '$out\$Name.log' -Encoding utf8 -Width 4096; exit `$LASTEXITCODE"
    return Start-Process $psExe -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", $cmd) -WindowStyle Hidden -PassThru
}
function Wait-Invocation($Process) { $Process.WaitForExit(); return $Process.ExitCode }
function Set-StubMode([string]$Mode, [int]$ProcessId) {
    [IO.File]::WriteAllText($modeFile, (@{ mode = $Mode; pid = $ProcessId } | ConvertTo-Json -Compress))
}
# The stand-in's health file: the MCP port is the stub's, listening or not (not listening = the endpoint is gone, so
# the script does not even try). The port is on the command line too, so nothing here can reach a real editor on 8000.
function Set-Health([int]$ProcessId, [bool]$Listening) {
    $h = @{ pid = $ProcessId; updatedUtc = [DateTime]::UtcNow.ToString("o"); slowTask = $false; modal = $false;
            mcpPort = $stubPort; mcpListening = $Listening } | ConvertTo-Json -Compress
    [IO.File]::WriteAllText("$signals\editor-$ProcessId-health.json", $h)
}
# A stand-in with no main window (hidden cmd.exe named UnrealEditor.exe) that runs $Command.
function Start-WindowlessEditor([string]$Command, [bool]$Listening) {
    $p = Start-Process "$fakeBin\UnrealEditor.exe" -WindowStyle Hidden -PassThru `
        -ArgumentList "/c $Command & rem `"$uproject`" -ModelContextProtocolPort=$stubPort"
    $script:started += $p
    Set-Health $p.Id $Listening
    return $p
}
# A stand-in with a main window; $null when the window does not show up (no interactive desktop).
function Start-WindowedEditor([string]$Behaviour, [int]$Seconds) {
    $p = Start-Process "$fakeWin\UnrealEditor.exe" -PassThru -ArgumentList "`"$uproject`" $Behaviour $Seconds -ModelContextProtocolPort=$stubPort"
    $script:started += $p
    Set-Health $p.Id $false
    $shown = Wait-Until { $w = Get-Process -Id $p.Id -ErrorAction SilentlyContinue; $w -and $w.MainWindowHandle -ne [IntPtr]::Zero } 15
    if (-not $shown) { Stop-Started $p; return $null }
    Set-Health $p.Id $false
    return $p
}
# Stops a process this test started (and what it started), by PID.
function Stop-Started($Process) {
    if ($Process -and -not $Process.HasExited) { try { taskkill /F /T /PID $Process.Id 2>$null | Out-Null } catch { } }
}

try {
    $stub = Start-Process powershell -WindowStyle Hidden -PassThru -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$root\mcpstub.ps1`"",
        "-PortFile", "`"$portFile`"", "-ModeFile", "`"$modeFile`"", "-LogFile", "`"$root\stub.log`"")
    $script:started += $stub
    Set-StubMode "none" 0
    if (-not (Wait-Until { Test-Path $portFile } 30)) { throw "the MCP stub did not start" }
    $stubPort = [int](Get-Content $portFile -Raw)

    # 1. the editor finishes exiting while the MCP request is in flight: gone, so the script goes on
    $ed = Start-WindowlessEditor "ping -n 600 127.0.0.1 >nul" $true
    Set-StubMode "exit" $ed.Id
    $code = Wait-Invocation (Start-Invocation "t1" "-NoLaunch")
    Check "exit during the MCP request: exit 0" 0 $code
    Check "exit during the MCP request: the request was in flight" 1 (@(Select-String -LiteralPath "$root\stub.log" -Pattern "tools/call mode=exit expected_pid=$($ed.Id) mine=True").Count)
    Check "exit during the MCP request: seen as exited" 1 (Count "t1" "PID $($ed.Id) exited while it was being asked over MCP")
    Check "exit during the MCP request: not refused" 0 (Count "t1" '^REFUSED')
    Check "exit during the MCP request: one UBT run" 1 (Runs)
    Stop-Started $ed

    # 2. no MCP endpoint and no window (an editor that is shutting down), and it exits during the grace period: the
    #    wait is reported, and the script goes on once it is gone
    Reset-Runs
    $go = Join-Path $root "go2.txt"
    $ed = Start-WindowlessEditor "call `"$root\waitgo.cmd`" `"$go`"" $false
    $a = Start-Invocation "t2" "-NoLaunch"
    $closing = Wait-Until { (Test-Path $lease) -and (Lease).phase -eq "closing-editors" } 60
    Start-Sleep -Seconds 4
    $aliveInGrace = -not $ed.HasExited
    $waitingInGrace = -not $a.HasExited
    Set-Content $go "go"
    $code = Wait-Invocation $a
    Check "windowless, exits in the grace period: lease reached closing-editors" $true $closing
    Check "windowless, exits in the grace period: it was waited for while it ran" "True True" "$aliveInGrace $waitingInGrace"
    Check "windowless, exits in the grace period: exit 0" 0 $code
    Check "windowless, exits in the grace period: the wait is reported" 1 (Count "t2" "PID $($ed.Id) has no main window .*waiting for it to exit \(0/120 s\)")
    Check "windowless, exits in the grace period: exit seen" 1 (Count "t2" "PID $($ed.Id) exited by itself: no force kill")
    Check "windowless, exits in the grace period: not refused" 0 (Count "t2" '^REFUSED')
    Check "windowless, exits in the grace period: ended by itself" $true $ed.HasExited
    Check "windowless, exits in the grace period: one UBT run" 1 (Runs)
    Stop-Started $ed

    # 3. the same, but it outlives -QuitTimeoutSec: refused (exit 5), left running, and told to wait, not to kill
    Reset-Runs
    $ed = Start-WindowlessEditor "ping -n 600 127.0.0.1 >nul" $false
    $code = Wait-Invocation (Start-Invocation "t3" "-NoLaunch -QuitTimeoutSec 4")
    Check "windowless, outlives the timeout: exit 5" 5 $code
    Check "windowless, outlives the timeout: left running" $false $ed.HasExited
    Check "windowless, outlives the timeout: refusal names the state" 1 (Count "t3" "^REFUSED: UnrealEditor \(PID: $($ed.Id)\) is still running after 4 s, with no answer over MCP and no main window")
    Check "windowless, outlives the timeout: told to wait and run again" 1 (Count "t3" "It was not killed: wait for PID $($ed.Id) to exit, then run this script again")
    Check "windowless, outlives the timeout: the kill is not offered as the way on" 0 (Count "t3" 'Close it yourself, or pass -Force to kill it')
    Check "windowless, outlives the timeout: lease refused, exit 5" "refused/5" "$((Lease).status)/$((Lease).exitCode)"
    Check "windowless, outlives the timeout: no UBT run" 0 (Runs)
    Stop-Started $ed

    # 4. the editor answers over MCP with unsaved packages: refused at once with the list, left running
    Reset-Runs
    $ed = Start-WindowlessEditor "ping -n 600 127.0.0.1 >nul" $true
    Set-StubMode "dirty" $ed.Id
    $code = Wait-Invocation (Start-Invocation "t4" "-NoLaunch")
    Check "unsaved packages: exit 5" 5 $code
    Check "unsaved packages: refusal counts them" 1 (Count "t4" "^REFUSED: UnrealEditor \(PID: $($ed.Id)\) has 2 unsaved package\(s\)")
    Check "unsaved packages: listed" 1 (Count "t4" '^\s+/Game/Maps/Unsaved$')
    Check "unsaved packages: no exit wait" 0 (Count "t4" 'waiting for it to exit')
    Check "unsaved packages: left running" $false $ed.HasExited
    Check "unsaved packages: no UBT run" 0 (Runs)
    Stop-Started $ed

    # 5. the editor answers "nothing unsaved", takes the quit and exits (the #697 path, unchanged)
    Reset-Runs
    $ed = Start-WindowlessEditor "ping -n 600 127.0.0.1 >nul" $true
    Set-StubMode "clean" $ed.Id
    $code = Wait-Invocation (Start-Invocation "t5" "-NoLaunch")
    Check "clean over MCP: exit 0" 0 $code
    Check "clean over MCP: asked to quit" 1 (Count "t5" 'Asked it to quit over MCP .*nothing unsaved')
    Check "clean over MCP: exit seen" 1 (Count "t5" "PID $($ed.Id) exited by itself after ")
    Check "clean over MCP: one UBT run" 1 (Runs)
    Stop-Started $ed
    Set-StubMode "none" 0

    # 6-7. editors with a main window (a form compiled here; skipped without the .NET Framework compiler or a desktop)
    $csc = Join-Path $env:WINDIR "Microsoft.NET\Framework64\v4.0.30319\csc.exe"
    $windowed = $false
    if (Test-Path $csc) {
        $lib = $env:LIB; $env:LIB = $null
        try { & $csc /nologo /target:winexe "/out:$fakeWin\UnrealEditor.exe" /r:System.Windows.Forms.dll /r:System.Drawing.dll "$root\standin.cs" | Out-Null } finally { $env:LIB = $lib }
        $windowed = Test-Path "$fakeWin\UnrealEditor.exe"
    }
    $ed = if ($windowed) { Start-WindowedEditor "close" 18 } else { $null }
    if ($ed) {
        # 6. no MCP, a window: asked to close; the window goes at once but the process needs 18 s more (past the 15 s a
        #    window gets): still waited for as an editor that is shutting down, and the script goes on
        Reset-Runs
        $code = Wait-Invocation (Start-Invocation "t6" "-NoLaunch")
        Check "window, closes then exits late: exit 0" 0 $code
        Check "window, closes then exits late: window asked to close" 1 (Count "t6" 'Closing its main window instead')
        Check "window, closes then exits late: then waited for with no window" $true ((Count "t6" "PID $($ed.Id) has no main window .*waiting for it to exit") -ge 1)
        Check "window, closes then exits late: not refused" 0 (Count "t6" '^REFUSED')
        Check "window, closes then exits late: one UBT run" 1 (Runs)
        Stop-Started $ed

        # 7. no MCP, a window that stays open after the close request (a save prompt, a wedged editor): refused after
        #    15 s exactly as before, and left running
        Reset-Runs
        $ed = Start-WindowedEditor "refuse" 0
        $code = Wait-Invocation (Start-Invocation "t7" "-NoLaunch")
        Check "window, stays open: exit 5" 5 $code
        Check "window, stays open: window asked to close once" 1 (Count "t7" 'Closing its main window instead')
        Check "window, stays open: the refusal of before" 1 (Count "t7" "^REFUSED: UnrealEditor \(PID: $($ed.Id)\) is still running and could not be asked whether it has unsaved work")
        Check "window, stays open: left running" $false $ed.HasExited
        Check "window, stays open: no UBT run" 0 (Runs)
        Stop-Started $ed
    } else {
        "SKIP editors with a main window: no .NET Framework C# compiler, or the stand-in's window did not show"
    }
} finally {
    foreach ($p in $script:started) { Stop-Started $p }
    Remove-Item $root -Recurse -Force -ErrorAction SilentlyContinue
}
"RESULT: $($script:pass) passed, $($script:fail) failed"
if ($script:fail -gt 0) { exit 1 }
exit 0
