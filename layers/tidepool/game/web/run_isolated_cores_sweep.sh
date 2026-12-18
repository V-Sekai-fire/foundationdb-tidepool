#!/usr/bin/env bash
# MEASUREMENT (isolated-core cross-copy WRITE-PIPELINE capacity): N single-threaded tide_mako copies, each
# taskset-pinned to its own physical core and committing under its own owner to the one ssd-rocksdb-v1 shard --
# coordinating with its peers ONLY through FoundationDB, never a thread or lock shared between copies. This is
# the architecture's real scaling unit (a single-threaded Flow process per core), and the achievable stand-in
# for "more machines" on one desk.
#
# METRIC: the benchmark ramp is a concurrent-PLAYER count held under the pass-marks at 20 ticks/s (run with the
# tide client), NOT a commit rate. This harness measures a WRITE-PIPELINE INPUT to that ramp: the aggregate
# commits/s and entity-updates/s (= batch x commits/s, the challenge's "entity updates") as N scales 1 -> 8,
# which bound the commit term of the tick and so cap players. It does not measure the player ramp itself.
#
# The copies write disjoint owner-partitioned keys, so a correct run has them commit in parallel with a near-zero
# conflict rate. Planted control (must fire in the same run): N copies all under ONE owner into ONE cell
# (--narrow-cell 0) collide on the keyspace, so the conflict rate spikes and the aggregate collapses -- proving
# the swept runs are genuine parallel work, not copies silently serialized by conflicts.
#
# Usage:  run_isolated_cores_sweep.sh <build-dir> [cluster-file]
#   SECONDS_RUN (default 12) and COMMITTERS (per copy, default 4) tune the load. The caller stands the cluster
#   up (fdb_up.sh, FDB_PROCS>=4) and tears it down (fdb_down.sh).
set -u -o pipefail

BUILD="${1:?usage: run_isolated_cores_sweep.sh <build-dir> [cluster-file]}"
CF="${2:-${GATE_CLUSTER_FILE:-}}"
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
[ -n "$CF" ] && [ -f "$CF" ] || { echo "ISO_CORES_FAIL (no cluster file; run fdb_up.sh first)"; exit 1; }
[ -x "$BUILD/tide_mako" ] || { echo "ISO_CORES_FAIL (no tide_mako at $BUILD)"; exit 1; }
nf() { nix build --extra-experimental-features 'nix-command flakes' --no-link --print-out-paths "$REPO#$1" 2>/dev/null; }
FDBCLI="${FDBCLI:-$(nf fdbcli)/bin/fdbcli}"
[ -x "$FDBCLI" ] || { echo "ISO_CORES_FAIL (no fdbcli)"; exit 1; }

SECONDS_RUN="${SECONDS_RUN:-12}"
COMMITTERS="${COMMITTERS:-4}"
# Ryzen 7 3800X: logical CPUs 0-7 are 8 distinct physical cores (8-15 are their SMT siblings), so copy i pins to
# core i for N <= 8 and each copy gets a whole core.
TR="$(mktemp -d /tmp/iso-cores.XXXXXX)"

clearsub() { timeout 10 "$FDBCLI" -C "$CF" --exec 'writemode on; clearrange \x02tidepool\x00 \x02tidepool\xff' >/dev/null 2>&1; }

# Sum CommitsPerSecond across a set of copies' trace dirs, and the worst tail-interval P99 and conflict rate.
# Reads the native trace the same way the rest of the harness does: python3 -I, stdlib json, line-delimited.
summarize() { # $1 = parent dir, $2 = label prefix
	python3 -I - "$1" "$2" <<'PY'
import glob, json, os, sys
parent, prefix = sys.argv[1], sys.argv[2]
aggregate = 0.0
aggregate_entity_updates = 0.0
worst_p99 = 0.0
worst_conflict = 0.0
copies = 0
for directory in sorted(glob.glob(os.path.join(parent, prefix + "-*"))):
    report = None
    last_commit = None
    for path in glob.glob(os.path.join(directory, "trace.*.json")):
        for line in open(path):
            line = line.strip()
            if not line:
                continue
            try:
                event = json.loads(line)
            except ValueError:
                continue
            kind = event.get("Type")
            if kind == "TideMakoReport":
                report = event
            elif kind == "TideMakoCommit":
                last_commit = event
    if report is None:
        continue
    copies += 1
    aggregate += float(report.get("CommitsPerSecond", 0) or 0)
    # entity-updates/s = mutations/s is the challenge's benchmark unit; it is the write-pipeline input to the
    # player ramp, not the ramp score itself.
    aggregate_entity_updates += float(report.get("MutationsPerSecond", 0) or 0)
    worst_conflict = max(worst_conflict, float(report.get("ConflictRate", 0) or 0))
    if last_commit is not None and last_commit.get("P99") is not None:
        worst_p99 = max(worst_p99, float(last_commit.get("P99")))
print("copies=%d aggregate_commits_per_s=%.0f aggregate_entity_updates_per_s=%.0f worst_p99_s=%.4f worst_conflict=%.4f"
      % (copies, aggregate, aggregate_entity_updates, worst_p99, worst_conflict))
PY
}

# Launch $1 copies; $2 = label; $3 = pin mode (distinct|same); $4 = owner mode (disjoint|shared); extra args $5.
run_set() {
	local count="$1" label="$2" pin="$3" ownerMode="$4" extra="${5:-}"
	clearsub
	local pids=()
	local i
	for i in $(seq 0 $((count - 1))); do
		local core=$i
		[ "$pin" = same ] && core=0
		local owner=$i
		[ "$ownerMode" = shared ] && owner=0
		mkdir -p "$TR/$label-$i"
		taskset -c "$core" "$BUILD/tide_mako" --cluster-file "$CF" --owner "$owner" --committers "$COMMITTERS" \
			--entities 2000 --batch 50 --seconds "$SECONDS_RUN" $extra --trace-directory "$TR/$label-$i" \
			>"$TR/$label-$i.log" 2>&1 &
		pids+=("$!")
	done
	wait "${pids[@]}" 2>/dev/null
	printf '%-26s ' "$label (N=$count $pin/$ownerMode):"
	summarize "$TR" "$label"
}

echo "=== isolated-core sweep: N single-threaded copies, each pinned to its own physical core, disjoint owners ==="
SWEEP8=""
for n in 1 2 4 8; do
	line="$(run_set "$n" "sweep$n" distinct disjoint "")"
	echo "$line"
	[ "$n" = 8 ] && SWEEP8="$line"
done
echo "=== observation: same N=8, all copies pinned to ONE core (reveals whether the limit is cores or the shard) ==="
SAME8="$(run_set 8 same8 same disjoint "")"
echo "$SAME8"
echo "=== control: N=8, one owner into one cell (must collide -- conflict up, throughput down) ==="
CTRL="$(run_set 8 ctrl same shared "--narrow-cell 0")"
echo "$CTRL"

getf() { echo "$1" | grep -o "$2=[0-9.]*" | cut -d= -f2; }
SWEEP8_AGG=$(getf "$SWEEP8" aggregate_commits_per_s)
CTRL_AGG=$(getf "$CTRL" aggregate_commits_per_s)
SWEEP8_CONF=$(getf "$SWEEP8" worst_conflict)
CTRL_CONF=$(getf "$CTRL" worst_conflict)
rm -rf "$TR"

# Pass only if the real sweep did parallel work (positive aggregate) and the control fired: the one-cell
# collision drove the conflict rate well above the disjoint sweep and cut the aggregate below it.
awk -v sa="${SWEEP8_AGG:-0}" -v ca="${CTRL_AGG:-0}" -v sc="${SWEEP8_CONF:-0}" -v cc="${CTRL_CONF:-0}" 'BEGIN {
	if (sa > 0 && cc > sc + 0.1 && ca < sa) { print "ISO_CORES_PASS"; exit 0 }
	printf "ISO_CORES_FAIL (sweep8_agg=%s ctrl_agg=%s sweep8_conflict=%s ctrl_conflict=%s)\n", sa, ca, sc, cc
	exit 1
}'
