#!/usr/bin/env bash
# SETUP (not a test): stand up a FoundationDB cluster (ssd-rocksdb-v1 engine, triple redundancy) and
# configure it, leaving it running. The database is created once here, by fdbcli
# (`configure new triple ssd-rocksdb-v1`); the test (run_two_copy_gate.sh / run_relay_gate.sh) then runs
# against it without re-provisioning. Prints `CLUSTER_FILE=<path>`. Tear down with fdb_down.sh.
#
# Engine: the gate runs on ssd-rocksdb-v1 only; `memory` and `ssd` are blocklisted (no fallback), so a
# commit pays a real durable RocksDB write rather than an in-process no-op. This requires fdbserver built
# `-DWITH_ROCKSDB=ON` (the flake's fdb-tools derivation; see flake.nix).
#
# The cluster is three coordinators (minimum consensus). FDB is crash-fault-tolerant, not Byzantine, so
# three is the smallest coordination quorum that tolerates one crash (2f+1 with f=1 = 3) and exercises the
# strict-serializability claim against a real resolver/coordinator quorum rather than a degenerate single
# process. The coordinator quorum (3) is separate from the triple replication factor (3 copies), which is in
# turn separate from the process count: a count that only equals the factor is healthy but cannot heal. With
# exactly 3 processes a triple cluster places its 3 replicas across the 3 and is healthy, but after one loss
# has only 2 homes for 3 replicas, so it cannot re-replicate and stalls degraded until the process returns.
# FDB_PROCS is the total fdbserver process count; the default 4 is 3 coordinators + 1 spare, the smallest that
# re-replicates and auto-recovers one loss. 3 is allowed (a lean correctness gate) but cannot self-heal.
#
# Usage:  fdb_up.sh [work-dir]            (default /tmp/tidepool-gate/fdb)
#   FDBSERVER / FDBCLI may override the binaries; by default they are resolved from the flake.
#   FDB_PORT overrides the base coordinator port (default 4689); processes take it and the next ones.
#   FDB_PROCS sets the total process count (default 4 = 3 coordinators + 1 spare; the first three are the
#   coordinators). The floor is 3 (healthy but cannot self-heal a loss); >= 4 re-replicates after a loss.
set -u -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"            # layers/tidecaller/web
REPO="$(cd "$HERE/../../.." && pwd)"             # repo root
WORK="${1:-/tmp/tidepool-gate/fdb}"
PORT="${FDB_PORT:-4689}"
PROCS="${FDB_PROCS:-4}" # 3 coordinators + 1 spare: the smallest triple cluster that re-replicates one loss
[ "$PROCS" -ge 3 ] || { echo "FDB_UP_FAIL (FDB_PROCS must be >= 3 for triple + three coordinators)"; exit 1; }
CF="$WORK/fdb.cluster"

nf() { nix build --extra-experimental-features 'nix-command flakes' --no-link --print-out-paths "$REPO#$1" 2>/dev/null; }
FDBSERVER="${FDBSERVER:-$(nf fdbserver)/bin/fdbserver}"
FDBCLI="${FDBCLI:-$(nf fdbcli)/bin/fdbcli}"
[ -x "$FDBSERVER" ] || { echo "FDB_UP_FAIL (no fdbserver at $FDBSERVER)"; exit 1; }
[ -x "$FDBCLI" ]    || { echo "FDB_UP_FAIL (no fdbcli at $FDBCLI)"; exit 1; }

rm -rf "$WORK" && mkdir -p "$WORK/logs"
# All three processes are coordinators; list them in the cluster file up front so a fresh cluster elects its
# coordination quorum among them. fdbserver rewrites the file once coordination is live.
echo "gate:gate@127.0.0.1:$PORT,127.0.0.1:$((PORT + 1)),127.0.0.1:$((PORT + 2))" > "$CF"

PIDS=()
for i in $(seq 0 $((PROCS - 1))); do
	mkdir -p "$WORK/data$i"
	# Distinct zone/machine localities so the replication policy can place the triple replicas across the
	# processes; without them FDB sees one machine, cannot satisfy triple, and the cluster never goes healthy.
	"$FDBSERVER" -p "127.0.0.1:$((PORT + i))" -C "$CF" -d "$WORK/data$i" -L "$WORK/logs" \
		--locality-zoneid "z$i" --locality-machineid "m$i" >"$WORK/fdbserver$i.log" 2>&1 &
	PIDS+=($!)
done
printf '%s\n' "${PIDS[@]}" > "$WORK/fdbserver.pid"
PID0="${PIDS[0]}"

# A fresh, unconfigured cluster blocks `status minimal`, so configure directly (fdbcli creates the database),
# retrying until it takes; re-running `configure new` once created prints "already", which ends the loop.
sleep 2
for i in $(seq 1 20); do
	kill -0 "$PID0" 2>/dev/null || { echo "FDB_UP_FAIL (fdbserver died)"; tail "$WORK/fdbserver0.log"; exit 1; }
	timeout 20 "$FDBCLI" -C "$CF" --exec "configure new triple ssd-rocksdb-v1" >"$WORK/configure.log" 2>&1
	grep -qiE 'created|already|exists|configured' "$WORK/configure.log" && break
	sleep 2
done
for i in $(seq 1 40); do
	if timeout 6 "$FDBCLI" -C "$CF" --exec "status minimal" 2>/dev/null | grep -qi 'available'; then HEALTHY=1; break; fi
	sleep 1
done
[ -n "${HEALTHY:-}" ] || { echo "FDB_UP_FAIL (cluster not healthy)"; cat "$WORK/configure.log"; timeout 10 "$FDBCLI" -C "$CF" --exec "status" 2>&1 | tail -40; exit 1; }

echo "CLUSTER_FILE=$CF"
echo "FDB_UP_OK (3 coordinators, $PROCS processes, triple ssd-rocksdb-v1, pids=${PIDS[*]}, work=$WORK)"
