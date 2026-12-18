#!/usr/bin/env bash
# The database the world's rows live in: one fdbserver, the RocksDB engine, configured single-node.
# run.sh's memory engine is for a person at a shell; this is durable, so a restart keeps the world, this is the same thing as a service, so the deck can be the
# production box and the process outlives the session that started it.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$HERE/build}"
DATA="${DATA:-$HERE/run}"
FDB_PORT="${FDB_PORT:-4500}"
CLUSTER="$DATA/fdb.cluster"

mkdir -p "$DATA/data" "$DATA/logs"
echo "sidecar:sidecar@127.0.0.1:$FDB_PORT" > "$CLUSTER"

FDBSERVER="$BUILD/bin/fdbserver"
[ -x "$FDBSERVER" ] || { echo "no fdbserver in $BUILD — run build.sh" >&2; exit 1; }

"$FDBSERVER" -p "127.0.0.1:$FDB_PORT" -C "$CLUSTER" -d "$DATA/data" -L "$DATA/logs" &
FDB_PID=$!
trap 'kill "$FDB_PID" 2>/dev/null || true' EXIT

FDBCLI="$(dirname "$FDBSERVER")/fdbcli"
for _ in $(seq 60); do
  "$FDBCLI" -C "$CLUSTER" --exec 'configure new single ssd-rocksdb-v1' >/dev/null 2>&1 && break
  sleep 1
done
"$FDBCLI" -C "$CLUSTER" --exec 'status minimal' || true

wait "$FDB_PID"
