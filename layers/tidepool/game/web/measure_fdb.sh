#!/usr/bin/env bash
# measure_fdb.sh <cluster-file> <seconds> <out-dir>
#
# Collect latency and load evidence from a running FoundationDB cluster into <out-dir>. Samples `status json`
# once a second for <seconds>, keeps every raw sample, and writes summary.json.
#
# Honest scope: status json's latency_probe is FoundationDB's own synthetic transaction, refreshed
# periodically, so consecutive samples may repeat. This is COARSE cluster commit-latency evidence under the
# present load, not the tidepool per-tick commit latency; that needs the server-side tick histogram described
# in evidence/README.md. summary.json reports how many distinct commit values were seen so the coarseness is
# visible, not hidden.
set -u -o pipefail

CF="${1:?usage: measure_fdb.sh <cluster-file> <seconds> <out-dir>}"
SECS="${2:-30}"
OUT="${3:?usage: measure_fdb.sh <cluster-file> <seconds> <out-dir>}"

REPO="$(cd "$(dirname "$0")/../../.." && pwd)"
if [ -z "${FDBCLI:-}" ]; then
	TOOLS="$(nix build --extra-experimental-features 'nix-command flakes' --no-link --print-out-paths "$REPO#fdb-tools" 2>/dev/null)"
	FDBCLI="$TOOLS/bin/fdbcli"
fi
[ -x "$FDBCLI" ] || { echo "fdbcli not found (set FDBCLI=<path>)"; exit 1; }

mkdir -p "$OUT/raw"
echo "measure_fdb: sampling status json for ${SECS}s against $CF"
for i in $(seq -w 1 "$SECS"); do
	timeout 6 "$FDBCLI" -C "$CF" --exec "status json" 2>/dev/null >"$OUT/raw/s$i.json" || true
	sleep 1
done

python3 -I - "$OUT" <<'PY'
import json, glob, math, os, sys

out = sys.argv[1]
samples = []
for f in sorted(glob.glob(os.path.join(out, "raw", "s*.json"))):
    try:
        d = json.load(open(f))
    except Exception:
        continue
    c = d.get("cluster", {})
    lp = c.get("latency_probe", {})
    qos = c.get("qos", {})
    tx = c.get("workload", {}).get("transactions", {})
    samples.append({
        "commit": lp.get("commit_seconds"),
        "read": lp.get("read_seconds"),
        "grv": lp.get("transaction_start_seconds"),
        "limit_tps": qos.get("transactions_per_second_limit"),
        "committed_hz": (tx.get("committed", {}) or {}).get("hz"),
    })

def pct(vals, p):
    vals = sorted(v for v in vals if isinstance(v, (int, float)))
    if not vals:
        return None
    k = min(len(vals) - 1, max(0, math.ceil(p / 100 * len(vals)) - 1))
    return vals[k]

commit = [s["commit"] for s in samples if s["commit"] is not None]
grv = [s["grv"] for s in samples if s["grv"] is not None]
read = [s["read"] for s in samples if s["read"] is not None]

summary = {
    "scope": "status json latency_probe (COARSE cluster commit latency, not per-tick); see evidence/README.md",
    "samples": len(samples),
    "commit_distinct_values": len(set(commit)),
    "commit_seconds": {"p50": pct(commit, 50), "p99": pct(commit, 99), "max": max(commit) if commit else None},
    "grv_seconds": {"p50": pct(grv, 50), "max": max(grv) if grv else None},
    "read_seconds": {"p50": pct(read, 50), "max": max(read) if read else None},
    "ratekeeper_limit_tps": samples[-1]["limit_tps"] if samples else None,
    "committed_hz_last": samples[-1]["committed_hz"] if samples else None,
}
json.dump(summary, open(os.path.join(out, "summary.json"), "w"), indent=2)
print(json.dumps(summary, indent=2))
if commit and len(set(commit)) <= max(1, len(commit) // 5):
    print("\nNOTE: few distinct commit values -- the probe is refreshed periodically, so this is coarse. "
          "A true per-tick commit distribution needs the server histogram (evidence/README.md).")
PY
