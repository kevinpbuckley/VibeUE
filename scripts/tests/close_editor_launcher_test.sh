#!/usr/bin/env bash
# Offline regression for the way BuildAndLaunchGame.sh closes a running editor (issues #697 and #761). No Unreal Engine
# and no Unreal editor is used. The "editors" are stand-in processes this test starts: a copy of bash named
# UnrealEditor whose arguments name a throwaway project. The MCP endpoint is a `curl` shim first on PATH (so no
# request can reach a real editor), told per case what to do: fail (no endpoint), answer with unsaved packages, answer
# clean, or end the stand-in while the request is in flight. The script under test runs whole, as --no-launch against
# a fake engine and without a terminal: exit 0 with one fake UBT run means it went on once the editor was gone, exit 5
# with none means it refused. The test ends only processes it started itself, by PID.
#
#     bash scripts/tests/close_editor_launcher_test.sh       # PASS / FAIL lines, then "RESULT: n passed, m failed"
#
# Linux or macOS (it needs a POSIX ps to find the stand-ins; Git Bash on Windows skips). Exit 0 when every check
# passes. Takes about half a minute.
set -u
repo="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd -P)"
if ! ps -Ao pid=,comm= >/dev/null 2>&1; then
    echo "SKIP: no POSIX ps here (the script finds editors with it)"
    echo "RESULT: 0 passed, 0 failed"
    exit 0
fi
F="$(mktemp -d)"
started=()
stop_started() { local p; for p in "$@"; do pkill -P "$p" 2>/dev/null; kill -KILL "$p" 2>/dev/null; done; return 0; }
trap 'stop_started "${started[@]:-}"; rm -rf -- "$F"' EXIT
mkdir -p "$F/proj/Source/FakeProj" "$F/proj/Plugins/VibeUE" "$F/engine/Engine/Build/BatchFiles/Linux" \
    "$F/engine/Engine/Build/BatchFiles/Mac" "$F/engine/Engine/Binaries/Linux" \
    "$F/engine/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS" "$F/shim" "$F/out"
echo '{"FileVersion":3,"EngineAssociation":"0.0"}' > "$F/proj/FakeProj.uproject"
printf 'public class FakeProjEditorTarget : TargetRules {}\n' > "$F/proj/Source/FakeProjEditor.Target.cs"
echo 'int x = 0;' > "$F/proj/Source/FakeProj/x.cpp"

# Fake UBT: counts its runs and succeeds.
cat > "$F/engine/Engine/Build/BatchFiles/Linux/Build.sh" <<'STUB'
#!/usr/bin/env bash
echo "$$ $*" >> "${FAKE_UBT_RUNS:?}"
echo "Building $1 ($3) [fake]"; echo "Result: Succeeded"; exit 0
STUB
cp "$F/engine/Engine/Build/BatchFiles/Linux/Build.sh" "$F/engine/Engine/Build/BatchFiles/Mac/Build.sh"
for e in "$F/engine/Engine/Binaries/Linux/UnrealEditor" "$F/engine/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor"; do
    printf '#!/usr/bin/env bash\necho "fake editor must never run" >&2\nexit 9\n' > "$e"
done

# The MCP stand-in: curl, as the script calls it. $CURL_SHIM_MODE holds "<mode> <pid>": "dirty" answers with two
# unsaved packages and no quit; "clean" answers with none and a quit, then ends the stand-in a second later (in place
# of quit_editor()); "exit" ends the stand-in and fails like a dropped connection (the editor finished exiting while it
# was asked); anything else fails like a closed port. It ends a process only when the request names it (expected_pid)
# AND the test named the same PID in the mode file.
cat > "$F/shim/curl" <<'SHIM'
#!/usr/bin/env bash
read -r mode pid < "${CURL_SHIM_MODE:?}"
body=""; headers=""
while (($#)); do
    case "$1" in
        --data) body="$2"; shift 2 ;;
        -D) headers="$2"; shift 2 ;;
        *) shift ;;
    esac
done
[[ "$mode" == dirty || "$mode" == clean || "$mode" == exit ]] || exit 7
mine=false
[[ "$body" == *"expected_pid = $pid\\n"* ]] && mine=true
answer() {
    printf '{"jsonrpc":"2.0","id":2,"result":{"content":[{"type":"text","text":"VIBEUE697:%s:END"}]}}\n' \
        "$(printf '%b' "$1" | base64 | tr -d '\n' | tr '+/' '-_')"
}
case "$body" in
    *'"method":"initialize"'*)
        [[ -n "$headers" ]] && printf 'HTTP/1.1 200 OK\r\nMcp-Session-Id: shim\r\n\r\n' > "$headers"
        exit 0 ;;
    *'"method":"tools/call"'*)
        echo "tools/call mode=$mode pid=$pid mine=$mine" >> "${CURL_SHIM_LOG:?}"
        [[ "$mine" == true ]] || exit 7
        case "$mode" in
            exit)
                pkill -P "$pid" 2>/dev/null; kill -KILL "$pid" 2>/dev/null
                while kill -0 "$pid" 2>/dev/null; do sleep 0.2; done
                exit 52 ;;
            dirty) answer "pid=$pid\nquitting=0\ndirty=/Game/Maps/Unsaved\ndirty=/Game/Blueprints/BP_Unsaved" ;;
            clean)
                answer "pid=$pid\nquitting=1"
                ( sleep 1; pkill -P "$pid" 2>/dev/null; kill -KILL "$pid" 2>/dev/null ) >/dev/null 2>&1 & ;;
        esac
        exit 0 ;;
esac
exit 0
SHIM
chmod +x "$F"/engine/Engine/Build/BatchFiles/*/Build.sh "$F/engine/Engine/Binaries/Linux/UnrealEditor" \
    "$F/engine/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor" "$F/shim/curl"
tr -d '\r' < "$repo/BuildAndLaunchGame.sh" > "$F/proj/Plugins/VibeUE/BuildAndLaunchGame.sh"
S="$F/proj/Plugins/VibeUE/BuildAndLaunchGame.sh"
OUT="$F/out"
export UE_ENGINE_ROOT="$F/engine" FAKE_UBT_RUNS="$F/ubt_runs.txt" CURL_SHIM_MODE="$F/curl_mode.txt" CURL_SHIM_LOG="$F/curl.log"
export PATH="$F/shim:$PATH"
LEASE="$F/proj/Saved/VibeUE/Signals/build.json"
: > "$FAKE_UBT_RUNS"; : > "$CURL_SHIM_LOG"

pass=0; fail=0
check() { if [[ "$2" == "$3" ]]; then echo "PASS $1"; pass=$((pass+1)); else echo "FAIL $1: expected [$2] got [$3]"; fail=$((fail+1)); fi; }
runs() { wc -l < "$FAKE_UBT_RUNS" | tr -d ' '; }
field() { [[ -f "$LEASE" ]] && tr -d '\n' < "$LEASE" | sed -n "s/.*\"$1\": *\(\"[^\"]*\"\|[^,}]*\).*/\1/p" | tr -d '"'; }
alive() { kill -0 "$1" 2>/dev/null && echo yes || echo no; }
# A stand-in editor running "$1" (a copy of bash named UnrealEditor; its arguments name the project). It is started
# from a subshell that ends at once, so it is nobody's child here and is gone from the process table when it ends (a
# finished child that was not waited for would still answer kill -0). Its PID is left in $ed.
cp "$(command -v bash)" "$F/UnrealEditor"
start_editor() {
    ed="$( "$F/UnrealEditor" -c "$1" UnrealEditor "$F/proj/FakeProj.uproject" >/dev/null 2>&1 & echo $! )"
    started+=("$ed")
    sleep 1
}
set_mode() { echo "$1 $2" > "$CURL_SHIM_MODE"; }
# Runs the script as an agent or CI does: --no-launch, no terminal on stdin. Log in $OUT/<name>.log.
launch() { local name="$1"; shift; rm -f -- "$LEASE"; bash "$S" --no-launch "$@" < /dev/null > "$OUT/$name.log" 2>&1; }
forever='while :; do sleep 1; done'

# 1. the editor finishes exiting while the MCP request is in flight: gone, so the script goes on
start_editor "$forever"
set_mode exit "$ed"
launch t1; ec=$?
check "exit during the MCP request: exit 0" 0 "$ec"
check "exit during the MCP request: the request was in flight" 1 "$(grep -c "tools/call mode=exit pid=$ed mine=true" "$CURL_SHIM_LOG")"
check "exit during the MCP request: seen as exited" 1 "$(grep -c "PID $ed exited while it was being asked over MCP" "$OUT/t1.log")"
check "exit during the MCP request: not refused" 0 "$(grep -c '^REFUSED' "$OUT/t1.log")"
check "exit during the MCP request: one UBT run" 1 "$(runs)"

# 2. no MCP endpoint (an editor that is shutting down), and it exits during the grace period: the wait is reported, and
#    the script goes on once it is gone
: > "$FAKE_UBT_RUNS"
start_editor "while [[ ! -e '$F/go2' ]]; do sleep 1; done"
set_mode none 0
launch t2 & a=$!
waited=0; while [[ "$(field phase)" != closing-editors ]] && ((waited < 60)); do sleep 1; waited=$((waited + 1)); done
closing="$(field phase)"
sleep 4
during="$(alive "$ed") $(alive "$a")"
touch "$F/go2"
wait $a; ec=$?
check "no MCP, exits in the grace period: lease reached closing-editors" closing-editors "$closing"
check "no MCP, exits in the grace period: it was waited for while it ran" "yes yes" "$during"
check "no MCP, exits in the grace period: exit 0" 0 "$ec"
check "no MCP, exits in the grace period: the wait is reported" 1 "$(grep -c "PID $ed cannot be asked .*waiting up to 120 s for it to exit by itself" "$OUT/t2.log")"
check "no MCP, exits in the grace period: exit seen" 1 "$(grep -c "PID $ed exited by itself: no kill" "$OUT/t2.log")"
check "no MCP, exits in the grace period: not refused" 0 "$(grep -c '^REFUSED' "$OUT/t2.log")"
check "no MCP, exits in the grace period: one UBT run" 1 "$(runs)"

# 3. the same, but it outlives --quit-timeout: refused (exit 5), left running, and told to wait, not to kill
: > "$FAKE_UBT_RUNS"
start_editor "$forever"
launch t3 --quit-timeout 3; ec=$?
check "no MCP, outlives the timeout: exit 5" 5 "$ec"
check "no MCP, outlives the timeout: left running" yes "$(alive "$ed")"
check "no MCP, outlives the timeout: refusal names the state" 1 "$(grep -c "^REFUSED: the editor for FakeProj (PID $ed) gives no answer over MCP and is still running after 3 s" "$OUT/t3.log")"
check "no MCP, outlives the timeout: told to wait and run again" 1 "$(grep -c "It was not signalled: wait for PID $ed to exit, then run this script again" "$OUT/t3.log")"
check "no MCP, outlives the timeout: lease refused, exit 5" refused/5 "$(field status)/$(field exitCode)"
check "no MCP, outlives the timeout: no UBT run" 0 "$(runs)"
stop_started "$ed"

# 4. the editor answers over MCP with unsaved packages: refused at once with the list, left running
: > "$FAKE_UBT_RUNS"
start_editor "$forever"
set_mode dirty "$ed"
launch t4; ec=$?
check "unsaved packages: exit 5" 5 "$ec"
check "unsaved packages: refused" 1 "$(grep -c "^REFUSED: the editor (PID $ed) has unsaved package(s)" "$OUT/t4.log")"
check "unsaved packages: listed" 1 "$(grep -c '^ */Game/Maps/Unsaved$' "$OUT/t4.log")"
check "unsaved packages: no exit wait" 0 "$(grep -c 'to exit by itself' "$OUT/t4.log")"
check "unsaved packages: left running" yes "$(alive "$ed")"
check "unsaved packages: no UBT run" 0 "$(runs)"
stop_started "$ed"

# 5. the editor answers "nothing unsaved", takes the quit and exits (the #697 path, unchanged)
: > "$FAKE_UBT_RUNS"
start_editor "$forever"
set_mode clean "$ed"
launch t5; ec=$?
check "clean over MCP: exit 0" 0 "$ec"
check "clean over MCP: asked to quit" 1 "$(grep -c "Asked PID $ed to quit over MCP" "$OUT/t5.log")"
check "clean over MCP: exit seen" 1 "$(grep -c "PID $ed exited by itself: no kill" "$OUT/t5.log")"
check "clean over MCP: one UBT run" 1 "$(runs)"

# 6. no MCP, with consent (--stop-editor): closed at once as before, no wait
: > "$FAKE_UBT_RUNS"
start_editor "$forever"
set_mode none 0
launch t6 --stop-editor; ec=$?
check "no MCP, --stop-editor: exit 0" 0 "$ec"
check "no MCP, --stop-editor: closed without the wait" "1 0" "$(grep -c "Stopping the running editor for FakeProj (PID $ed)" "$OUT/t6.log") $(grep -c 'to exit by itself' "$OUT/t6.log")"
check "no MCP, --stop-editor: gone" no "$(alive "$ed")"
check "no MCP, --stop-editor: one UBT run" 1 "$(runs)"

echo "RESULT: $pass passed, $fail failed"
((fail == 0))
