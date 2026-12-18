#!/usr/bin/env bash
# Tidepool on FoundationDB: the challenge's run.sh. One box, one process tree, everything in memory.
#
#   run.sh            # HOTSPOT_SEED and PORT (default 7000) come from the environment
#
# It starts a single-node FoundationDB with the memory engine, configures it, and starts the game server
# on PORT..PORT+15. The world's rows live in that database: a player's position, the entity rows and the
# USE balances are FDB keys, so the authority is a FoundationDB application and not a game with a
# database attached.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PORT="${PORT:-7000}"

SEED="${HOTSPOT_SEED:-1}"
BUILD="${BUILD:-$HERE/build}"
DATA="${DATA:-$HERE/run}"
rm -rf "$DATA"; mkdir -p "$DATA/data" "$DATA/logs"

FDBSERVER="$BUILD/bin/fdbserver"
[ -x "$FDBSERVER" ] || FDBSERVER="$(find "$BUILD" -name fdbserver -type f -perm -u+x | head -1)"
[ -n "$FDBSERVER" ] && [ -x "$FDBSERVER" ] || { echo "no fdbserver in $BUILD — run build.sh"; exit 1; }
: # The game is a role of the server it stores its rows in, so there is no separate game binary.

CLUSTER="$DATA/fdb.cluster"
echo "sidecar:sidecar@127.0.0.1:4500" > "$CLUSTER"

# The database: one process, the memory engine. The challenge box is 16 GB and everything is in memory.
"$FDBSERVER" -p 127.0.0.1:4500 -C "$CLUSTER" -d "$DATA/data" -L "$DATA/logs" > "$DATA/fdbserver.out" 2>&1 &
FDB_PID=$!
trap 'kill $FDB_PID 2>/dev/null || true' EXIT

FDBCLI="$(dirname "$FDBSERVER")/fdbcli"
for _ in $(seq 60); do
  "$FDBCLI" -C "$CLUSTER" --exec 'configure new single memory' >/dev/null 2>&1 && break
  sleep 1
done
"$FDBCLI" -C "$CLUSTER" --exec 'status minimal' || true

cd "$HERE/layers/tidepool/game"
exec env HOTSPOT_SEED="$SEED" "$FDBSERVER" -r tidepool -C "$CLUSTER" --port "$PORT" --data data --terrain terrain.txt
