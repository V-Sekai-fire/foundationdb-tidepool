#!/usr/bin/env bash
# TEST (RZ.2, the relay stage): two tidepool role copies, --nproc 2 / --proc 0 and 1, on ONE cluster. Each
# writes its own players' fabric rows ("tidepool","ent",morton,owner,gid); each reads the others' rows read-only
# and shows them to its own clients as ghosts -- the relay. A copy relays to its clients the state another copy
# authored, through the shared keyspace alone (no barrier, no peer trust).
#
# Player ids are owner-partitioned (proc in the high 8 bits), so copy 1's players have ids >= 2^24 and copy 0's
# stay < 2^24. The referee on copy 0 reports the highest entity id any of its bots rendered (TidepoolBotSeen's
# MaxSeenId): a value >= 2^24 is a copy-1 player seen through the relay -- the cross-copy sighting. Both copies
# run the same world seed, so their players spawn at the same positions and fall within each other's AOI (150).
#
# PASS requires, in one run:
#   real config (copy 0 relay on): copy 0's referee renders a copy-1 id (MaxSeenId >= 2^24), and neither server
#     logs a SevError over trace files that exist.
#   planted control (copy 0 --no-relay): copy 0's referee renders no copy-1 id (MaxSeenId < 2^24) -- proving the
#     sighting comes from the relay read, not from anything else the referee would see regardless.
#
# Usage:  run_relay_gate.sh <build-dir> [cluster-file]
#   cluster-file defaults to $GATE_CLUSTER_FILE. FDBCLI may override the cli binary. The caller stands the
#   cluster up (fdb_up.sh, a 3-coordinator ssd-rocksdb-v1 quorum) and tears it down (fdb_down.sh).
set -u -o pipefail

BUILD="${1:?usage: run_relay_gate.sh <build-dir> [cluster-file]}"
CF="${2:-${GATE_CLUSTER_FILE:-}}"
HERE="$(cd "$(dirname "$0")" && pwd)"
TC="$(cd "$HERE/.." && pwd)"
REPO="$(cd "$TC/../.." && pwd)"
[ -n "$CF" ] && [ -f "$CF" ] || { echo "RELAY_GATE_FAIL (no cluster file; run fdb_up.sh first)"; exit 1; }
[ -x "$BUILD/fdbserver" ] || { echo "RELAY_GATE_FAIL (no fdbserver at $BUILD)"; exit 1; }
[ -x "$BUILD/tidepool_bot" ] || { echo "RELAY_GATE_FAIL (no tidepool_bot at $BUILD)"; exit 1; }
nf() { nix build --extra-experimental-features 'nix-command flakes' --no-link --print-out-paths "$REPO#$1" 2>/dev/null; }
FDBCLI="${FDBCLI:-$(nf fdbcli)/bin/fdbcli}"
[ -x "$FDBCLI" ] || { echo "RELAY_GATE_FAIL (no fdbcli)"; exit 1; }

cd "$TC" || exit 2
TR="$(mktemp -d /tmp/tp-relay.XXXXXX)"
FOREIGN=16777216 # 2^24: copy 1's lowest player id

clearsub() { timeout 10 "$FDBCLI" -C "$CF" --exec 'writemode on; clearrange \x02tidepool\x00 \x02tidepool\xff' >/dev/null 2>&1; }
sevcount() { cat "$TR/$1"*/trace.*.xml 2>/dev/null | grep -c 'Severity="40"'; }
tracefiles() { ls "$TR/$1"/trace.*.xml 2>/dev/null | wc -l; }
# The highest MaxSeenId the referee in trace dir $1 reported, 0 if none. TidepoolBotSeen's details are XML
# attributes on the one-line <Event>, read the same way the SevError check reads Severity. The bot names its
# trace tidepool_bot.*.xml (not trace.*.xml -- that is the server's name).
maxseen() {
	grep -ho 'Type="TidepoolBotSeen"[^/]*' "$TR/$1"/tidepool_bot.*.xml 2>/dev/null \
		| grep -o 'MaxSeenId="[0-9]*"' | grep -o '[0-9]*' | sort -n | tail -1
}

# Run copy 0 (proc 0, with $3 extra args, e.g. --no-relay 1) and copy 1 (proc 1), a referee on each. The referee
# on copy 0 (trace $tag-ra) is the observer; copy 1's referee (seed drives identical spawns) provides the
# foreign players. $1 = tag, $2 = (unused slot kept for symmetry), $3 = copy-0 extra args.
run_pair() {
	local tag="$1" extra0="$3"
	clearsub
	mkdir -p "$TR/$tag-s0" "$TR/$tag-s1" "$TR/$tag-ra" "$TR/$tag-rb"
	"$BUILD/fdbserver" -r tidepool -C "$CF" --proc 0 --nproc 2 --port 7000 --ports 16 $extra0 \
		--seed 1 --data data --terrain terrain.txt --trace-directory "$TR/$tag-s0" >"$TR/$tag-s0.log" 2>&1 &
	local S0=$!; sleep 3
	"$BUILD/fdbserver" -r tidepool -C "$CF" --proc 1 --nproc 2 --port 7016 --ports 16 \
		--seed 1 --data data --terrain terrain.txt --trace-directory "$TR/$tag-s1" >"$TR/$tag-s1.log" 2>&1 &
	local S1=$!; sleep 1
	timeout 16 "$BUILD/tidepool_bot" --host 127.0.0.1 --port 7000 --ports 16 --count 40 --secs 8 \
		--seed 1 --data data --terrain terrain.txt --trace-directory "$TR/$tag-ra" >"$TR/$tag-ra.log" 2>&1 &
	local RA=$!
	timeout 16 "$BUILD/tidepool_bot" --host 127.0.0.1 --port 7016 --ports 16 --count 40 --secs 8 \
		--seed 1 --data data --terrain terrain.txt --trace-directory "$TR/$tag-rb" >"$TR/$tag-rb.log" 2>&1 &
	local RB=$!
	wait "$RA" "$RB" 2>/dev/null; sleep 2
	kill "$S0" "$S1" 2>/dev/null; wait "$S0" "$S1" 2>/dev/null; sleep 1
}

# --- real config: copy 0 relays ---
run_pair real _ ""
REAL=$(maxseen real-ra); REAL="${REAL:-0}"
SEV=$(( $(sevcount real-s0) + $(sevcount real-s1) ))
WIT=$(( $(tracefiles real-s0) + $(tracefiles real-s1) ))
echo "REAL(copy 0 relay on): copy0_referee_max_seen_id=$REAL (cross-copy sighting iff >= $FOREIGN) sev_error=$SEV trace_files=$WIT"

# --- planted control: copy 0 relay off. No copy-1 id may reach copy 0's referee. ---
run_pair ctrl _ "--no-relay 1"
CTRL=$(maxseen ctrl-ra); CTRL="${CTRL:-0}"
echo "CONTROL(copy 0 --no-relay): copy0_referee_max_seen_id=$CTRL (must be < $FOREIGN)"

rm -rf "$TR"
# Pass only if: the relay carried a copy-1 id to copy 0's referee (REAL >= 2^24), no SevError over existing
# trace files (WIT>0), and the control saw no copy-1 id (CTRL < 2^24) -- the sighting is the relay's doing.
if [ "$REAL" -ge "$FOREIGN" ] && [ "$SEV" = 0 ] && [ "$WIT" -gt 0 ] && [ "$CTRL" -lt "$FOREIGN" ]; then
	echo "RELAY_GATE_PASS"
else
	echo "RELAY_GATE_FAIL"
	exit 1
fi
