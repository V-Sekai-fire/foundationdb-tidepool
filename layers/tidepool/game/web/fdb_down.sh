#!/usr/bin/env bash
# Teardown for fdb_up.sh: stop the cluster it left running.
# Usage:  fdb_down.sh [work-dir]          (default /tmp/tidepool-gate/fdb)
set -u
WORK="${1:-/tmp/tidepool-gate/fdb}"
[ -f "$WORK/fdbserver.pid" ] && kill "$(cat "$WORK/fdbserver.pid")" 2>/dev/null
pkill -9 -f "$WORK" 2>/dev/null
echo "FDB_DOWN_OK ($WORK)"
