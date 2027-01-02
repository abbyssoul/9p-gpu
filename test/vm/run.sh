#!/bin/bash
# Mount 9p-gpud with the Linux kernel's client, and use it as programs and shells do. This runs as root in the virtual
# machine of 9p-serial, so that nobody has to be root here.
#
#   usage: run.sh [name of a test, e.g. MountTest.test_killed_while_it_waits]...
#
#   NINEP_GPUD   the daemon, default build/Release/bin/9p-gpud
#   NINEP_GPU    a device of OpenCL, such as opencl:0, for the examples. Without it, they only run if there is one
#   SERIAL_9P    checkout of 9p-serial, default beside this one
#   KERNEL       kernel to boot, see tests/vm/run.sh there. Often only root can read /boot/vmlinuz-*: make a copy
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
daemon=$(realpath "${NINEP_GPUD:-$here/../../build/Release/bin/9p-gpud}")
serial=${SERIAL_9P:-$here/../../../9p-serial}
[ -x "$daemon" ] || { echo "no $daemon: run make first" >&2; exit 2; }

# run.sh looks for warnings of the kernel, and takes one about the processor for a fault. So this does it before
check='status=$?
dmesg | grep -vE "hw-vuln|RETBleed|Spectre" | grep -E "BUG|WARNING|Oops|Call Trace" && status=98
dmesg --clear
(exit $status)'
COMMAND="$(printf '%q ' env "NINEP_GPUD=$daemon" ${NINEP_GPU:+"NINEP_GPU=$NINEP_GPU"} python3 "$here/mount.py" -v "$@")
$check" exec "$serial/tests/vm/run.sh"
