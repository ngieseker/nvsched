#!/usr/bin/env bash
# ssh into a VM started by launch_vm.sh:  scripts/vssh.sh [NAME] [command...]
NAME=${1:-vm0}; shift || true
NUM=${NAME//[!0-9]/}; NUM=${NUM:-0}
exec ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -o LogLevel=ERROR -p "${SSH_PORT:-$((2222 + NUM))}" vs@127.0.0.1 "$@"
