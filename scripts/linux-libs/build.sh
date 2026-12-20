#!/bin/bash
# Rebuilds lib/linux-x64 and lib/linux-arm64 from the Open Media Transport
# sources. Upstream only publishes macOS and Windows binaries
# (https://github.com/openmediatransport/libomtnet/releases): take those from
# the release zip, and build the Linux ones with this script. Needs Docker
# with linux/amd64 and linux/arm64 support.
#
# Usage: scripts/linux-libs/build.sh
set -euo pipefail

# The commits upstream marked for the release (1.0.0.19).
LIBOMTNET_REF=v1.0.0.19
LIBOMT_REF=bb4b67b   # "Version bump to match libomtnet"
LIBVMX_REF=61c82b9   # "Versiom bump to align with libomtnet"

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

for repo in libomtnet libomt libvmx; do
  git clone -q "https://github.com/openmediatransport/$repo.git" "$work/src/$repo"
done
git -C "$work/src/libomtnet" checkout -q "$LIBOMTNET_REF"
git -C "$work/src/libomt" checkout -q "$LIBOMT_REF"
git -C "$work/src/libvmx" checkout -q "$LIBVMX_REF"

mkdir -p "$work/out"
for platform in linux/arm64 linux/amd64; do
  docker run --rm --platform "$platform" \
    -v "$work/src:/src:ro" -v "$work/out:/out" -v "$here:/scripts:ro" \
    ubuntu:22.04 bash /scripts/build-in-container.sh
done

for arch in x64 arm64; do
  cp "$work/out/linux-$arch/libomt.so" "$work/out/linux-$arch/libvmx.so" "$work/out/linux-$arch/libomt.h" \
    "$root/lib/linux-$arch/"
done
echo "Updated lib/linux-x64 and lib/linux-arm64"
