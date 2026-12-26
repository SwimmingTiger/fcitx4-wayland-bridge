#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Isolated integration test:
#   private D-Bus session + fake org.fcitx.Fcitx
#   + mock Wayland compositor exposing zwp_input_method_v1
#   + the real fcitx4-wayland-bridge
#
# No real fcitx, KWin, Chromium, or desktop session is touched.

set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

if [ "${FCITX4_BRIDGE_TEST_PRIVATE_BUS:-0}" != "1" ]; then
    if ! command -v dbus-run-session >/dev/null 2>&1; then
        echo "SKIP: dbus-run-session was not found" >&2
        exit 77
    fi
    exec dbus-run-session -- env FCITX4_BRIDGE_TEST_PRIVATE_BUS=1 "$0" "$@"
fi

set -eu

BUILD=$ROOT/build
FAKE=$BUILD/tests/fake-fcitx
MOCK=$BUILD/tests/mock-input-method-server
CANDIDATE=$BUILD/tests/fake-candidate-window
BRIDGE=$BUILD/fcitx4-wayland-bridge

for binary in "$FAKE" "$MOCK" "$BRIDGE"; do
    if [ ! -x "$binary" ]; then
        echo "missing test binary: $binary (run 'make tests')" >&2
        exit 2
    fi
done

TMP=$(mktemp -d "${TMPDIR:-/tmp}/fcitx4-bridge-test.XXXXXX")
RUNTIME=$TMP/runtime
mkdir -p "$RUNTIME"
chmod 700 "$RUNTIME"

FAKE_PID=
MOCK_PID=
BRIDGE_PID=
CANDIDATE_PID=
KEEP_TMP=1

cleanup() {
    for pid in "$BRIDGE_PID" "$MOCK_PID" "$CANDIDATE_PID" "$FAKE_PID"; do
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null || true
        fi
    done
    if [ "$KEEP_TMP" -eq 1 ]; then
        echo "test logs kept in $TMP" >&2
    else
        rm -rf "$TMP"
    fi
}
trap cleanup EXIT INT TERM

fail() {
    echo "FAIL: $*" >&2
    echo "--- fake-fcitx.log ---" >&2
    cat "$TMP/fake-fcitx.log" >&2 2>/dev/null || true
    echo "--- mock-server.log ---" >&2
    cat "$TMP/mock-server.log" >&2 2>/dev/null || true
    echo "--- bridge.log ---" >&2
    cat "$TMP/bridge.log" >&2 2>/dev/null || true
    echo "--- candidate.log ---" >&2
    cat "$TMP/candidate.log" >&2 2>/dev/null || true
    exit 1
}

"$FAKE" > "$TMP/fake-fcitx.log" 2>&1 &
FAKE_PID=$!

n=0
while ! grep -q '^READY$' "$TMP/fake-fcitx.log" 2>/dev/null; do
    if ! kill -0 "$FAKE_PID" 2>/dev/null; then
        fail "fake fcitx exited before acquiring its D-Bus name"
    fi
    n=$((n + 1))
    [ "$n" -lt 100 ] || fail "timed out waiting for fake fcitx"
    sleep 0.1
done

MIRROR_TEST=0
if [ "${FCITX4_BRIDGE_TEST_SKIP_MIRROR:-0}" != "1" ] &&
   [ -n "${DISPLAY:-}" ] &&
   [ -x "$CANDIDATE" ]; then
    "$CANDIDATE" > "$TMP/candidate.log" 2>&1 &
    CANDIDATE_PID=$!
    n=0
    while ! grep -q '^CANDIDATE_READY ' "$TMP/candidate.log" 2>/dev/null; do
        if ! kill -0 "$CANDIDATE_PID" 2>/dev/null; then
            fail "fake candidate window exited before becoming ready"
        fi
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "timed out waiting for fake candidate window"
        sleep 0.1
    done
    MIRROR_TEST=1
fi

if [ "$MIRROR_TEST" -eq 1 ]; then
    XDG_RUNTIME_DIR="$RUNTIME" "$MOCK" bridge-test require-panel \
        > "$TMP/mock-server.log" 2>&1 &
else
    XDG_RUNTIME_DIR="$RUNTIME" "$MOCK" bridge-test \
        > "$TMP/mock-server.log" 2>&1 &
fi
MOCK_PID=$!

n=0
while [ ! -S "$RUNTIME/bridge-test" ]; do
    if ! kill -0 "$MOCK_PID" 2>/dev/null; then
        fail "mock Wayland server exited before creating its socket"
    fi
    n=$((n + 1))
    [ "$n" -lt 100 ] || fail "timed out waiting for mock Wayland socket"
    sleep 0.1
done

XDG_RUNTIME_DIR="$RUNTIME" WAYLAND_DISPLAY=bridge-test \
    "$BRIDGE" --debug > "$TMP/bridge.log" 2>&1 &
BRIDGE_PID=$!

if [ "$MIRROR_TEST" -eq 1 ]; then
    n=0
    while ! grep -q 'frame1=1' "$TMP/mock-server.log" 2>/dev/null; do
        if ! kill -0 "$MOCK_PID" 2>/dev/null; then
            fail "mock server exited before mirror frame 1 was verified"
        fi
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "timed out waiting for mirror frame 1"
        sleep 0.1
    done
    kill -USR1 "$CANDIDATE_PID"

    n=0
    while ! grep -q 'frame2=1' "$TMP/mock-server.log" 2>/dev/null; do
        if ! kill -0 "$MOCK_PID" 2>/dev/null; then
            fail "mock server exited before mirror frame 2 was verified"
        fi
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "timed out waiting for mirror frame 2"
        sleep 0.1
    done
    kill -USR2 "$CANDIDATE_PID"

    n=0
    while ! grep -q '^PANEL_HIDDEN count=1$' "$TMP/mock-server.log" 2>/dev/null; do
        if ! kill -0 "$MOCK_PID" 2>/dev/null; then
            fail "mock server exited before the mirror was hidden"
        fi
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "timed out waiting for mirror hide"
        sleep 0.1
    done

    # Re-show the same candidate window after a hide.  KWin holds the
    # current buffer referenced while the panel is displayed and only
    # releases it when a different buffer replaces it, so this verifies
    # that the bridge uses more than one buffer and does not deadlock on
    # the buffer it left behind when hiding.
    kill -USR2 "$CANDIDATE_PID"

    n=0
    while ! grep -q '^PANEL_COMMIT count=3$' "$TMP/mock-server.log" 2>/dev/null; do
        if ! kill -0 "$MOCK_PID" 2>/dev/null; then
            fail "mock server exited before the re-shown mirror was verified"
        fi
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "timed out waiting for re-shown mirror"
        sleep 0.1
    done
    kill -USR2 "$CANDIDATE_PID"

    n=0
    while ! grep -q '^PANEL_HIDDEN count=2$' "$TMP/mock-server.log" 2>/dev/null; do
        if ! kill -0 "$MOCK_PID" 2>/dev/null; then
            fail "mock server exited before the re-shown mirror was hidden"
        fi
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "timed out waiting for re-shown mirror hide"
        sleep 0.1
    done
fi

n=0
while kill -0 "$BRIDGE_PID" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -lt 150 ] || fail "bridge did not exit after the mock context was deactivated"
    sleep 0.1
done

bridge_rc=0
wait "$BRIDGE_PID" || bridge_rc=$?
BRIDGE_PID=

n=0
while kill -0 "$MOCK_PID" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -lt 100 ] || fail "mock Wayland server did not exit"
    sleep 0.1
done

mock_rc=0
wait "$MOCK_PID" || mock_rc=$?
MOCK_PID=

if kill -0 "$FAKE_PID" 2>/dev/null; then
    kill "$FAKE_PID" 2>/dev/null || true
fi
wait "$FAKE_PID" 2>/dev/null || true
FAKE_PID=

[ "$bridge_rc" -eq 0 ] || fail "bridge exited with status $bridge_rc"
[ "$mock_rc" -eq 0 ] || fail "mock Wayland server exited with status $mock_rc"
grep -q '^MOCK_PASS$' "$TMP/mock-server.log" ||
    fail "mock Wayland server did not report MOCK_PASS"

grep -q '^CALL CreateICv3 ' "$TMP/fake-fcitx.log" ||
    fail "CreateICv3 was not called"
grep -q '^CALL SetCapacity 2$' "$TMP/fake-fcitx.log" ||
    fail "SetCapacity(CAPACITY_PREEDIT) was not called"
grep -q '^CALL FocusIn$' "$TMP/fake-fcitx.log" ||
    fail "FocusIn was not called"
grep -q '^CALL FocusOut$' "$TMP/fake-fcitx.log" ||
    fail "FocusOut was not called"
grep -q '^CALL DestroyIC$' "$TMP/fake-fcitx.log" ||
    fail "DestroyIC was not called"
grep -q 'ProcessKeyEvent keyval=0x61 ' "$TMP/fake-fcitx.log" ||
    fail "fcitx did not receive the 'a' key"
grep -q 'ProcessKeyEvent keyval=0x62 ' "$TMP/fake-fcitx.log" ||
    fail "fcitx did not receive the 'b' key"
grep -q 'ProcessKeyEvent keyval=0x63 ' "$TMP/fake-fcitx.log" ||
    fail "fcitx did not receive the 'c' key"
grep -q 'ProcessKeyEvent keyval=0x64 ' "$TMP/fake-fcitx.log" ||
    fail "fcitx did not receive the 'd' key"

if [ "$MIRROR_TEST" -eq 1 ]; then
    grep -q '^PANEL_OVERLAY$' "$TMP/mock-server.log" ||
        fail "bridge did not create an overlay input-panel surface"
    grep -q 'frame1=1 frame2=0' "$TMP/mock-server.log" ||
        fail "first mirrored candidate frame was not uploaded correctly"
    grep -q 'frame1=0 frame2=1' "$TMP/mock-server.log" ||
        fail "resized candidate frame was not uploaded correctly"
    echo "INTEGRATION PASS: key forwarding, preedit, commit, keysym, deactivate cleanup, candidate mirror"
else
    echo "INTEGRATION PASS: key forwarding, preedit, commit, keysym, deactivate cleanup (candidate mirror skipped: no X11 display)"
fi
KEEP_TMP=0
exit 0
