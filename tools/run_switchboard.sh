#!/usr/bin/env bash
# Boot the iPhone 4S factory image with its data and caches in one container.
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
workspace=$(dirname -- "$repo")
state=${ILEMU_IMAGE_STATE:-"$workspace/.cache-mem/iphone41-9A2264r"}
binary=${ILEMU_BINARY:-"$repo/build/ilemu"}
rootfs="$state/rootfs"
cache="$state/.ilemu-cache/rootfs"

if [[ ! -x $binary ]]; then
    echo "Build ilemu first or set ILEMU_BINARY to its path." >&2
    exit 1
fi
mkdir -p -- "$cache/tmp"
export TMPDIR="$cache/tmp"
exec 8>"$state/session.lock"
if ! flock -n 8; then
    echo "Another session is using $state." >&2
    exit 1
fi
if [[ ! -d $rootfs ]]; then
    image="$workspace/firmwares/iPhone4,1/TellurideNanshan9A2264r.dmg"
    ILEMU_BIN="$binary" "$workspace/tools/extract_firmware.sh" "$image" "$rootfs"
fi

export MESA_LOADER_DRIVER_OVERRIDE="${MESA_LOADER_DRIVER_OVERRIDE:-zink}"
exec "$binary" boot --rootfs "$rootfs" --device iPhone4,1 --display sdl \
    --gpu --gles-backend vulkan --activation preserve --network isolated \
    --host-cache "$cache" --control-stdin --jit-profile-mode off \
    --jit-catalog-warming no-enqueue "$@"
