#!/usr/bin/env bash
# The full correctness check for Tidepool on FoundationDB, in the order that finds the cheapest failure first.
#
#   1. the tree's own unit tests: the fabric codec and the player sim row, each with a planted control
#   2. FoundationDB's simulation suite: every tests/fast/*.toml, four at a time
#   3. the Tidepool gates: two copies on one cluster, the cross-copy relay, and the load client
#   4. conformance: the authority under the local referee and under the challenge's own tide-bot
#
# Anything that fails is listed in the summary and sets the exit status. The gates run against fdb_up.sh's
# shape: three coordinators, four processes, triple ssd-rocksdb-v1, so a commit pays a real durable write.
set -u -o pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$HERE/build/bin"
GAME="$HERE/layers/tidepool/game"
WORK="${WORK:-/tmp/tidepool-verify}"
SIM_PAR="${SIM_PAR:-4}"
SIM_TIMEOUT="${SIM_TIMEOUT:-1200}"
TIDEBOT="${TIDEBOT:-/tmp/mmo-server-challenge/target/release/tide-bot}"
FDB_PORT="${FDB_PORT:-4700}"
PORT="${PORT:-7000}"

rm -rf "$WORK"; mkdir -p "$WORK/sim" "$WORK/logs"
FAILED=()
note() { printf '\n=== %s ===\n' "$1"; }
fail() { FAILED+=("$1"); printf 'FAIL: %s\n' "$1"; }

# The build unit may still be running; its binaries are what this checks.
while systemctl is-active --quiet tidepool-build.service; do sleep 15; done
for b in fdbserver fdbcli tidepool_bot tide_mako; do
  [ -x "$BIN/$b" ] || { echo "no $BIN/$b — build.sh did not produce it"; exit 1; }
done

note "1. Unit tests"
for t in fabric_test sim_row_test; do
  if (cd "$WORK" && timeout 300 "$BIN/$t" >"$WORK/$t.log" 2>&1); then
    echo "$t: pass"
  else
    fail "$t"; tail -20 "$WORK/$t.log"
  fi
done

note "2. FoundationDB simulation suite (tests/fast, $SIM_PAR at a time)"
run_one() {
  local toml="$1" name
  name="$(basename "$toml" .toml)"
  local dir="$WORK/sim/$name"
  mkdir -p "$dir"
  if timeout "$SIM_TIMEOUT" "$BIN/fdbserver" -r simulation -f "$toml" --trace-format xml \
       >"$dir/run.log" 2>&1; then
    echo "sim pass: $name"
  else
    touch "$WORK/sim/FAIL.$name"
    echo "sim FAIL: $name (see $dir/run.log)"
  fi
}
export -f run_one
export BIN WORK SIM_TIMEOUT
ls "$HERE"/tests/fast/*.toml | xargs -P "$SIM_PAR" -I{} bash -c 'run_one "$@"' _ {}
for f in "$WORK"/sim/FAIL.*; do
  [ -e "$f" ] || continue
  FAILED+=("simulation $(basename "$f" .toml | sed 's/^FAIL\.//')")
done

note "3. Tidepool gates on a triple ssd-1 cluster"
CF="$WORK/fdb.cluster"
echo "gate:gate@127.0.0.1:$FDB_PORT,127.0.0.1:$((FDB_PORT + 1)),127.0.0.1:$((FDB_PORT + 2))" > "$CF"
mkdir -p "$WORK/fdb"
PIDS=()
for i in 0 1 2 3; do
  mkdir -p "$WORK/fdb/data$i"
  "$BIN/fdbserver" -p "127.0.0.1:$((FDB_PORT + i))" -C "$CF" -d "$WORK/fdb/data$i" -L "$WORK/fdb/logs" \
    --locality-zoneid "z$i" --locality-machineid "m$i" >"$WORK/fdb/fdbserver$i.log" 2>&1 &
  PIDS+=($!)
done
sleep 3
for _ in $(seq 1 20); do
  timeout 20 "$BIN/fdbcli" -C "$CF" --exec 'configure new triple ssd-rocksdb-v1' >"$WORK/fdb/configure.log" 2>&1
  grep -qiE 'created|already|exists|configured' "$WORK/fdb/configure.log" && break
  sleep 2
done
HEALTHY=
for _ in $(seq 1 60); do
  timeout 6 "$BIN/fdbcli" -C "$CF" --exec 'status minimal' 2>/dev/null | grep -qi 'available' && { HEALTHY=1; break; }
  sleep 1
done
if [ -z "$HEALTHY" ]; then
  fail "gate cluster never became healthy"
  tail -30 "$WORK/fdb/configure.log"
else
  echo "cluster healthy: 3 coordinators, 4 processes, triple ssd-rocksdb-v1"
  export FDBCLI="$BIN/fdbcli"
  # Each gate prints one verdict line of its own; anything but its PASS is a failure.
  run_gate() {
    local script="$1" want="$2" out="$WORK/logs/$1.log"
    echo "--- $script"
    timeout 900 "$GAME/web/$script" "$BIN" "$CF" >"$out" 2>&1
    if grep -q "$want" "$out"; then
      tail -6 "$out"
      echo "$script: pass"
    else
      fail "$script"
      tail -25 "$out"
    fi
  }
  run_gate run_two_copy_gate.sh SLICE1B_INC1_PASS
  run_gate run_relay_gate.sh RELAY_GATE_PASS
  run_gate run_tide_mako_gate.sh TIDE_MAKO_GATE_PASS
fi

note "4. Conformance: the authority under both referees"
cd "$GAME"
"$BIN/fdbserver" -r tidepool -C "$CF" --port "$PORT" --ports 16 --data data --terrain terrain.txt \
  --trace-directory "$WORK/logs" >"$WORK/server.log" 2>&1 &
SERVER=$!
sleep 5
kill -0 "$SERVER" 2>/dev/null || { fail "the tidepool role did not start"; tail -20 "$WORK/server.log"; }

echo "--- local referee (tidepool_bot)"
if timeout 300 "$BIN/tidepool_bot" --host 127.0.0.1 --port "$PORT" --ports 16 --count 200 --secs 120 \
     --seed 1 --data data --terrain terrain.txt --trace-directory "$WORK/logs/bot" >"$WORK/bot.log" 2>&1; then
  echo "tidepool_bot: pass"
else
  fail "tidepool_bot"; tail -20 "$WORK/bot.log"
fi

if [ -x "$TIDEBOT" ]; then
  echo "--- official tide-bot (--mode check)"
  if timeout 600 "$TIDEBOT" --host 127.0.0.1 --port "$PORT" --ports 16 --seed 1 --mode check \
       --count 200 --secs 120 --terrain "$GAME/terrain.txt" --out "$WORK/tide-bot.json" \
       >"$WORK/tide-bot.log" 2>&1; then
    echo "tide-bot: pass"
    tail -20 "$WORK/tide-bot.log"
  else
    fail "official tide-bot"; tail -30 "$WORK/tide-bot.log"
  fi
else
  echo "tide-bot not built at $TIDEBOT — skipped"
fi

kill "$SERVER" 2>/dev/null; wait "$SERVER" 2>/dev/null
for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null; done

note "Summary"
if [ ${#FAILED[@]} -eq 0 ]; then
  echo "VERIFICATION PASSED"
else
  printf 'FAILED: %s\n' "${FAILED[@]}"
  exit 1
fi
