#!/usr/bin/env bash
set -euo pipefail

if (( $# )); then
    exec /opt/orc-slicer/orca-slicer "$@"
fi

# xvfb-run sets DISPLAY before the inner Bash expands it.
# shellcheck disable=SC2016
exec xvfb-run -a -s '-screen 0 1600x1000x24 -nolisten tcp' dbus-run-session -- bash -euc '
    openbox &
    x11vnc -display "$DISPLAY" -localhost -rfbport 5900 -forever -shared -nopw &
    websockify --web /usr/share/novnc 6080 127.0.0.1:5900 &
    /opt/orc-slicer/orca-slicer &
    wait -n
'
