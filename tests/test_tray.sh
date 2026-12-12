# Run under xvfb-run with a fresh IceWM configuration.
set -eu
HOME=$(mktemp -d)
export HOME
app=
cleanup() {
    if [ -n "$app" ]; then kill "$app" 2>/dev/null || true; fi
    kill "$wm" 2>/dev/null || true
    wait
    rm -rf "$HOME"
}
icewm &
wm=$!
trap cleanup EXIT

wait_for_window() {
    for attempt in $(seq 1 100); do
        if xwininfo -name "$1" >/dev/null 2>&1; then return; fi
        sleep 0.05
    done
    echo "Missing window $1" >&2
    exit 1
}

wait_for_window SystemTray
./xkeepawake --paused &
app=$!
title='xkeepawake: Paused (Sleep Allowed)'
wait_for_window "$title"
# A docked window can still be empty if the X server rejects its clip mask.
for attempt in $(seq 1 50); do
    colors=$(import -window "$title" -format '%k' info: 2>/dev/null || true)
    if [ "${colors:-0}" -gt 8 ]; then
        echo "[PASS] IceWM displayed the icon before any interaction"
        exit 0
    fi
    sleep 0.05
done
echo "Blank IceWM tray icon ($colors colours)" >&2
exit 1
