#!/usr/bin/env bash
# Offline regression for BuildAndLaunchGame.sh --no-launch and the build lease (issue #721). No Unreal Engine is used:
# the test builds a throwaway project and a fake engine (a Build.sh stub that counts its runs, sleeps and fails on
# request) in a temp folder, copies the script into the project's Plugins/VibeUE, and runs it. Linux, macOS, or Git
# Bash on Windows (a `uname` shim makes the script take the Linux path there).
#
#     bash scripts/tests/build_lease_launcher_test.sh        # PASS / FAIL lines, then "RESULT: n passed, m failed"
#
# Exit 0 when every check passes. Takes about a minute.
set -u
repo="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd -P)"
F="$(mktemp -d)"
trap 'rm -rf -- "$F"' EXIT
mkdir -p "$F/proj/Source/FakeProj" "$F/proj/Plugins/VibeUE" "$F/engine/Engine/Build/BatchFiles/Linux" \
    "$F/engine/Engine/Build/BatchFiles/Mac" "$F/engine/Engine/Binaries/Linux" \
    "$F/engine/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS" "$F/shim"
echo '{"FileVersion":3,"EngineAssociation":"0.0"}' > "$F/proj/FakeProj.uproject"
printf 'public class FakeProjEditorTarget : TargetRules {}\n' > "$F/proj/Source/FakeProjEditor.Target.cs"
echo 'int x = 0;' > "$F/proj/Source/FakeProj/x.cpp"

# Fake UBT: counts its runs, sleeps FAKE_BUILD_SECONDS, fails when x.cpp says BREAK or the configuration is Bogus.
cat > "$F/engine/Engine/Build/BatchFiles/Linux/Build.sh" <<'STUB'
#!/usr/bin/env bash
echo "$$ $*" >> "${FAKE_UBT_RUNS:?}"
# On entry: a running commandlet of this test's project (its full .uproject path; other projects' do not count)?
command -v pgrep >/dev/null 2>&1 && pgrep -f "UnrealEditor-Cmd.*$4" >/dev/null 2>&1 && echo "FAKE-UBT: a commandlet was running"
echo "Building $1 ($3) [fake]"
sleep "${FAKE_BUILD_SECONDS:-4}"
cpp="$(dirname "$4")/Source/FakeProj/x.cpp"
if [[ "$3" == Bogus ]]; then echo "No configurations specified for target"; echo ""; echo "Result: Failed (OtherCompilationError)"; exit 6; fi
if grep -q BREAK "$cpp"; then
  echo "[1/2] Compile x.cpp"
  echo "$cpp(1,9): error C2065: 'BREAK': undeclared identifier"
  echo "$cpp(1,9): error C2065: 'BREAK': undeclared identifier"
  echo "Result: Failed (OtherCompilationError)"; exit 6
fi
echo "[1/2] Compile x.cpp"; echo "Result: Succeeded"; exit 0
STUB
cp "$F/engine/Engine/Build/BatchFiles/Linux/Build.sh" "$F/engine/Engine/Build/BatchFiles/Mac/Build.sh"
for e in "$F/engine/Engine/Binaries/Linux/UnrealEditor" "$F/engine/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor"; do
    printf '#!/usr/bin/env bash\necho "fake editor must never run" >&2\nexit 9\n' > "$e"
done
case "$(uname -s)" in
    Linux|Darwin) ;;
    *)  printf '#!/usr/bin/env bash\nif [[ "${1:-}" == "-s" || -z "${1:-}" ]]; then echo Linux; else command uname "$@"; fi\n' > "$F/shim/uname"
        chmod +x "$F/shim/uname"
        export PATH="$F/shim:$PATH" ;;
esac
chmod +x "$F"/engine/Engine/Build/BatchFiles/*/Build.sh "$F/engine/Engine/Binaries/Linux/UnrealEditor" \
    "$F/engine/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor"
tr -d '\r' < "$repo/BuildAndLaunchGame.sh" > "$F/proj/Plugins/VibeUE/BuildAndLaunchGame.sh"
S="$F/proj/Plugins/VibeUE/BuildAndLaunchGame.sh"
OUT="$F/out"; mkdir -p "$OUT"
export UE_ENGINE_ROOT="$F/engine" FAKE_UBT_RUNS="$F/ubt_runs.txt"
LEASE="$F/proj/Saved/VibeUE/Signals/build.json"
LOCK="$F/proj/Saved/VibeUE/Signals/build.lock.d"
: > "$FAKE_UBT_RUNS"

pass=0; fail=0
check() { if [[ "$2" == "$3" ]]; then echo "PASS $1"; pass=$((pass+1)); else echo "FAIL $1: expected [$2] got [$3]"; fail=$((fail+1)); fi; }
runs() { wc -l < "$FAKE_UBT_RUNS" | tr -d ' '; }
field() { tr -d '\n' < "$LEASE" | sed -n "s/.*\"$1\": *\(\"[^\"]*\"\|[^,}]*\).*/\1/p" | tr -d '"'; }

# 1. one --no-launch build
bash "$S" --no-launch > "$OUT/t1.log" 2>&1; check "single build exits 0" 0 $?
check "single build: one UBT run" 1 "$(runs)"
check "single build: lease succeeded" succeeded "$(field status)"
check "single build: BUILD-RESULT line" 1 "$(grep -c '^BUILD-RESULT: status=succeeded exit=0 .*reused=false' "$OUT/t1.log")"
check "single build: no editor started" 0 "$(grep -c 'fake editor must never run' "$OUT/t1.log")"

# 2. two at once: one UBT run; the second reports the first's result; the lease reads running during the build
: > "$FAKE_UBT_RUNS"; echo 'int x = 1;' > "$F/proj/Source/FakeProj/x.cpp"
FAKE_BUILD_SECONDS=6 bash "$S" --no-launch > "$OUT/t2a.log" 2>&1 & a=$!
sleep 1
FAKE_BUILD_SECONDS=6 bash "$S" --no-launch > "$OUT/t2b.log" 2>&1 & b=$!
sleep 3; during="$(field status)/$(field phase)"
wait $a; ea=$?; wait $b; eb=$?
check "twin: both exit 0" "0 0" "$ea $eb"
check "twin: one UBT run" 1 "$(runs)"
check "twin: lease running during the build" running/compiling "$during"
check "twin: second reused the first" 1 "$(grep -c '^BUILD-RESULT: status=succeeded .*reused=true' "$OUT/t2b.log")"

# 3. compile error: both fail, one UBT run, the error is reported by each
: > "$FAKE_UBT_RUNS"; echo 'int x = BREAK;' > "$F/proj/Source/FakeProj/x.cpp"
FAKE_BUILD_SECONDS=5 bash "$S" --no-launch > "$OUT/t3a.log" 2>&1 & a=$!
sleep 1
FAKE_BUILD_SECONDS=5 bash "$S" --no-launch > "$OUT/t3b.log" 2>&1 & b=$!
wait $a; ea=$?; wait $b; eb=$?
check "error twin: both exit 1" "1 1" "$ea $eb"
check "error twin: one UBT run" 1 "$(runs)"
check "error twin: errors=1 (deduplicated)" 1 "$(grep -c '^BUILD-RESULT: status=failed exit=6 .*errors=1 reused=false' "$OUT/t3a.log")"
check "error twin: second reports the error" 1 "$(grep -c "^BUILD-ERROR: .*error C2065: 'BREAK': undeclared identifier" "$OUT/t3b.log")"
check "error twin: lease failed" failed "$(field status)"

# 4. a source edit during the first build: the waiter builds again
: > "$FAKE_UBT_RUNS"; echo 'int x = 4;' > "$F/proj/Source/FakeProj/x.cpp"
FAKE_BUILD_SECONDS=6 bash "$S" --no-launch > "$OUT/t4a.log" 2>&1 & a=$!
sleep 1
FAKE_BUILD_SECONDS=2 bash "$S" --no-launch > "$OUT/t4b.log" 2>&1 & b=$!
sleep 2; echo 'int x = 5;' > "$F/proj/Source/FakeProj/x.cpp"
wait $a; ea=$?; wait $b; eb=$?
check "edit during build: both exit 0" "0 0" "$ea $eb"
check "edit during build: two UBT runs" 2 "$(runs)"
check "edit during build: the waiter says why" 1 "$(grep -c 'changed: building again' "$OUT/t4b.log")"

# 5. a lock left by a dead process is taken over; 6. one held by a live process times out with exit 7
mkdir -p "$LOCK"; echo 999999 > "$LOCK/pid"
FAKE_BUILD_SECONDS=1 bash "$S" --no-launch --lease-timeout 20 > "$OUT/t5.log" 2>&1; check "dead owner: exit 0" 0 $?
check "dead owner: lock taken over" 1 "$(grep -c 'Taking over the build lock of PID 999999' "$OUT/t5.log")"
check "dead owner: lock released after" no "$([[ -d "$LOCK" ]] && echo yes || echo no)"
mkdir -p "$LOCK"; echo $$ > "$LOCK/pid"
bash "$S" --no-launch --lease-timeout 3 > "$OUT/t6.log" 2>&1; check "live owner: exit 7 after --lease-timeout" 7 $?
rm -rf -- "$LOCK"

# 7. a failure without compiler errors reports the end of UBT's output
FAKE_BUILD_SECONDS=0 bash "$S" --no-launch --mode Bogus > "$OUT/t7.log" 2>&1; check "no compiler error: exit 1" 1 $?
check "no compiler error: BUILD-OUTPUT tail" 1 "$(grep -c '^BUILD-OUTPUT: No configurations specified for target' "$OUT/t7.log")"
check "no compiler error: UBT result parsed" 1 "$(grep -c 'ubt="Failed (OtherCompilationError)"' "$OUT/t7.log")"

# 8. --no-launch with --skip-build is refused; 9. SIGTERM mid-build marks the lease cancelled (a background job of a
# non-interactive shell ignores SIGINT, so INT cannot be sent this way; the script traps INT and TERM alike)
bash "$S" --no-launch --skip-build > "$OUT/t8.log" 2>&1; check "--no-launch --skip-build: exit 1" 1 $?
FAKE_BUILD_SECONDS=6 bash "$S" --no-launch > "$OUT/t9.log" 2>&1 & c=$!
sleep 3; kill -TERM $c; wait $c; ec=$?
check "SIGTERM: exit 130" 130 "$ec"
check "SIGTERM: lease cancelled" cancelled "$(field status)"
check "SIGTERM: lock released" no "$([[ -d "$LOCK" ]] && echo yes || echo no)"
sleep 4   # the fake UBT of the stopped script finishes on its own before the temp folder goes

# 10-12. commandlets (UnrealEditor-Cmd -run=...): needs pgrep (Linux, macOS; not Git Bash)
if command -v pgrep >/dev/null 2>&1; then
    # A fake commandlet: a process whose executable is named UnrealEditor-Cmd (a copy of bash; the script only looks at
    # UnrealEditor* executables) and whose arguments name a project and -run=, alive $2 seconds.
    cp "$(command -v bash)" "$F/UnrealEditor-Cmd"
    start_fake_commandlet() { "$F/UnrealEditor-Cmd" -c "sleep $2; :" UnrealEditor-Cmd "$1" -run=FakeCommandlet -unattended & fake_cl=$!; }
    stop_fake_commandlet() { pkill -P "$fake_cl" 2>/dev/null; kill "$fake_cl" 2>/dev/null; wait "$fake_cl" 2>/dev/null; }

    # 10. one of the project: not an editor to close (no MCP, no window: it used to be refused with exit 5 after the
    #     real editor was already closed); the build waits for it to exit
    : > "$FAKE_UBT_RUNS"
    start_fake_commandlet "$F/proj/FakeProj.uproject" 8
    sleep 1
    FAKE_BUILD_SECONDS=1 bash "$S" --no-launch > "$OUT/t10.log" 2>&1 & a=$!
    sleep 3; during="$(field status)/$(field phase)"
    wait $a; ea=$?
    stop_fake_commandlet
    check "commandlet: exit 0" 0 "$ea"
    check "commandlet: lease says waiting while it runs" running/waiting-for-commandlets "$during"
    check "commandlet: one UBT run" 1 "$(runs)"
    check "commandlet: UBT ran only after it exited" 0 "$(grep -c 'FAKE-UBT: a commandlet was running' "$OUT/t10.log")"
    check "commandlet: the wait is reported" yes "$(grep -q 'Waiting for .*commandlet' "$OUT/t10.log" && echo yes || echo no)"

    # 11. one that outlasts --commandlet-timeout: exit 8, nothing closed or built
    : > "$FAKE_UBT_RUNS"
    start_fake_commandlet "$F/proj/FakeProj.uproject" 20
    sleep 1
    FAKE_BUILD_SECONDS=0 bash "$S" --no-launch --commandlet-timeout 3 > "$OUT/t11.log" 2>&1; ec=$?
    stop_fake_commandlet
    check "commandlet timeout: exit 8" 8 "$ec"
    check "commandlet timeout: no UBT run" 0 "$(runs)"
    check "commandlet timeout: lease refused, exit 8" refused/8 "$(field status)/$(field exitCode)"

    # 12. another project's commandlet is left alone and not waited for
    : > "$FAKE_UBT_RUNS"
    start_fake_commandlet "$F/other/Other.uproject" 10
    sleep 1
    FAKE_BUILD_SECONDS=0 bash "$S" --no-launch > "$OUT/t12.log" 2>&1; ec=$?
    stop_fake_commandlet
    check "other project's commandlet: exit 0" 0 "$ec"
    check "other project's commandlet: not waited for" 0 "$(grep -c 'Waiting for .*commandlet' "$OUT/t12.log")"

    # 13. "-run=" inside another argument ('-ExecCmds=echo -run=Cook', one argument) is not a commandlet: the process is
    #     an editor (here one that cannot be asked: its health file names an unused port; with no terminal it gets
    #     --quit-timeout to exit by itself, issue #761), refused with exit 5, not waited for as a commandlet. Only Linux
    #     keeps argument boundaries (/proc/<pid>/cmdline); elsewhere ps joins them.
    if [[ -r /proc/self/cmdline ]]; then
        cp "$(command -v bash)" "$F/UnrealEditor"
        "$F/UnrealEditor" -c "sleep 20; :" UnrealEditor "$F/proj/FakeProj.uproject" '-ExecCmds=echo -run=Cook' & fake_ed=$!
        mkdir -p "$F/proj/Saved/VibeUE/Signals"
        printf '{"pid": %s, "slowTask": false, "modal": false, "mcpPort": 1, "mcpListening": false}\n' "$fake_ed" \
            > "$F/proj/Saved/VibeUE/Signals/editor-$fake_ed-health.json"
        sleep 1
        FAKE_BUILD_SECONDS=0 bash "$S" --no-launch --commandlet-timeout 3 --quit-timeout 3 < /dev/null > "$OUT/t13.log" 2>&1; ec=$?
        kill "$fake_ed" 2>/dev/null; wait "$fake_ed" 2>/dev/null
        check "-run= inside another argument: an editor (exit 5)" 5 "$ec"
        check "-run= inside another argument: not waited for" 0 "$(grep -c 'Waiting for .*commandlet' "$OUT/t13.log")"
    fi

    # 14. a timeout written with a leading zero is decimal ("08" is not octal, which (( )) rejects): it still expires
    : > "$FAKE_UBT_RUNS"
    start_fake_commandlet "$F/proj/FakeProj.uproject" 20
    sleep 1
    FAKE_BUILD_SECONDS=0 bash "$S" --no-launch --commandlet-timeout 08 > "$OUT/t14.log" 2>&1; ec=$?
    stop_fake_commandlet
    check "commandlet timeout 08: exit 8" 8 "$ec"
else
    echo "SKIP commandlet checks: no pgrep here"
fi

echo "RESULT: $pass passed, $fail failed"
((fail == 0))
