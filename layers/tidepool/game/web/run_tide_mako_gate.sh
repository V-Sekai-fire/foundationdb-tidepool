#!/usr/bin/env bash
# GATE (tide_mako, single shard): the tidepool-fabric load client carries real load against the
# ssd-rocksdb-v1 quorum and the native trace (a LatencySample, read the same python3 -I / stdlib-json
# way measure_fdb.sh and run_fdb_cluster.sh read status json) carries the capacity numbers: commit
# latency P50/P99/P99.9 and throughput. Planted control in the same run: --narrow-cell forces every
# batch onto one cell, so the guard conflict range must drive the conflict rate far above the spread
# run's; a control that does not fire means the conflict path is not being exercised.
#
# Usage:  run_tide_mako_gate.sh <build-dir> [cluster-file]
#   cluster-file defaults to $GATE_CLUSTER_FILE (the CLUSTER_FILE= fdb_up.sh prints). FDBCLI may
#   override the cli binary. The caller stands the cluster up (fdb_up.sh) and tears it down.
set -euo pipefail

BUILD="${1:?usage: run_tide_mako_gate.sh <build-dir> [cluster-file]}"
CF="${2:-${GATE_CLUSTER_FILE:-}}"
SECONDS_RUN="${TIDE_MAKO_SECONDS:-8}"

[ -n "$CF" ] && [ -f "$CF" ] || { echo "TIDE_MAKO_GATE_FAIL (no cluster file; run fdb_up.sh first)"; exit 1; }
[ -x "$BUILD/tide_mako" ] || { echo "TIDE_MAKO_GATE_FAIL (no tide_mako at $BUILD)"; exit 1; }

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/spread" "$WORK/narrow"

echo "tide_mako gate: ${SECONDS_RUN}s spread run + narrow-cell control against $CF"
"$BUILD/tide_mako" --cluster-file "$CF" --entities 2000 --committers 8 --batch 50 \
	--seconds "$SECONDS_RUN" --target-hz 0 --trace-directory "$WORK/spread" | tail -1
"$BUILD/tide_mako" --cluster-file "$CF" --entities 2000 --committers 8 --batch 50 \
	--seconds "$SECONDS_RUN" --target-hz 0 --narrow-cell 0 --trace-directory "$WORK/narrow" | tail -1

# Read the native trace the same way the rest of the harness reads FDB json: python3 -I, stdlib json.
# The trace is line-delimited (one event per line), so iterate lines rather than one json.load.
python3 -I - "$WORK/spread" "$WORK/narrow" <<'PY'
import glob, json, os, sys

def read(directory):
    report = None
    commits = []
    for path in glob.glob(os.path.join(directory, "trace.*.json")):
        for line in open(path):
            line = line.strip()
            if not line:
                continue
            try:
                event = json.loads(line)
            except ValueError:
                continue
            if event.get("Type") == "TideMakoReport":
                report = event
            elif event.get("Type") == "TideMakoCommit":
                commits.append(event)
    return report, commits

spread_report, spread_commits = read(sys.argv[1])
narrow_report, _ = read(sys.argv[2])
if spread_report is None or narrow_report is None:
    print("TIDE_MAKO_GATE_FAIL (no TideMakoReport in trace)")
    sys.exit(1)

# The steady-state tail: the last full LatencySample interval of the spread run.
tail = spread_commits[-1] if spread_commits else {}
print("spread  : commits/s=%s mutations/s=%s conflict_rate=%s P50=%s P99=%s P99.9=%s (seconds)" % (
    spread_report.get("CommitsPerSecond"), spread_report.get("MutationsPerSecond"),
    spread_report.get("ConflictRate"), tail.get("Median"), tail.get("P99"), tail.get("P99.9")))
print("control : commits/s=%s conflict_rate=%s" % (
    narrow_report.get("CommitsPerSecond"), narrow_report.get("ConflictRate")))

spread_conflict = float(spread_report.get("ConflictRate", 0))
narrow_conflict = float(narrow_report.get("ConflictRate", 0))
# The control must fire: one-cell contention drives the conflict rate well above the spread run's.
if not (narrow_conflict > 0.02 and narrow_conflict > spread_conflict * 5 + 0.01):
    print("TIDE_MAKO_GATE_FAIL (control did not fire: narrow=%s spread=%s)" % (narrow_conflict, spread_conflict))
    sys.exit(1)
if int(spread_report.get("Failures", 0)) != 0:
    print("TIDE_MAKO_GATE_FAIL (spread run had failed batches)")
    sys.exit(1)
print("TIDE_MAKO_GATE_PASS")
PY