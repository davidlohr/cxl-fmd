# SPDX-License-Identifier: LGPL-2.1
#
# What qemu-cxl-test.sh and qemu-mctp-test.sh share: sourced, not run.
#
# The guest starts cxl-fmd and waits; the tests are tests/qemu/, run here on
# the host with pytest against the guest's port 8080, which QEMU's user
# network forwards to a free port on 127.0.0.1. The guest's console is
# ttyS0, written to serial.log; its ttyS1 is a socket the host writes
# "stop" to when the tests are over. The guest then stops cxl-fmd with
# SIGTERM and prints CXL_FMD_STATUS=<exit code>: a cxl-fmd that crashed, or
# did not shut down cleanly, fails the run even if every test passed.
#
# Callers set SCRIPT_DIR, PROJECT_DIR, QEMU_BIN, TIMEOUT and WORKDIR, and
# may set RUN_DIR, a directory in WORKDIR for the logs of one boot when a
# script boots more than once, and RESTART=1 to have the guest restart
# cxl-fmd once the tests are over, with the same state directory, and the
# tests run again (the guest's "restart" on the same port).

# The work directory, with serial.log and qemu.log, is kept when the run
# fails, or always with KEEP_WORKDIR=1.
RESULT=1
cleanup() {
    [ -n "$QEMU_PID" ] && kill "$QEMU_PID" 2>/dev/null
    [ -n "$TAIL_PID" ] && kill "$TAIL_PID" 2>/dev/null
    [ -n "$WORKDIR" ] && [ -d "$WORKDIR" ] || return 0
    if [ "$RESULT" -ne 0 ] || [ -n "$KEEP_WORKDIR" ]; then
        echo "[*] Logs kept in $WORKDIR"
    else
        rm -rf "$WORKDIR"
    fi
}
trap cleanup EXIT

log() { echo "[*] $*"; }
die() { echo "[ERROR] $*" >&2; exit 1; }

check_host_requirements() {
    command -v python3 &>/dev/null || die "python3 not found"
    python3 -c 'import pytest, requests' 2>/dev/null ||
        die "the tests need python3 with pytest and requests (tests/requirements-test.txt)"
    "$QEMU_BIN" -netdev help 2>&1 | grep -qx user ||
        die "QEMU lacks user networking (slirp), which forwards the Redfish port"
}

copy_binary_with_libs() {
    local binary="$1" destdir="$2" destbin="$3"
    cp "$binary" "$destdir/$destbin"
    chmod +x "$destdir/$destbin"
    ldd "$binary" 2>/dev/null | grep -oP '/[^ ]+' | while read -r lib; do
        [ -f "$lib" ] || continue
        mkdir -p "$destdir$(dirname "$lib")"
        [ -f "$destdir$lib" ] || cp "$lib" "$destdir$lib"
    done
}

free_port() {
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}

# wait_for <extended regex> <seconds>: 0 when the console has a line that
# matches, 1 on timeout, 2 when QEMU is gone first
wait_for() {
    local pattern="$1" deadline=$((SECONDS + $2))
    while [ $SECONDS -lt $deadline ]; do
        grep -q -E "$pattern" "$SERIAL_LOG" 2>/dev/null && return 0
        kill -0 "$QEMU_PID" 2>/dev/null || {
            grep -q -E "$pattern" "$SERIAL_LOG" 2>/dev/null && return 0
            return 2
        }
        sleep 0.2
    done
    return 1
}

# send_control <control socket> <command>: a line to the guest's control port
send_control() {
    python3 - "$1" "$2" <<'EOF'
import socket, sys
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
s.sendall(sys.argv[2].encode() + b"\n")
s.close()
EOF
}

# run_tests <topology>: tests/qemu against the guest at $PORT
run_tests() {
    CXL_FMD_QEMU_URL="http://127.0.0.1:$PORT" CXL_FMD_QEMU_TOPOLOGY="$1" \
        python3 -m pytest -v -rs --tb=short -p no:cacheprovider \
        "$PROJECT_DIR/tests/qemu"
}

# run_qemu_and_test <topology> <kernel command line> <QEMU arguments...>
#
# <topology> names the expectations in tests/qemu/test_qemu.py. Returns 0,
# and sets RESULT to 0, when the tests pass and cxl-fmd exited 0, after a
# restart too with RESTART=1.
run_qemu_and_test() {
    local topology="$1" append="$2" dir="${RUN_DIR:-$WORKDIR}"
    shift 2

    mkdir -p "$dir"
    SERIAL_LOG="$dir/serial.log"
    local ctl="$dir/control.sock" port
    port=$(free_port)
    PORT=$port
    : > "$SERIAL_LOG"

    log "Starting QEMU (Redfish on 127.0.0.1:$port)..."
    "$QEMU_BIN" "$@" \
        -display none -no-reboot -monitor none \
        -append "$append" \
        -chardev "file,id=console,path=$SERIAL_LOG" -serial chardev:console \
        -chardev "socket,id=control,path=$ctl,server=on,wait=off" -serial chardev:control \
        -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:$port-:8080" \
        -device virtio-net-pci,netdev=net0,bus=pcie.0 \
        > "$dir/qemu.log" 2>&1 &
    QEMU_PID=$!
    tail -n +1 -f --pid="$QEMU_PID" "$SERIAL_LOG" &
    TAIL_PID=$!

    local rc=0
    wait_for 'CXL_FMD_READY|CXL_FMD_SETUP_FAILED|CXL_FMD_EXITED' "$TIMEOUT" || rc=$?
    if ! grep -q CXL_FMD_READY "$SERIAL_LOG"; then
        [ $rc -eq 1 ] && log "cxl-fmd was not ready within ${TIMEOUT}s"
        [ $rc -eq 2 ] && { log "QEMU exited:"; cat "$dir/qemu.log"; }
        log "=== TESTS FAILED: cxl-fmd did not start ==="
        return 1
    fi

    log "Running tests/qemu against the guest..."
    local pytest_rc=0
    run_tests "$topology" || pytest_rc=$?

    # Restarted with the same state directory, then the same tests again
    if [ -n "$RESTART" ] && ! grep -q CXL_FMD_EXITED "$SERIAL_LOG"; then
        log "Restarting cxl-fmd in the guest..."
        rc=0
        send_control "$ctl" restart || log "Could not reach the guest's control port"
        wait_for 'CXL_FMD_RESTARTED|CXL_FMD_SETUP_FAILED|CXL_FMD_EXITED' "$TIMEOUT" || rc=$?
        if grep -q CXL_FMD_RESTARTED "$SERIAL_LOG"; then
            log "Running tests/qemu against the guest, after the restart..."
            run_tests "$topology" || pytest_rc=$?
        else
            log "cxl-fmd did not start again ($rc)"
            pytest_rc=1
        fi
    fi

    # Tell the guest to stop cxl-fmd, unless it already exited
    send_control "$ctl" stop || log "Could not reach the guest's control port"
    wait_for 'CXL_FMD_STATUS=' 30 || true
    local deadline=$((SECONDS + 30))
    while kill -0 "$QEMU_PID" 2>/dev/null && [ $SECONDS -lt $deadline ]; do
        sleep 0.2
    done
    kill "$QEMU_PID" 2>/dev/null && log "QEMU did not power off; killed"
    wait "$QEMU_PID" 2>/dev/null || true
    QEMU_PID=""
    wait "$TAIL_PID" 2>/dev/null || true
    TAIL_PID=""
    echo ""

    local status
    status=$(grep -o -E 'CXL_FMD_STATUS=[0-9]+' "$SERIAL_LOG" | tail -1 | cut -d= -f2)
    if grep -q CXL_FMD_EXITED "$SERIAL_LOG"; then
        log "cxl-fmd exited during the tests (status ${status:-unknown})"
    elif [ "$status" != "0" ]; then
        log "cxl-fmd did not shut down cleanly (status ${status:-unknown})"
    fi

    if [ $pytest_rc -eq 0 ] && [ "$status" = "0" ] && ! grep -q CXL_FMD_EXITED "$SERIAL_LOG"; then
        log "=== TESTS PASSED ==="
        RESULT=0
        return 0
    fi
    log "=== TESTS FAILED ==="
    return 1
}
