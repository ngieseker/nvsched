#!/usr/bin/env bash
# Fetch the kernel's tools/sched_ext headers that the Makefile builds against.
# Sparse, blobless clones of the tagged releases into ../third_party/linux-X.Y.
#   scripts/fetch_scx_headers.sh [VERSION...]     (default: 7.0 7.3)
# 7.0 = guest kernel, 7.3 = host kernel. The Makefile picks the one matching
# `uname -r` (major.minor); override with `make SCX_INC=...`.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$ROOT/third_party"
for v in "${@:-7.0 7.3}"; do
	for ver in $v; do
		dir="$ROOT/third_party/linux-$ver"
		if [[ -d $dir/tools/sched_ext/include ]]; then
			echo "linux-$ver: already present"; continue
		fi
		git clone --depth 1 --branch "v$ver" --filter=blob:none --sparse \
			https://github.com/torvalds/linux.git "$dir"
		git -C "$dir" sparse-checkout set tools/sched_ext
		echo "linux-$ver: $dir/tools/sched_ext"
	done
done
