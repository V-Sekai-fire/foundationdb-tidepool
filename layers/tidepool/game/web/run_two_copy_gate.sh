#!/usr/bin/env bash
# TEST (Slice 1b, increment 1): two tidepool role copies, --nproc 2 / --proc 0 and 1, run against ONE FDB
# cluster and each commit only its own proc-namespaced block range, coordinating solely through FDB
# transactions (no barrier). A copy's blocks live at tuple ids [proc*BLOCK_STRIDE, (proc+1)*BLOCK_STRIDE),
# BLOCK_STRIDE = 1<<24, so proc 0's ids (< 2^24) tuple-encode with a type byte <= 0x17 and proc 1's (>= 2^24)
# with type byte 0x18 -- a clean key boundary at ("tidepool","block",\x18).
#
# This gate proves instanceability: two copies coexist on one cluster, each owning its slice of the keyspace.
# It does NOT check cross-copy conformance -- that a bot on copy 0 sees a player on copy 1 is the RZ.2 relay
# gate's job (run_relay_gate.sh). The bots here only generate player load so both slices commit blocks.
#
# PASS requires, in one run:
#   real config (--proc 0 and --proc 1): neither server logs a SevError (checked over trace files that
#     actually exist), and BOTH proc block ranges are populated -- the two copies coexist through the keyspace.
#   planted control (both --proc 0): the proc-1 block range is EMPTY while proc 0 still commits -- proving the
#     range check distinguishes the slices rather than passing blindly.
#
# Usage:  run_two_copy_gate.sh <build-dir> [cluster-file]
#   cluster-file defaults to $GATE_CLUSTER_FILE (the CLUSTER_FILE= that fdb_up.sh prints). FDBCLI may override
#   the cli binary. The caller stands the cluster up (fdb_up.sh) and tears it down (fdb_down.sh).
set -u -o pipefail

BUILD="${1:?usage: run_two_copy_gate.sh <build-dir> [cluster-file]}"
CF="${2:-${GATE_CLUSTER_FILE:-}}"
HERE="$(cd "$(dirname "$0")" && pwd)"
TC="$(cd "$HERE/.." && pwd)"
REPO="$(cd "$TC/../.." && pwd)"
[ -n "$CF" ] && [ -f "$CF" ] || { echo "SLICE1B_INC1_FAIL (no cluster file; run fdb_up.sh first)"; exit 1; }
[ -x "$BUILD/fdbserver" ] || { echo "SLICE1B_INC1_FAIL (no fdbserver at $BUILD)"; exit 1; }
nf() { nix build --extra-experimental-features 'nix-command flakes' --no-link --print-out-paths "$REPO#$1" 2>/dev/null; }
FDBCLI="${FDBCLI:-$(nf fdbcli)/bin/fdbcli}"
[ -x "$FDBCLI" ] || { echo "SLICE1B_INC1_FAIL (no fdbcli)"; exit 1; }

cd "$TC" || exit 2
TR="$(mktemp -d /tmp/tp-1b.XXXXXX)"

# The proc block ranges, split at the 4-byte-int type byte 0x18 (see header).
B0='\x02tidepool\x00\x02block\x00'; E0='\x02tidepool\x00\x02block\x00\x18'   # proc 0: ids < 2^24
B1='\x02tidepool\x00\x02block\x00\x18'; E1='\x02tidepool\x00\x02block\x00\x19' # proc 1: ids >= 2^24
keycount() { timeout 10 "$FDBCLI" -C "$CF" --exec "getrangekeys \"$1\" \"$2\" 100000" 2>/dev/null | grep -c '^`'; }
# clearrange is a write, so fdbcli refuses it without `writemode on` first -- without it this is a silent
# no-op and the control's empty proc-1 range would be proc 0's reset() alone, not a real clear.
clearsub() { timeout 10 "$FDBCLI" -C "$CF" --exec 'writemode on; clearrange \x02tidepool\x00 \x02tidepool\xff' >/dev/null 2>&1; }

# Run two copies on disjoint port slices; $1,$2 are their --proc values. Proc 0 starts first (it resets the
# subspace and owns the shared tick row), then the second. Bots on each slice populate players -> blocks.
run_pair() {
	local pa="$1" pb="$2" tag="$3"
	clearsub
	# Each server/bot writes traces into its own dir; create it first, or the process floods its log with
	# "could not create trace log file" and the SevError check below has no trace files to read.
	mkdir -p "$TR/$tag-a" "$TR/$tag-b" "$TR/$tag-ba" "$TR/$tag-bb"
	"$BUILD/fdbserver" -r tidepool -C "$CF" --proc "$pa" --nproc 2 --port 7000 --ports 16 \
		--seed 1 --data data --terrain terrain.txt --trace-directory "$TR/$tag-a" >"$TR/$tag-a.log" 2>&1 &
	local A=$!; sleep 3
	"$BUILD/fdbserver" -r tidepool -C "$CF" --proc "$pb" --nproc 2 --port 7016 --ports 16 \
		--seed 1 --data data --terrain terrain.txt --trace-directory "$TR/$tag-b" >"$TR/$tag-b.log" 2>&1 &
	local B=$!; sleep 1
	# A short bot run on each slice just to create players -> block commits. Explicit PIDs, not %job: two
	# run_pair calls in one shell reuse job numbers, so `wait %3` can land on a server (never exits) and hang.
	timeout 14 "$BUILD/tidepool_bot" --host 127.0.0.1 --port 7000 --ports 16 --count 40 --secs 6 \
		--seed 1 --data data --terrain terrain.txt --trace-directory "$TR/$tag-ba" >"$TR/$tag-ba.log" 2>&1 &
	local BA=$!
	timeout 14 "$BUILD/tidepool_bot" --host 127.0.0.1 --port 7016 --ports 16 --count 40 --secs 6 \
		--seed 2 --data data --terrain terrain.txt --trace-directory "$TR/$tag-bb" >"$TR/$tag-bb.log" 2>&1 &
	local BB=$!
	wait "$BA" "$BB" 2>/dev/null; sleep 2
	kill "$A" "$B" 2>/dev/null; wait "$A" "$B" 2>/dev/null; sleep 1
}

sevcount() { cat "$TR/$1"*/trace.*.xml 2>/dev/null | grep -c 'Severity="40"'; }
tracefiles() { ls "$TR/$1"/trace.*.xml 2>/dev/null | wc -l; }

# --- real config: --proc 0 and --proc 1 ---
run_pair 0 1 real
REAL0=$(keycount "$B0" "$E0"); REAL1=$(keycount "$B1" "$E1")
SEV=$(( $(sevcount real-a) + $(sevcount real-b) ))
WIT=$(( $(tracefiles real-a) + $(tracefiles real-b) )) # positive witness: the SevError grep had files to read
echo "REAL: proc0_blocks=$REAL0 proc1_blocks=$REAL1 sev_error=$SEV trace_files=$WIT"

# --- planted control: both --proc 0 (a misconfiguration). Proc 1's range MUST stay empty. ---
run_pair 0 0 ctrl
CTRL0=$(keycount "$B0" "$E0"); CTRL1=$(keycount "$B1" "$E1")
echo "CONTROL(both --proc 0): proc0_blocks=$CTRL0 (ran, >0) proc1_blocks=$CTRL1 (must be 0)"

rm -rf "$TR"
# Pass only if: both slices committed (REAL0/REAL1), no SevError over trace files that actually exist (WIT>0),
# and the control proved it ran (CTRL0>0) while leaving proc 1 empty (CTRL1==0).
if [ "$REAL0" -gt 0 ] && [ "$REAL1" -gt 0 ] && [ "$SEV" = 0 ] && [ "$WIT" -gt 0 ] \
	&& [ "$CTRL0" -gt 0 ] && [ "$CTRL1" = 0 ]; then
	echo "SLICE1B_INC1_PASS"
else
	echo "SLICE1B_INC1_FAIL"
	exit 1
fi
