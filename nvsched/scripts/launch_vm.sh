#!/usr/bin/env bash
# Launch a test VM with the nvsched ivshmem region.
#
#   scripts/launch_vm.sh [NAME]        (default vm0)
#
# Env: VCPUS (2), MEM MiB (2048), SSH_PORT (2222 + VM number), DISK_SIZE (20G),
#      BASE_IMG (vm/ubuntu-26.04-base.img), PIN ("" = no pinning; else a taskset CPU list)
#
# Produces, under <project>/vm/:
#   NAME.qcow2     overlay disk on the Ubuntu cloud image
#   NAME-seed.iso  cloud-init seed (user "vs", your ~/.ssh key, passwordless sudo)
#   NAME.pid       QEMU pid (pass to host_agent --vm NAME:PID)
#   NAME.log       serial console
# and the shared region /dev/shm/nvsched-NAME.
#
# The project root is shared into the guest via 9p at /mnt/506.
set -euo pipefail

NAME=${1:-vm0}
HERE=$(cd "$(dirname "$0")/.." && pwd)          # nvsched/
ROOT=$(cd "$HERE/.." && pwd)                     # project root
VMDIR="$ROOT/vm"
NUM=${NAME//[!0-9]/}; NUM=${NUM:-0}
VCPUS=${VCPUS:-2}
MEM=${MEM:-2048}
SSH_PORT=${SSH_PORT:-$((2222 + NUM))}
DISK_SIZE=${DISK_SIZE:-20G}
BASE_IMG=${BASE_IMG:-$VMDIR/ubuntu-26.04-base.img}
SHM=/dev/shm/nvsched-$NAME
PUBKEY=$(ls ~/.ssh/id_ed25519.pub ~/.ssh/id_rsa.pub 2>/dev/null | head -1 || true)

[[ -f $BASE_IMG ]] || { echo "missing $BASE_IMG"; exit 1; }
[[ -n $PUBKEY ]] || { echo "no ~/.ssh/*.pub key found"; exit 1; }
if [[ -f $VMDIR/$NAME.pid ]] && kill -0 "$(cat "$VMDIR/$NAME.pid")" 2>/dev/null; then
    echo "$NAME already running (pid $(cat "$VMDIR/$NAME.pid"))"; exit 1
fi

if [[ ! -f $VMDIR/$NAME.qcow2 ]]; then
    qemu-img create -q -f qcow2 -F qcow2 -b "$BASE_IMG" "$VMDIR/$NAME.qcow2" "$DISK_SIZE"
fi

if [[ ! -f $VMDIR/$NAME-seed.iso ]]; then
    tmp=$(mktemp -d)
    cat > "$tmp/user-data" <<EOF
#cloud-config
hostname: $NAME
users:
  - name: vs
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    lock_passwd: false
    plain_text_passwd: vsched
    ssh_authorized_keys:
      - $(cat "$PUBKEY")
ssh_pwauth: false
mounts:
  - [ vsched, /mnt/506, 9p, "trans=virtio,version=9p2000.L,msize=262144,nofail,x-systemd.automount", "0", "0" ]
runcmd:
  - [ mkdir, -p, /mnt/506 ]
  - [ bash, -c, "apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y clang llvm make gcc pkg-config libbpf-dev libelf-dev zlib1g-dev pciutils" ]
  - [ bash, -c, "DEBIAN_FRONTEND=noninteractive apt-get install -y bpftool || DEBIAN_FRONTEND=noninteractive apt-get install -y linux-tools-common linux-tools-\$(uname -r)" ]
  - [ touch, /var/lib/nvsched-provisioned ]
EOF
    printf 'instance-id: %s\nlocal-hostname: %s\n' "$NAME" "$NAME" > "$tmp/meta-data"
    cloud-localds "$VMDIR/$NAME-seed.iso" "$tmp/user-data" "$tmp/meta-data"
    rm -rf "$tmp"
fi

launcher=()
[[ -n ${PIN:-} ]] && launcher=(taskset -c "$PIN")

"${launcher[@]}" qemu-system-x86_64 \
    -name "guest=$NAME,debug-threads=on" \
    -machine q35,accel=kvm -cpu host \
    -smp "$VCPUS" -m "$MEM" \
    -drive "file=$VMDIR/$NAME.qcow2,if=virtio,format=qcow2" \
    -drive "file=$VMDIR/$NAME-seed.iso,if=virtio,format=raw,readonly=on" \
    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$SSH_PORT-:22" -device virtio-net-pci,netdev=n0 \
    -object "memory-backend-file,id=vs,share=on,mem-path=$SHM,size=1M" \
    -device ivshmem-plain,memdev=vs \
    -virtfs "local,path=$ROOT,mount_tag=vsched,security_model=none,id=fs0" \
    -display none -serial "file:$VMDIR/$NAME.log" \
    -pidfile "$VMDIR/$NAME.pid" -daemonize

echo "$NAME: pid $(cat "$VMDIR/$NAME.pid"), ssh -p $SSH_PORT vs@127.0.0.1, region $SHM"
