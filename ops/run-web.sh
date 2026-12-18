#!/usr/bin/env bash
# The browser's door: the client's files and its WebSocket on one port, forwarded to the authority's UDP.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$HERE/build}"
PORT="${PORT:-7000}"
WS_PORT="${WS_PORT:-10000}"

exec "$BUILD/bin/ws_bridge" --ws-port "$WS_PORT" --udp-port "$PORT" --web-root "$HERE/layers/tidepool/game/web"
