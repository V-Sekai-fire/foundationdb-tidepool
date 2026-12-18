#!/usr/bin/env bash
# The authority: Tidepool's UDP server on PORT..PORT+15, with the world's rows in the database
# ops/run-fdb.sh started.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$HERE/build}"
DATA="${DATA:-$HERE/run}"
PORT="${PORT:-7000}"
CLUSTER="$DATA/fdb.cluster"

FDBCLI="$BUILD/bin/fdbcli"
GAME="$BUILD/bin/fdbserver"
[ -x "$GAME" ] || { echo "no fdbserver in $BUILD — run build.sh" >&2; exit 1; }

# The database may still be configuring when this starts.
for _ in $(seq 60); do
  "$FDBCLI" -C "$CLUSTER" --exec 'status minimal' >/dev/null 2>&1 && break
  sleep 1
done

cd "$HERE/layers/tidepool/game"
# The game is a layer: the world's rows are this cluster's keys, so it runs as a role of the server that
# stores them rather than as a program beside it.
exec env HOTSPOT_SEED="${HOTSPOT_SEED:-1}" "$GAME" -r tidepool -C "$CLUSTER" \
  --port "$PORT" --ports 16 --data data --terrain terrain.txt
