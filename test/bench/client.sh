#!/bin/bash
#  Copyright 2027 Ivan Ryabov
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
#
# Speed of the client library with a daemon on this computer: over a Unix socket, over TLS, and what TLS alone does.
#
#   NINEP_GPUD=path   the daemon. bench_client is beside it. Required
#   NINEP_GPU=device  for example opencl:0. Otherwise the mock, which shows what everything but the GPU takes
set -euo pipefail

bin=$(dirname "$(realpath "$NINEP_GPUD")")
keys=$(dirname "$0")/../../scripts/9p-gpu-keys
port=${PORT:-15641}
work=$(mktemp -d)
pids=()
trap 'kill "${pids[@]}" 2>/dev/null || true; wait; rm -r "$work"' EXIT

export NINEP_GPU_ETC=$work/etc NINEP_GPU_ACCOUNT=$USER
"$keys" server 127.0.0.1 > /dev/null
"$keys" client me "$work/me" > /dev/null
cat > "$work/conf" <<END
listen: unix:$work/socket
listen: tls:127.0.0.1:$port
auth: local, certificate
tls-certificate: $work/etc/server.crt
tls-key: $work/etc/server.key
tls-pinned-keys: $work/etc/clients
share: gpu0 ${NINEP_GPU:-mock:0}
vram-mib: 1024
END
"$NINEP_GPUD" --config "$work/conf" > "$work/log" 2>&1 &
pids+=($!)
for _ in $(seq 100); do
	[[ -S $work/socket ]] && break
	sleep 0.05
done
[[ -S $work/socket ]] || { cat "$work/log"; exit 1; }

export NINEPGPU_CONFIG=$work/client.conf
echo "gpu: unix:$work/socket gpu0" > "$NINEPGPU_CONFIG"
echo "== Unix socket"
"$bin/bench_client"
echo "gpu: tls:127.0.0.1:$port gpu0 $work/me" > "$NINEPGPU_CONFIG"
echo "== TLS"
"$bin/bench_client"

echo "== TLS alone"
openssl s_server -accept "127.0.0.1:$((port + 1))" -cert "$work/etc/server.crt" -key "$work/etc/server.key" -quiet \
	-tls1_3 < <(tail -f /dev/null --pid=$$) > /dev/null 2>&1 &  # It ends with its input
pids+=($!)
sleep 0.5
dd if=/dev/zero bs=1M count=4000 2> "$work/dd" |
	openssl s_client -connect "127.0.0.1:$((port + 1))" -quiet -no_ign_eof > /dev/null 2>&1 || true
tail -n 1 "$work/dd"
