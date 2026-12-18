#!/usr/bin/env bash
# Stand up a multi-process, multi-ROLE FoundationDB cluster on loopback, to show the transaction system
# scales by instancing roles -- commit proxies, GRV proxies, resolvers, TLogs, storage -- rather than running
# the one-of-each `configure new single memory` floor. Prints the roles the cluster controller actually
# recruited (proof the subsystems are instanced) and leaves the cluster up; the cluster file path is echoed
# as CLUSTER_FILE=<path> on stdout for a caller (e.g. a scaling sweep) to point servers at.
#
# Usage:  run_fdb_cluster.sh [proxies] [grv_proxies] [resolvers] [logs]
set -u -o pipefail

PROXIES=${1:-3}; GRV=${2:-2}; RES=${3:-2}; LOGS=${4:-3}
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
WORK="${FDB_CLUSTER_WORK:-/tmp/tidepool-gate/fdb-cluster}"
CF="$WORK/fdb.cluster"
BASE=4700

nf() { nix build --extra-experimental-features 'nix-command flakes' --no-link --print-out-paths "$REPO#$1" 2>/dev/null; }
FDBSERVER="${FDBSERVER:-$(nf fdb-tools)/bin/fdbserver}"
FDBCLI="${FDBCLI:-$(nf fdb-tools)/bin/fdbcli}"
[ -x "$FDBSERVER" ] && [ -x "$FDBCLI" ] || { echo "CLUSTER_FAIL (binaries missing)"; exit 1; }

# Enough stateless processes for the proxies/grv/resolvers plus the singletons (cluster controller, master,
# ratekeeper, data distributor); logs and storage get their own classed processes.
NSTATELESS=$((PROXIES + GRV + RES + 4)); NSTORAGE=3
pkill -9 -f "$WORK" 2>/dev/null; sleep 1
rm -rf "$WORK" && mkdir -p "$WORK"
echo "scale:scale@127.0.0.1:$BASE" > "$CF"

port=$BASE
start() {
  mkdir -p "$WORK/d$port" "$WORK/l$port"
  "$FDBSERVER" -p "127.0.0.1:$port" -C "$CF" -d "$WORK/d$port" -L "$WORK/l$port" -c "$1" >"$WORK/s$port.log" 2>&1 &
  port=$((port + 1))
}
for i in $(seq 1 $NSTATELESS); do start stateless; done
for i in $(seq 1 $LOGS);       do start log;       done
for i in $(seq 1 $NSTORAGE);   do start storage;   done
echo "=== started $((NSTATELESS + LOGS + NSTORAGE)) fdbserver processes (stateless=$NSTATELESS log=$LOGS storage=$NSTORAGE) ==="

for i in $(seq 1 40); do timeout 6 "$FDBCLI" -C "$CF" --exec "status minimal" >/dev/null 2>&1 && break; sleep 1; done
timeout 30 "$FDBCLI" -C "$CF" --exec \
  "configure new single memory proxies=$PROXIES grv_proxies=$GRV resolvers=$RES logs=$LOGS" >"$WORK/configure.log" 2>&1
for i in $(seq 1 40); do
  timeout 6 "$FDBCLI" -C "$CF" --exec "status minimal" 2>/dev/null | grep -qi 'available' && { HEALTHY=1; break; }
  sleep 1
done
[ -n "${HEALTHY:-}" ] || { echo "CLUSTER_FAIL (not healthy)"; cat "$WORK/configure.log"; timeout 10 "$FDBCLI" -C "$CF" --exec status 2>&1 | tail -30; exit 1; }

# The proof: count the roles the cluster controller recruited across all processes.
timeout 10 "$FDBCLI" -C "$CF" --exec "status json" 2>/dev/null > "$WORK/status.json"
python3 -I - "$WORK/status.json" <<'PY'
import json, sys, collections
d = json.load(open(sys.argv[1]))
roles = collections.Counter()
for p in d.get("cluster", {}).get("processes", {}).values():
    for r in p.get("roles", []):
        roles[r.get("role", "?")] += 1
print("=== recruited roles ===")
for role in ["grv_proxy", "commit_proxy", "proxy", "resolver", "log", "storage",
             "cluster_controller", "master", "ratekeeper", "data_distributor"]:
    if roles.get(role):
        print(f"  {role:20} x{roles[role]}")
print("CLUSTER_UP")
PY
echo "CLUSTER_FILE=$CF"
