#!/usr/bin/env bash
# Stand up a role-scaled, core-pinned FoundationDB cluster on the gate engine (triple ssd-rocksdb-v1), to test
# whether write throughput scales when the transaction system is instanced across cores rather than crammed
# one-of-each onto a few co-located processes. The default gate cluster (fdb_up.sh) runs every role on ~3
# processes sharing cores; here each fdbserver process is taskset-pinned to a physical core, and the role
# counts (commit proxies, resolvers, TLogs, storage servers) are explicit. More storage servers give the data
# distributor room to build more storage teams, so a large enough keyspace splits into more shards.
#
# Prints the roles the cluster controller recruited (the proof the subsystems are instanced) and leaves the
# cluster up; echoes CLUSTER_FILE=<path> for a load sweep to point at. The caller tears it down (fdb_down.sh
# or pkill on the work dir). No memory/ssd fallback -- both engines are blocklisted.
#
# Usage:  fdb_up_scaled.sh [commit_proxies] [grv_proxies] [resolvers] [logs] [storage]
#   Env: FDB_SCALED_WORK (work dir), PIN=0 to disable core pinning (for an unpinned control).
set -u -o pipefail

COMMIT_PROXIES=${1:-3}; GRV=${2:-1}; RESOLVERS=${3:-2}; LOGS=${4:-3}; STORAGE=${5:-6}
PIN=${PIN:-1}
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
WORK="${FDB_SCALED_WORK:-/tmp/claude-1000/s/633613458225/scratchpad/fdb-scaled}"
CF="$WORK/fdb.cluster"
BASE=4800
CORES=8 # Ryzen 7 3800X: logical CPUs 0-7 are 8 distinct physical cores (8-15 are their SMT siblings)

nf() { nix build --extra-experimental-features 'nix-command flakes' --no-link --print-out-paths "$REPO#$1" 2>/dev/null; }
FDBSERVER="${FDBSERVER:-$(nf fdb-tools)/bin/fdbserver}"
FDBCLI="${FDBCLI:-$(nf fdb-tools)/bin/fdbcli}"
[ -x "$FDBSERVER" ] && [ -x "$FDBCLI" ] || { echo "SCALED_FAIL (binaries missing)"; exit 1; }

# Stateless processes host the proxies, grv proxies, resolvers, and the four singletons (cluster controller,
# master, ratekeeper, data distributor); logs and storage get their own classed processes.
# One stateless process per proxy/grv/resolver so each lands on its own core, plus one that the four
# lightweight singletons (cluster controller, master, ratekeeper, data distributor) share.
NSTATELESS=$((COMMIT_PROXIES + GRV + RESOLVERS + 1))
pkill -9 -f "$WORK" 2>/dev/null; sleep 1
rm -rf "$WORK" && mkdir -p "$WORK"
# Every process is a coordinator-eligible peer; one coordinator address is enough for a loopback test cluster.
echo "scaled:scaled@127.0.0.1:$BASE" > "$CF"

port=$BASE
coreIndex=0
start() {
	mkdir -p "$WORK/d$port" "$WORK/l$port"
	local pin=()
	if [ "$PIN" = 1 ]; then
		pin=(taskset -c "$((coreIndex % CORES))")
	fi
	"${pin[@]}" "$FDBSERVER" -p "127.0.0.1:$port" -C "$CF" -d "$WORK/d$port" -L "$WORK/l$port" \
		--locality-zoneid "z$port" --locality-machineid "m$port" -c "$1" >"$WORK/s$port.log" 2>&1 &
	port=$((port + 1))
	coreIndex=$((coreIndex + 1))
}
# Storage and logs first so they land on the low cores; stateless and singletons fill the rest.
for i in $(seq 1 "$STORAGE"); do start storage; done
for i in $(seq 1 "$LOGS");    do start log;     done
for i in $(seq 1 "$NSTATELESS"); do start stateless; done
TOTAL=$((STORAGE + LOGS + NSTATELESS))
echo "=== started $TOTAL fdbserver processes (storage=$STORAGE log=$LOGS stateless=$NSTATELESS, pin=$PIN) across $CORES cores ==="

# A fresh, unconfigured cluster blocks `status minimal`, so configure directly (fdbcli creates the
# database), retrying until it takes; re-running `configure new` once created prints "already", which ends
# the loop. Configuring before polling health is the point: waiting on `status minimal` first hangs on a
# never-configured cluster, which is why nothing came up before.
sleep 2
for i in $(seq 1 20); do
	timeout 40 "$FDBCLI" -C "$CF" --exec \
		"configure new triple ssd-rocksdb-v1 commit_proxies=$COMMIT_PROXIES grv_proxies=$GRV resolvers=$RESOLVERS logs=$LOGS" \
		>"$WORK/configure.log" 2>&1
	grep -qiE 'created|already|exists|configured' "$WORK/configure.log" && break
	sleep 2
done
for i in $(seq 1 60); do
	timeout 6 "$FDBCLI" -C "$CF" --exec "status minimal" 2>/dev/null | grep -qi 'available' && { HEALTHY=1; break; }
	sleep 1
done
[ -n "${HEALTHY:-}" ] || { echo "SCALED_FAIL (not healthy)"; cat "$WORK/configure.log"; timeout 10 "$FDBCLI" -C "$CF" --exec status 2>&1 | tail -30; exit 1; }

timeout 12 "$FDBCLI" -C "$CF" --exec "status json" 2>/dev/null > "$WORK/status.json"
python3 -I - "$WORK/status.json" <<'PY'
import json, sys, collections
d = json.load(open(sys.argv[1]))
cl = d.get("cluster", {})
roles = collections.Counter()
for p in cl.get("processes", {}).values():
	for r in p.get("roles", []):
		roles[r.get("role", "?")] += 1
print("=== recruited roles ===")
for role in ["grv_proxy", "commit_proxy", "proxy", "resolver", "log", "storage",
             "cluster_controller", "master", "ratekeeper", "data_distributor"]:
	if roles.get(role):
		print(f"  {role:20} x{roles[role]}")
print("SCALED_UP")
PY
echo "CLUSTER_FILE=$CF"
