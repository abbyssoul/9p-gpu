#!/usr/bin/env bash
# Install the packages in new containers, start the service as it is installed, and run kernels on it. Needs podman.
# usage: packaging/test-install.sh <directory with the packages> [image...]
#   PoCL makes an OpenCL device of the processor, so that the settings of the example work without a GPU.
#   Run one at a time: systemd in several containers runs out of the user's inotify instances (128 by default).
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

packages=$(realpath "${1:?usage: packaging/test-install.sh <packages> [image...]}")
shift
[[ $# -gt 0 ]] || set -- docker.io/library/debian:12 docker.io/library/debian:13 docker.io/library/ubuntu:22.04 \
    docker.io/library/ubuntu:24.04

failures=0
for image in "$@"; do
    name=9p-gpu-test-$$
    echo "== $image"
    mounts=(-v "$packages:/packages:ro" -v "$here:/source:ro" --security-opt label=disable)
    if ! podman run --name "$name" "${mounts[@]}" "$image" bash /source/packaging/test-inside.sh install; then
        echo "FAILED to install"
        podman rm -f "$name" > /dev/null
        failures=$((failures + 1))
        continue
    fi
    podman commit -q "$name" "localhost/$name" > /dev/null
    podman rm -f "$name" > /dev/null
    # With systemd as in a real system, to use the service as it is
    podman run -d --name "$name" --systemd=always --cap-add SYS_ADMIN,NET_ADMIN --security-opt seccomp=unconfined \
        --security-opt apparmor=unconfined --security-opt unmask=ALL "${mounts[@]}" "localhost/$name" /sbin/init > /dev/null
    if ! podman exec "$name" bash /source/packaging/test-inside.sh use; then
        echo "FAILED"
        podman exec "$name" journalctl --no-pager -n 60 || true
        failures=$((failures + 1))
    fi
    podman rm -f "$name" > /dev/null
    podman rmi -f "localhost/$name" > /dev/null
done
[[ $failures = 0 ]] || { echo "$failures failed" >&2; exit 1; }
echo "All passed"
