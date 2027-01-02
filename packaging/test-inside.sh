#!/bin/bash
# Runs in a container that is thrown away, see test-install.sh
# usage: test-inside.sh install|use
set -Eeuo pipefail
trap 'echo "line $LINENO: $BASH_COMMAND failed" >&2' ERR
export DEBIAN_FRONTEND=noninteractive

say() { echo "  $*"; }
quiet() { "$@" > /tmp/log 2>&1 || { cat /tmp/log; return 1; }; }
packages=()
for name in 9p-gpu 9p-gpu-client 9p-gpu-opencl; do
    packages+=("/packages/${name}_"*"_$(dpkg --print-architecture).deb")
done

if [[ $1 = install ]]; then
    quiet apt-get update
    # What an ordinary system has, and minimal images do not
    quiet apt-get install -y --no-install-recommends systemd-sysv procps python3
    quiet apt-get install -y "${packages[@]}"  # Without --no-install-recommends, as people do it
    quiet apt-get install -y --no-install-recommends pocl-opencl-icd clinfo
    # They use up what one user may have of inotify, in containers of a desktop
    systemctl mask -q systemd-resolved systemd-homed systemd-oomd systemd-networkd
    say "installed"
    exit
fi

for _ in $(seq 60); do
    state=$(systemctl is-system-running 2> /dev/null || true)
    [[ $state != running && $state != degraded ]] || break
    sleep 0.5
done
systemctl daemon-reload
id gpu9p > /tmp/id
grep -q render /tmp/id
grep -q video /tmp/id
[[ -d /etc/9p-gpu ]]

useradd -m somebody  # The tests want an ordinary user, whom most images do not have
# What docs/install.md says, and nothing else
mkdir /keys && cd /keys
quiet 9p-gpu-keys server localhost
quiet 9p-gpu-keys client laptop
quiet systemctl enable --now 9p-gpud
use() { python3 /source/test/integration/use_server.py localhost "$1" > /tmp/used 2>&1 || { cat /tmp/used; return 1; }; }
if ! use 9p-gpu-laptop > /tmp/first; then
    # That of Ubuntu 22.04 does not know all processors. This is no fault of the package, and the rest can still be tried
    grep -q "unknown target CPU" /tmp/first || { cat /tmp/first; exit 1; }
    say "PoCL DOES NOT KNOW THIS PROCESSOR: no kernel is compiled here, and the mock takes its place"
    sed -i 's/^share: gpu0 opencl:0/share: gpu0 mock:0/' /etc/9p-gpu/9p-gpud.conf
    systemctl restart 9p-gpud
    use 9p-gpu-laptop
fi
say "$(sed -n 's/^name: //p' /tmp/used): $(tail -n 1 /tmp/used)"
runuser -u gpu9p -- 9p-gpud --check > /dev/null 2>&1
say "the settings can be checked"

# The kernel of the computer may not have 9P, so this only connects and asks the server
keys=$PWD/9p-gpu-laptop
quiet mount.9ps localhost:/gpu0 /mnt -f \
    -o "port=5641,cert=$keys/client.crt,key=$keys/client.key,ca=$keys/server-ca.crt,access=any"
say "mount.9ps is let in"

# An ordinary program for OpenCL, used by an ordinary user
home=/home/somebody/.config/9p-gpu
mkdir -p "$home"
cp -r 9p-gpu-laptop "$home"
echo "gpu: tls:localhost gpu0 9p-gpu-laptop" > "$home/client.conf"
chown -R somebody: /home/somebody/.config
runuser -u somebody -- env HOME=/home/somebody NINEPGPU_DEBUG=1 clinfo -l > /tmp/clinfo 2>&1 || { cat /tmp/clinfo; exit 1; }
grep -q "Platform #[0-9]*: 9p-gpu" /tmp/clinfo || { cat /tmp/clinfo; exit 1; }
say "OpenCL: $(grep -A 1 "9p-gpu" /tmp/clinfo | tail -n 1)"

# The service keeps what it should from the daemon and its workers
pid=$(systemctl show -P MainPID 9p-gpud)
grep -q '^NoNewPrivs:.*1$' "/proc/$pid/status"
grep -q '^CapEff:.*0000000000000000$' "/proc/$pid/status"
grep -q '^Seccomp:.*2$' "/proc/$pid/status"
[[ $(ps -o user= -p "$pid") = gpu9p ]]
[[ -z $(find "/proc/$pid/root/home" -mindepth 1) ]]
say "it is confined"

# A list with one key less
quiet 9p-gpu-keys client other
use 9p-gpu-other
quiet 9p-gpu-keys remove other
if use 9p-gpu-other > /dev/null; then
    echo "a client that was removed is let in" >&2
    exit 1
fi
use 9p-gpu-laptop
say "clients can be removed"

pid=$(systemctl show -P MainPID 9p-gpud)
quiet apt-get install -y --reinstall "${packages[0]}"
[[ $(systemctl show -P MainPID 9p-gpud) = "$pid" ]]
say "an update leaves the service alone"

# The manual, and documents. Images for containers leave them out, so look into the package
[[ $(dpkg -L 9p-gpu 9p-gpu-client 9p-gpu-opencl | grep -c 'man[58]/') = 5 ]]
quiet apt-get remove -y 9p-gpu 9p-gpu-client 9p-gpu-opencl
systemctl is-active -q 9p-gpud && exit 1
quiet apt-get purge -y 9p-gpu 9p-gpu-client 9p-gpu-opencl
[[ ! -e /etc/OpenCL/vendors/9pgpu.icd ]]
[[ ! -L /etc/systemd/system/multi-user.target.wants/9p-gpud.service ]]
[[ -f /etc/9p-gpu/server.key ]]
pgrep -f 9p-gpu-worker > /dev/null && exit 1
say "removed"
