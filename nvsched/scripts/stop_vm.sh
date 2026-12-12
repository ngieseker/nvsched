#!/usr/bin/env bash
# Stop a VM started by launch_vm.sh (graceful poweroff via ssh, then SIGTERM).
#   scripts/stop_vm.sh [NAME]
set -uo pipefail
NAME=${1:-vm0}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
NUM=${NAME//[!0-9]/}; NUM=${NUM:-0}
SSH_PORT=${SSH_PORT:-$((2222 + NUM))}
PIDF="$ROOT/vm/$NAME.pid"
[[ -f $PIDF ]] || { echo "$NAME: no pidfile"; exit 0; }
PID=$(cat "$PIDF")
ssh -o BatchMode=yes -o ConnectTimeout=3 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -p "$SSH_PORT" vs@127.0.0.1 sudo poweroff 2>/dev/null
for _ in $(seq 30); do kill -0 "$PID" 2>/dev/null || break; sleep 1; done
kill "$PID" 2>/dev/null
rm -f "$PIDF"
echo "$NAME stopped"
