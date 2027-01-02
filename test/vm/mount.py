#!/usr/bin/env python3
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
"""9p-gpud through a mount of the Linux kernel's client, see "What Linux does" in docs/phase-1-step-3.md.

It has to be root to mount, so run.sh runs it in a virtual machine. The daemon and the programs are those of another user.

  NINEP_GPUD=path  the daemon to test. Required.
"""

import array
import errno
import os
import shutil
import signal
import ssl
import stat
import subprocess
import sys
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../integration"))

import test_9p_gpud as gpud  # noqa: E402  pylint: disable=wrong-import-position

# For programs: errors of write come at once, or with the next call. That depends on the kernel
REFUSED = """
def fails(what, expected):
    try:
        what()
    except OSError as error:
        assert error.errno == expected, error
    else:
        raise AssertionError("no error")
isPassedOn = False
def refused(write, expected, then, late):
    global isPassedOn
    try:
        written = write()
    except OSError as error:
        assert error.errno == expected, error
        isPassedOn = True
        return
    assert written == 0 and not isPassedOn, written
    fails(then, late)
"""
SOON = 0.5  # Seconds. Far less than the 1 s that a slow worker takes
KERNEL_TIMEOUT = 2000
VEC_ADD = """
kernel void vec_add(global const float* a, global const float* b, global float* c) {
    c[get_global_id(0)] = a[get_global_id(0)] + b[get_global_id(0)];
}
"""


class MountTest(gpud.WorkerTest):
    def setUp(self):
        super().setUp()
        self.assertEqual(0, os.getuid(), "only root can mount")
        self.mount_point = os.path.join(self.directory, "mount")
        os.mkdir(self.mount_point)
        self.daemon = self.start_daemon(self.default_config(f"kernel-timeout-ms: {KERNEL_TIMEOUT}\n"), program=self.program)
        self.addCleanup(self.ends_well)
        self.mount()

    def mount(self, name="gpu0", at=None, access="any"):
        at = at or self.mount_point
        options = (f"trans=unix,version=9p2000.L,uname={gpud.USER.pw_name},access={access},cache=none,"
                   "msize=1048576" + (f",aname={name}" if name else ""))
        subprocess.run(["mount", "-i", "-t", "9p", self.socket_path, at, "-o", options], check=True,
                       timeout=gpud.DEADLINE)
        self.addCleanup(self.unmount, at)

    def ends_well(self):
        """Whatever the test did, no context is left without the mount, and a sanitizer found nothing."""
        if self.daemon.poll() is None:
            self.becomes([], lambda: self.children(self.daemon), "workers after the mount")
            self.stop(self.daemon)
        self.assertEqual(0, self.daemon.returncode, self._read_log(self.daemon))

    def user(self):
        """Who uses the mount, for subprocess."""
        return gpud.as_user()

    @staticmethod
    def unmount(at):
        with open("/proc/mounts", encoding="utf-8") as f:  # Not os.path.ismount: root may not look at one of somebody else
            is_mounted = any(line.split()[1] == at for line in f)
        if is_mounted:
            subprocess.run(["umount", at], check=True, timeout=gpud.DEADLINE)

    def run_as_user(self, command, **options):
        return subprocess.run(command, cwd=self.mount_point, capture_output=True, text=True, timeout=gpud.DEADLINE,
                              check=False, **self.user(), **options)

    def shell(self, script, shell="bash"):
        """What a script prints. It may not fail, nor complain."""
        res = self.run_as_user([shell, "-c", script])
        self.assertEqual((0, ""), (res.returncode, res.stderr), script)
        return res.stdout

    def python(self, script):
        return self.run_as_user([sys.executable, "-c", "import errno, os\n" + script])

    def background(self, command):
        proc = subprocess.Popen(command, cwd=self.mount_point, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, **self.user())
        self.addCleanup(proc.communicate)
        self.addCleanup(proc.kill)
        return proc

    def contexts(self):
        return sorted(os.listdir(os.path.join(self.mount_point, "ctx")), key=int)

    def nothing_is_left(self):
        self.becomes([], self.contexts, "contexts")
        self.becomes([], lambda: self.children(self.daemon), "workers")

    def last_number(self):
        """How many contexts there ever were, this one included."""
        return int(self.shell("cat clone"))

    def text(self, *names):
        with open(os.path.join(self.mount_point, *names), encoding="utf-8") as f:
            return f.read()

    def test_reads_what_there_is(self):
        self.assertEqual("clone\nctx\ninfo\nstats\nversion\n", self.shell("ls"))
        self.assertEqual("9p-gpu 1\n", self.shell("cat version"))
        self.assertIn("backend: mock\n", self.shell("cat info"))
        self.assertEqual("1\nctl\nmem\nprog\nqueue\nstatus\n", self.shell("exec 3<clone; read c <&3; ls ctx; ls ctx/$c"))
        self.nothing_is_left()

    def test_all_shares_in_one_mount(self):
        self.unmount(self.mount_point)
        self.mount("")
        self.assertEqual("gpu0\n", self.shell("ls"))
        self.assertEqual("1\n", self.shell("cat gpu0/clone"))

    def test_clone_makes_one_context_for_each_open(self):
        self.assertEqual("1\n", self.shell("cat clone"))
        self.assertEqual("2\n2\n", self.shell("exec 3<clone; read c <&3; echo $c; ls ctx"))
        self.assertEqual("3\n3\n", self.shell("exec 3<>clone; read c <&3; echo $c; ls ctx"))
        self.assertEqual("", self.shell("> clone"))
        self.nothing_is_left()
        self.assertEqual(5, self.last_number())

    def test_context_ends_with_the_last_process_that_has_it(self):
        proc = self.background(["bash", "-c", "exec 3<clone; read c <&3; sleep 1000 & echo $!; exec 3<&-; wait"])
        other = int(proc.stdout.readline())
        proc.kill()
        proc.wait()
        self.assertEqual(["1"], self.contexts())
        os.kill(other, signal.SIGKILL)
        self.nothing_is_left()

    def test_looking_does_not_open_clone(self):
        self.shell("ls -la; stat clone; test -r clone; test -w clone; [ -e clone ]; find . -ls")
        self.assertEqual(1, self.last_number())
        self.run_as_user(["grep", "-r", "no such text", "."])
        self.assertEqual(3, self.last_number())

    def test_commands_of_shells(self):
        for number, shell in enumerate(("bash", "dash"), 1):
            with self.subTest(shell=shell):
                out = self.shell("""
                    exec 3<clone; read c <&3; cd ctx/$c
                    echo "alloc 16" > ctl
                    echo "alloc 4096" >> ctl
                    if [ -O ctl ]; then touch -d 2001-01-01 ctl; fi  # Only the owner may set them
                    exec 4<>ctl
                    echo "alloc 32" >&4; read a <&4; echo "$a"
                    echo "free 1" >&4; read a <&4; echo "$a"
                    echo "free 1" >&4; read a <&4; echo "${a%% [a-z]*}"
                    grep -e ^context -e ^buffers -e ^vram status""", shell)
                self.assertEqual("ok 3\nok\nerror ENOENT\n"
                                 f"context-id: {number}\nvram-allocated-bytes: 4128\nbuffers: 2\n", out)
        self.nothing_is_left()

    def test_replies_byte_by_byte(self):
        res = self.python("""
clone = os.open("clone", os.O_RDONLY)
ctl = os.open("ctx/" + os.read(clone, 100).decode().strip() + "/ctl", os.O_RDWR)
for i in range(1, 4):
    assert os.write(ctl, b"alloc 16\\n") == 9
    reply = b""
    while part := os.read(ctl, 1):
        reply += part
    assert reply == b"ok %d\\n" % i, reply
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))

    def test_eight_programs(self):
        script = """
            exec 3<clone; read c <&3; exec 4<>ctx/$c/ctl
            for i in $(seq 20); do
                echo "alloc $i" >&4; read a <&4; [ "$a" = "ok $i" ] || echo "wrong: $a"
            done
            echo $c"""
        programs = [self.background(["bash", "-c", script]) for _ in range(8)]
        numbers = []
        for program in programs:
            out, err = program.communicate(timeout=gpud.DEADLINE)
            self.assertEqual("", err)
            numbers.append(int(out))
        self.assertEqual(list(range(1, 9)), sorted(numbers))
        self.nothing_is_left()

    def test_size_of_clone_can_not_be_changed(self):
        res = self.run_as_user(["truncate", "-s", "5", "clone"])
        self.assertEqual(1, res.returncode, res)
        self.assertIn(os.strerror(errno.EOPNOTSUPP), res.stderr)
        self.nothing_is_left()
        self.assertLessEqual(self.last_number(), 2)  # At most the one of truncate itself

    def test_destroyed_context(self):
        res = self.python("""
clone = os.open("clone", os.O_RDONLY)
name = "ctx/" + os.read(clone, 100).decode().strip()
ctl = os.open(name + "/ctl", os.O_RDWR)
assert os.fstat(ctl).st_nlink == 1
os.write(ctl, b"destroy")
assert os.read(ctl, 100) == b"ok\\n"
assert os.fstat(ctl).st_nlink == 0
os.write(ctl, b"alloc 16")
reply = os.read(ctl, 100)
assert reply.startswith(b"error ECANCELED"), reply
try:
    os.open(name + "/ctl", os.O_RDWR)
except OSError as error:
    assert error.errno == errno.ENOENT, error
else:
    raise AssertionError("it can be opened")
assert os.listdir("ctx") == []
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))
        self.nothing_is_left()

    def test_failures_without_a_reply(self):
        """Linux 6.17 does not pass on errors of write, and 7.0 does."""
        res = self.python(REFUSED + """
clone = os.open("clone", os.O_RDONLY)
name = "ctx/" + os.read(clone, 100).decode().strip()
status = lambda: open(name + "/status").read()
ctl = os.open(name + "/ctl", os.O_WRONLY)
refused(lambda: os.write(ctl, b"free 77"), errno.ENOENT, lambda: os.write(ctl, b"alloc 16"), errno.EIO)
assert "buffers: 0\\n" in status() and "last-error: ENOENT" in status(), status()
refused(lambda: os.write(ctl, b"free 77"), errno.ENOENT, lambda: os.fsync(ctl), errno.ENOENT)
assert os.write(ctl, b"alloc 16") == 8
assert "buffers: 1\\n" in status(), status()
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))
        for shell in ("bash", "dash"):
            with self.subTest(shell=shell):
                res = self.run_as_user([shell, "-c", "exec 3<clone; read c <&3; echo 'free 77' > ctx/$c/ctl"])
                self.assertEqual(1, res.returncode, res)
                self.assertRegex(res.stderr, "I/O error|Input/output error|No such file")

    def test_two_programs_with_one_ctl(self):
        """Linux then can throw away a reply, but not after fstat."""
        res = self.python("""
clone = os.open("clone", os.O_RDONLY)
name = "ctx/" + os.read(clone, 100).decode().strip() + "/ctl"
one, two = os.open(name, os.O_RDWR), os.open(name, os.O_RDWR)
for i in range(1, 21):
    os.write(one, b"alloc " + b"0" * 200 + b"16")
    os.write(two, b"alloc 16")
    for file, number in ((two, 2 * i), (one, 2 * i - 1)):
        os.fstat(file)
        reply = os.read(file, 100)
        assert reply == b"ok %d\\n" % number, reply
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))

    def test_buffer_with_programs(self):
        size = 3000000
        path = os.path.join(self.directory, "data")
        with open(path, "wb") as f:
            f.write(os.urandom(size))
        with open(path + "-short", "wb") as f:
            f.write(os.urandom(1000))
        for name in (path, path + "-short"):
            os.chmod(name, 0o644)
        for shell in ("bash", "dash"):
            for how in ("cp $F mem/1", "cat $F > mem/1", "cat $F 1<>mem/1", "dd if=$F of=mem/1 bs=1M status=none",
                        "dd if=$F of=mem/1 bs=77777 conv=notrunc status=none"):
                with self.subTest(shell=shell, how=how):
                    out = self.shell(f"""
                        F={path}; exec 3<clone; read c <&3; cd ctx/$c; exec 4<>ctl
                        echo "alloc {size}" >&4; read a <&4
                        ls mem; {how}
                        cmp $F mem/1 && cat mem/1 | cmp - $F && dd if=mem/1 bs=1M status=none | cmp - $F && echo same
                        cp $F-short mem/1; cmp -n 1000 $F-short mem/1 && cmp -i 1000 $F mem/1 && echo the rest stays
                        truncate -s 0 mem/1; truncate -s {size} mem/1; stat -c "%s %a" mem/1""", shell)
                    self.assertEqual(f"1\nsame\nthe rest stays\n{size} 666\n", out)
        self.nothing_is_left()

    def test_buffer_with_too_much(self):
        script = """
            exec 3<clone; read c <&3; cd ctx/$c; exec 4<>ctl; echo "alloc 1500000" >&4; read a <&4
            %s"""
        for command in ("dd if=/dev/zero of=mem/1 bs=1M count=2 conv=notrunc", "head -c 2000000 /dev/zero > mem/1",
                        "echo x >> mem/1", "truncate -s 5 mem/1", "truncate -s 1500001 mem/1", "rm -f mem/1",
                        "touch mem/2", "mv mem/1 mem/3", "chmod 600 mem/1"):
            with self.subTest(command=command):
                res = self.run_as_user(["bash", "-c", script % command])
                self.assertEqual(1, res.returncode, res)
                self.assertNotEqual("", res.stderr)
        self.nothing_is_left()

    def test_ends_and_errors_of_a_buffer(self):
        """With Linux 6.17, the call after a failed write gets an error, if it was not fsync."""
        res = self.python(REFUSED + """
import mmap
clone = os.open("clone", os.O_RDONLY)
name = "ctx/" + os.read(clone, 100).decode().strip()
ctl = os.open(name + "/ctl", os.O_RDWR)
def command(text):
    os.write(ctl, text)
    os.fstat(ctl)
    return os.read(ctl, 300)
size = 3000000
assert command(b"alloc %d" % size) == b"ok 1\\n"
f = os.open(name + "/mem/1", os.O_RDWR)
data = os.urandom(size)
assert os.pwrite(f, data, 0) == size
assert os.pread(f, size + 100, 0) == data
assert os.pread(f, 100, size - 10) == data[-10:] and os.pread(f, 10, size) == b"" == os.pread(f, 10, size + 1)

refused(lambda: os.pwrite(f, b"x" * 100, size - 10), errno.EFBIG, lambda: os.pread(f, 10, 0), errno.EIO)
assert os.pread(f, 10, size - 10) == data[-10:]
refused(lambda: os.pwrite(f, b"x" * 100, size - 10), errno.EFBIG, lambda: os.fsync(f), errno.EFBIG)
refused(lambda: os.pwrite(f, b"x", size), errno.EINVAL, lambda: os.fsync(f), errno.EINVAL)
written = os.pwrite(f, b"y" * size, 1000)  # Linux divides it, and what comes before the end is written
assert 0 < written < size - 1000, written
if not isPassedOn:
    fails(lambda: os.fsync(f), errno.EFBIG)
assert os.pread(f, size, 1000) == b"y" * written + data[1000 + written:]

private = mmap.mmap(f, size, mmap.MAP_PRIVATE, mmap.PROT_READ)
assert private[:1000] == data[:1000]
private.close()
fails(lambda: mmap.mmap(f, size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE), errno.EINVAL)
direct = os.open(name + "/mem/1", os.O_RDONLY | os.O_DIRECT)
assert os.pread(direct, 1000, 0) == data[:1000]
os.close(direct)

assert command(b"free 1") == b"ok\\n"
status = os.fstat(f)
assert (status.st_nlink, status.st_size) == (0, 0), status
fails(lambda: os.pread(f, 10, 0), errno.ENOENT)
refused(lambda: os.pwrite(f, b"x", 0), errno.ENOENT, lambda: os.fsync(f), errno.ENOENT)
fails(lambda: os.open(name + "/mem/1", os.O_RDONLY), errno.ENOENT)
assert command(b"alloc 100") == b"ok 2\\n"
g = os.open(name + "/mem/2", os.O_RDWR)
assert command(b"destroy") == b"ok\\n"
fails(lambda: os.pread(g, 10, 0), errno.ECANCELED)
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))

    def test_programs_with_a_buffer_each(self):
        script = """
            exec 3<clone; read c <&3; cd ctx/$c; exec 4<>ctl; echo "alloc 8000000" >&4; read a <&4
            head -c 8000000 /dev/urandom > $1
            for i in 1 2 3; do cp $1 mem/1; cmp $1 mem/1 || exit 1; done; echo right"""
        programs = []
        for i in range(8):
            path = os.path.join("/tmp", f"gpud-mount-test-{i}")
            self.addCleanup(os.remove, path)
            programs.append(self.background(["bash", "-c", script, "bash", path]))
        for program in programs:
            self.assertEqual(("right\n", ""), program.communicate(timeout=60))
        self.nothing_is_left()

    def test_transfer_that_hangs(self):
        """One delays nobody else. Who waits can only be killed once the context has ended."""
        holder = self.background(["bash", "-c", """exec 3<clone; read c <&3; exec 4<>ctx/$c/ctl; echo "alloc 100" >&4
                                                   read a <&4; echo "$a"; read"""])
        self.assertEqual("ok 1\n", holder.stdout.readline())
        for pid in self.workers():
            os.kill(pid, signal.SIGSTOP)
        reader = self.background(["cat", "ctx/1/mem/1"])
        time.sleep(0.2)
        self.assertIsNone(reader.poll())
        begin = time.monotonic()
        self.assertEqual("9p-gpu 1\n", self.text("version"))
        self.assertEqual("2\n", self.shell("cat clone"))
        self.assertLess(time.monotonic() - begin, SOON)
        reader.kill()
        time.sleep(0.2)
        self.assertIsNone(reader.poll(), "this got better: correct the documents")
        self.shell('echo destroy > ctx/1/ctl')
        reader.wait(SOON)
        self.nothing_is_left()

    def walkthrough(self):
        """The one that people copy, from docs/filesystem-spec.md. Only its mount is another."""
        document = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../docs/filesystem-spec.md")
        with open(document, encoding="utf-8") as f:
            script = f.read().split("\n## 5. End-to-End Shell Walkthrough\n")[1].split("```bash\n")[1].split("```")[0]
        paragraphs = script.split("\n\n")
        found = [i for i, text in enumerate(paragraphs) if "sudo mount " in text]
        self.assertEqual(1, len(found), "paragraphs with a mount")
        paragraphs[found[0]] = ""
        script = "\n\n".join(paragraphs)
        self.assertIn("/mnt/gpu0", script)
        return script.replace("/mnt/gpu0", self.mount_point)

    def test_walkthrough(self):
        """In all shells that are there, with "set -e", so that no error is overlooked."""
        directory = os.path.join(self.directory, "data")
        os.mkdir(directory)
        os.chmod(directory, 0o777)
        a, b = (array.array("f", (i % size for i in range(1048576))) for size in (1000, 7))
        for name, values in (("a.bin", a), ("b.bin", b)):
            with open(os.path.join(directory, name), "wb") as f:
                f.write(values.tobytes())
            os.chmod(os.path.join(directory, name), 0o644)
        with open(os.path.join(directory, "vec_add.cl"), "w", encoding="utf-8") as f:
            f.write(VEC_ADD)
        for shell in ("bash", "dash", "zsh", "busybox sh"):
            if shell == "zsh" and not shutil.which(shell):
                continue
            with self.subTest(shell=shell):
                res = subprocess.run([*shell.split(), "-c", "set -e\n" + self.walkthrough()], cwd=directory, text=True,
                                     capture_output=True, timeout=gpud.DEADLINE, check=False, **self.user())
                self.assertEqual((0, "", self.text("info")), (res.returncode, res.stderr, res.stdout))
                with open(os.path.join(directory, "c.bin"), "rb") as f:
                    self.assertTrue(array.array("f", (x + y for x, y in zip(a, b))).tobytes() == f.read())
                os.remove(os.path.join(directory, "c.bin"))
        self.nothing_is_left()

    def test_examples(self):
        """Those of the package. The mock can not run them, so they need a device of OpenCL."""
        self.stop(self.daemon)
        self.unmount(self.mount_point)
        config = self.default_config().replace("mock:0", os.environ.get("NINEP_GPU", "opencl:0"))
        path = self.write_config(config)
        if "NINEP_GPU" not in os.environ and self.run_daemon("--check", "--config", path).returncode != 0:
            self.skipTest("there is no OpenCL")
        self.daemon = self.start_daemon(config)
        self.mount()
        examples = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../examples")
        for command, last in ((["sh", f"{examples}/vec_add.sh"], "65536 sums are right"),
                              ([sys.executable, f"{examples}/sgemm.py"], "The result is right"),
                              ([os.path.join(os.path.dirname(gpud.DAEMON), "example_sgemm")], "The result is right"),
                              ([sys.executable, f"{examples}/batch.py"], "The result is right")):
            done = self.run_as_user([*command, self.mount_point])
            self.assertEqual((0, "", last), (done.returncode, done.stderr, done.stdout.splitlines()[-1]), done)
        self.unmount(self.mount_point)
        self.ends_well()  # Before it is killed: cleanups run in the opposite order

    def test_programs(self):
        """Shells see that a build has failed, and can read why. An editor can change a source."""
        self.assertEqual("error: the mock has no kernel 'vec_sub'\nstate: failed\n" + VEC_ADD.replace("add", "sub") +
                         "source build log kernels\nstate: ready\nformat: opencl-c\nkernels: vec_add\n", self.shell(f"""
            exec 3<clone; read c <&3; exec 4<>ctx/$c/ctl; echo prog >&4; read ok p <&4; cd ctx/$c/prog/$p
            echo '{VEC_ADD.replace("add", "sub").strip()}' > source
            {{ echo 'format=opencl-c' > build; }} 2>/dev/null && echo 'This had to fail'
            cat log build; echo; cat source
            ls -U | tr '\\n' ' ' | sed 's/ $/\\n/'
            text=$(sed 's/sub/add/' source); echo "$text" > source
            echo 'format=opencl-c' > build
            cat build"""))
        self.nothing_is_left()

    def test_ways_to_wait(self):
        """"sync FILE" of uutils is not here, as it does not wait. That of GNU does."""
        submit = "of=$Q/submit conv=notrunc,fsync"
        ways = {"dd": f"dd if=/dev/null {submit} status=none", "gnudd": f"gnudd if=/dev/null {submit} status=none",
                "busybox": f"busybox dd if=/dev/null {submit} 2>/dev/null", "gnusync": "gnusync $Q/submit",
                "python3": "python3 -c 'import os, sys; os.fsync(os.open(sys.argv[1], os.O_WRONLY))' $Q/submit",
                "printf": "printf 'dispatch 0 sleep_ms 1 --args u32:0\\n' | "
                          "dd of=$Q/ctl bs=4k conv=notrunc,fsync status=none"}
        tried = []
        for program, way in ways.items():
            if program != "printf" and not shutil.which(program):
                continue
            tried.append(program)
            with self.subTest(way=way):
                begin = time.monotonic()
                self.shell(f"""exec 3<clone; read c <&3; Q=ctx/$c/queue/0
                               echo 'dispatch 0 sleep_ms 1 --args u32:700' > $Q/ctl; {way}""")
                self.assertGreaterEqual(time.monotonic() - begin, 0.7)
        self.assertGreaterEqual(len(tried), 3, tried)
        self.nothing_is_left()

    def test_dispatch_that_is_refused(self):
        wait = "dd if=/dev/null of=$Q/submit conv=notrunc,fsync status=none 2>/dev/null; echo $?"
        for shell in ("bash", "dash"):
            with self.subTest(shell=shell):
                out = self.shell(f"""
                    exec 3<clone; read c <&3; Q=ctx/$c/queue/0
                    good() {{ (echo 'dispatch 0 sleep_ms 1 --args u32:1' > $Q/ctl) 2>/dev/null; echo $?; }}
                    good; (echo 'dispatch 0 nothing 1' > $Q/ctl) 2>/dev/null; echo $?
                    good; {wait}; grep ^last ctx/$c/status
                    echo reset > $Q/ctl; good; {wait}
                    exec 4<>$Q/ctl; echo 'dispatch 0 nothing 1' >&4; read a <&4; echo "$a"; {wait}
                    printf 'dispatch 0 nothing 1\\n' | dd of=$Q/ctl bs=4k conv=notrunc,fsync status=none 2>/dev/null; echo $?
                    """, shell)
                self.assertEqual("0\n1\n1\n1\nlast-error: ENOENT there is no such kernel\n0\n0\n"
                                 "error ENOENT there is no such kernel\n0\n1\n", out)
        self.nothing_is_left()

    def test_dispatch_in_parts(self):
        """bash and dd divide what is long. Linux sends each part as it gets it, and none of them may run."""
        arguments = " ".join(["u32:1000000"] * 128)
        res = self.python(f"""
import subprocess
clone = os.open("clone", os.O_RDONLY)
queue = "ctx/" + os.read(clone, 100).decode().strip() + "/queue/0/ctl"
ctl = os.open(queue, os.O_RDWR)
def command(text):
    os.write(ctl, text)
    os.fstat(ctl)
    return os.read(ctl, 300)
text = b"dispatch 0 sleep_ms 1 --args {arguments}\\n"
for end in range(40, 60):
    assert command(text[:end]).startswith(b"error EINVAL dispatch has to end with a newline"), end
assert command(text).startswith(b"error EINVAL the kernel does not take"), "128 arguments are possible"
# 512 bytes are a complete command, but for the newline
one = b"dispatch 0 sleep_ms 1" + b" " * (512 - 21 - 15) + b"--args u32:1000" + b"00\\n"
assert one[:512].endswith(b"u32:1000"), one
done = subprocess.run(["dd", "of=" + queue, "conv=notrunc", "status=none"], input=one, stderr=subprocess.PIPE)
assert done.returncode == 1, done
assert command(b"reset") == b"ok 1\\n", "a part has run"
done = subprocess.run(["dd", "of=" + queue, "bs=4k", "conv=notrunc", "status=none"], input=one.replace(b"100000", b"1"))
assert done.returncode == 0
assert command(b"reset") == b"ok 2\\n"
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))

    def test_batches(self):
        """A program gets each record of "events" at once, although it asks for more, and can wait for the next."""
        # Its text, as others may not read this directory
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../examples/batch.py"), encoding="utf-8") as f:
            module = f"__name__ = 'batch'\n{f.read()}"
        res = self.python(module + """
import threading
clone = os.open("clone", os.O_RDONLY)
queue = "ctx/" + os.read(clone, 100).decode().strip() + "/queue/0/"
ctl = os.open("ctx/1/ctl", os.O_RDWR)
os.write(ctl, b"alloc 4096")
assert os.read(ctl, 100) == b"ok 1\\n"
submit = os.open(queue + "submit", os.O_WRONLY)
events = os.open(queue + "events", os.O_RDONLY)
fence = os.open(queue + "fence", os.O_RDONLY)
def nap(number, ms):
    return bytes(Batch(number).bind(0, "sleep_ms").value(0, "I", ms).dispatch(1))
for number in range(1, 20):
    begin = time.monotonic()
    os.write(submit, nap(number, 20))
    done = events_of(os.read(events, 4096))
    took = time.monotonic() - begin
    assert [(e.batch, e.command, e.status) for e in done] == [(number, WHOLE_BATCH, 0)], done
    assert 0.02 <= took < 0.5, took
    assert os.pread(fence, 100, 0) == b"%d\\n" % number

# A large one, with an effect
many = Batch(20)
for i in range(3000):
    many.fill(1, i % 1024 * 4, 4, i.to_bytes(4, "little"))
assert os.write(submit, bytes(many)) == len(bytes(many))
os.fsync(submit)
with open("ctx/1/mem/1", "rb", buffering=0) as mem:
    assert mem.read(4) == (2048).to_bytes(4, "little")
assert len(events_of(os.read(events, 4096))) == 1

# A batch is refused, and those after it do not run. The errors of write are only sure to arrive with fsync
try:
    os.write(submit, bytes(Batch(21).bind(7, "a")))
    os.fsync(submit)
    print("nobody has said that it was refused")
except OSError as error:
    assert error.errno == errno.ENOENT, error
q = os.open(queue + "ctl", os.O_RDWR)
os.write(q, b"reset")
assert os.read(q, 100) == b"ok 22\\n"

# A read that waits can be given up, and ends with the context
waiting = threading.Thread(target=lambda: print(len(os.read(events, 4096)), flush=True))
waiting.start()
time.sleep(0.2)
os.write(ctl, b"destroy")
waiting.join(5)
""")
        self.assertEqual((0, "0\n", ""), (res.returncode, res.stdout, res.stderr))

    def test_killed_during_events(self):
        """To read events waits for as long as it takes, and a signal ends it at once."""
        holder = self.background(["bash", "-c", "exec 3<clone; read c <&3; echo $c; read"])
        number = holder.stdout.readline().strip()
        reading = self.background(["cat", f"ctx/{number}/queue/0/events"])
        time.sleep(0.3)
        self.assertIsNone(reading.poll())
        begin = time.monotonic()
        reading.terminate()
        reading.wait(5)
        self.assertLess(time.monotonic() - begin, 1)
        self.assertEqual("9p-gpu 1\n", self.shell("cat version"))

    def test_killed_during_fsync(self):
        """A signal that ends a program ends its wait. One that it handles does not. That is Linux."""
        holder = self.background(["bash", "-c", "exec 3<clone; read c <&3; echo $c; read"])
        self.assertEqual("1\n", holder.stdout.readline())
        for how in (signal.SIGKILL, signal.SIGINT, signal.SIGTERM):
            with self.subTest(how=how):
                self.shell("echo 'dispatch 0 sleep_ms 1 --args u32:900' > ctx/1/queue/0/ctl")
                begin = time.monotonic()
                program = self.background([sys.executable, "-c", f"""import os, signal
signal.signal({int(how)}, signal.SIG_DFL) if {int(how)} != signal.SIGKILL else None
os.fsync(os.open("ctx/1/queue/0/submit", os.O_WRONLY))"""])
                time.sleep(0.25)
                self.assertIsNone(program.poll())
                program.send_signal(how)
                program.wait(gpud.DEADLINE)
                self.assertLess(time.monotonic() - begin, SOON)
                self.shell("dd if=/dev/null of=ctx/1/queue/0/submit conv=notrunc,fsync status=none")
                self.assertGreaterEqual(time.monotonic() - begin, 0.85)

        # While one waits, Linux lets nobody else wait with the same file, and that one can not even be killed
        begin = time.monotonic()
        self.shell("echo 'dispatch 0 sleep_ms 1 --args u32:900' > ctx/1/queue/0/ctl")
        fsync = [sys.executable, "-c", "import os, sys; os.fsync(os.open(sys.argv[1], os.O_WRONLY))"]
        first = self.background([*fsync, "ctx/1/queue/0/submit"])
        time.sleep(0.2)
        second = self.background([*fsync, "ctx/1/queue/0/submit"])
        time.sleep(0.2)
        second.kill()
        time.sleep(0.1)
        self.assertIsNone(second.poll(), "this got better: correct the documents")
        self.shell("echo 'dispatch 0 sleep_ms 1 --args u32:0' > ctx/1/queue/0/ctl; cat ctx/1/status")
        self.assertLess(time.monotonic() - begin, 0.85, "others are not delayed")
        first.send_signal(signal.SIGINT)  # Python handles it, and so the wait goes on
        time.sleep(0.05)
        self.assertIsNone(first.poll(), "this got better: correct the documents")
        self.assertEqual(-signal.SIGINT, first.wait(gpud.DEADLINE))
        self.assertGreaterEqual(time.monotonic() - begin, 0.9)
        second.wait(SOON)
        holder.communicate("\n", timeout=gpud.DEADLINE)
        self.nothing_is_left()

    def test_many_fsync_at_once(self):
        res = self.python("""
import threading, time
clone = os.open("clone", os.O_RDONLY)
queue = "ctx/" + os.read(clone, 100).decode().strip() + "/queue/0/"
ctl = os.open(queue + "ctl", os.O_RDWR)
begin = time.monotonic()
os.write(ctl, b"dispatch 0 sleep_ms 1 --args u32:500\\n")
done = []
def wait(file):
    os.fsync(file)
    done.append(time.monotonic() - begin)
files = [os.open(queue + "submit", os.O_WRONLY) for _ in range(100)]
threads = [threading.Thread(target=wait, args=(file,)) for file in files]
for thread in threads:
    thread.start()
for thread in threads:
    thread.join()
assert len(done) == 100 and min(done) >= 0.5, done

# That of ctl waits too, and meanwhile nobody can write to this file. That is Linux
del done[:]
begin = time.monotonic()
os.write(ctl, b"dispatch 0 sleep_ms 1 --args u32:500\\n")
thread = threading.Thread(target=wait, args=(ctl,))
thread.start()
time.sleep(0.1)
other = os.open(queue + "ctl", os.O_WRONLY)
assert os.write(other, b"dispatch 0 sleep_ms 1 --args u32:0\\n") == 35
assert time.monotonic() - begin >= 0.5, "this got better: correct the documents"
thread.join()
assert done[0] >= 0.5, done
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))

    def test_context_that_ends_during_fsync(self):
        res = self.python(f"""
import threading, time
def sync(file):
    try:
        os.fsync(file)
    except OSError as error:
        return error.errno
    return 0
for what, expected in (("destroy", errno.ECANCELED), ("crash", errno.EIO), ("hang", errno.EIO)):
    clone = os.open("clone", os.O_RDONLY)
    name = "ctx/" + os.read(clone, 100).decode().strip()
    submit = os.open(name + "/queue/0/submit", os.O_WRONLY)
    with open(name + "/queue/0/ctl", "wb", buffering=0) as ctl:
        ctl.write(b"dispatch 0 sleep_ms 1 --args u32:100\\n")
        ctl.write(b"dispatch 0 crash 1\\n" if what == "crash" else b"dispatch 0 hang 1\\n")
    results = []
    begin = time.monotonic()
    thread = threading.Thread(target=lambda: results.append(sync(submit)))
    thread.start()
    time.sleep(0.05)
    assert results == []
    if what == "destroy":
        with open(name + "/ctl", "wb", buffering=0) as ctl:
            ctl.write(b"destroy")
    thread.join()
    elapsed = time.monotonic() - begin
    assert results == [expected], (what, results)
    assert elapsed < 0.5 if what != "hang" else {KERNEL_TIMEOUT} / 1000 <= elapsed < {KERNEL_TIMEOUT} / 1000 + 1, (what, elapsed)
    assert sync(submit) == expected
    os.close(clone)
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))
        self.nothing_is_left()

    def hang(self):
        """@return A program with a context, and one that waits for a kernel there that never ends."""
        holder = self.background(["bash", "-c", "exec 3<clone; read c <&3; echo $c; read"])
        number = holder.stdout.readline().strip()
        self.shell(f"echo 'dispatch 0 hang 1' > ctx/{number}/queue/0/ctl")
        waiting = self.background(["dd", "if=/dev/null", f"of=ctx/{number}/queue/0/submit", "conv=notrunc,fsync"])
        time.sleep(0.2)
        self.assertIsNone(waiting.poll())
        return holder, waiting

    def test_holder_killed_during_a_hang(self):
        """Its context ends at once, and not only once the kernel has had its time."""
        holder, waiting = self.hang()
        begin = time.monotonic()
        holder.kill()
        self.nothing_is_left()
        self.assertEqual(1, waiting.wait(gpud.DEADLINE))
        self.assertLess(time.monotonic() - begin, SOON)

    def test_sigterm_during_a_hang(self):
        holder, waiting = self.hang()
        begin = time.monotonic()
        self.stop(self.daemon)
        self.assertEqual(1, waiting.wait(gpud.DEADLINE))
        self.assertLess(time.monotonic() - begin, SOON)
        holder.communicate("\n", timeout=gpud.DEADLINE)
        subprocess.run(["umount", self.mount_point], check=True, timeout=gpud.DEADLINE)

    def test_others_compute_during_hangs_and_crashes(self):
        """Another mount gets each result, and the right one."""
        second = os.path.join(self.directory, "second")
        os.mkdir(second)
        self.mount(at=second)
        others = self.background(["bash", "-c", f"""
            cd {second}; exec 3<clone; read c <&3; exec 4<>ctx/$c/ctl; echo 'alloc 4096' >&4; read x <&4
            [ "$x" = 'ok 1' ] || exit 2
            for i in $(seq 300); do
                echo "dispatch 0 fill 1024 --args buf:1 u32:$i" > ctx/$c/queue/0/ctl
                dd if=/dev/null of=ctx/$c/queue/0/submit conv=notrunc,fsync status=none || exit 3
                [ $(od -An -tu4 -N4 -j4092 ctx/$c/mem/1) = $i ] || exit 4
            done"""])
        faults = 0
        while others.poll() is None:
            for kernel in ("hang", "crash"):
                holder = self.background(["bash", "-c", "exec 3<clone; read c <&3; echo $c; read"])
                number = holder.stdout.readline().strip()
                self.run_as_user(["bash", "-c", f"echo 'dispatch 0 {kernel} 1' > ctx/{number}/queue/0/ctl"])
                time.sleep(0.03)
                holder.kill()
                holder.wait()
                faults += 1
        self.assertEqual((0, ""), (others.returncode, others.stderr.read()))
        self.assertGreater(faults, 10, "this tested little")
        self.nothing_is_left()

    def test_forced_umount(self):
        """Linux gives up the connection, but does not close it. So contexts stay until a real umount."""
        programs = self.hang()
        res = subprocess.run(["umount", "-f", self.mount_point], check=False, capture_output=True, timeout=gpud.DEADLINE)
        self.assertNotEqual(0, res.returncode)
        res = subprocess.run(["cat", os.path.join(self.mount_point, "version")], check=False, capture_output=True,
                             timeout=gpud.DEADLINE)
        self.assertEqual(1, res.returncode, "this got better: correct the documents")
        for program in programs:
            program.kill()
            program.wait(gpud.DEADLINE)
        time.sleep(0.5)
        self.assertEqual(1, len(self.children(self.daemon)), "this got better: correct the documents")
        subprocess.run(["umount", self.mount_point], check=True, timeout=gpud.DEADLINE)
        self.becomes([], lambda: self.children(self.daemon), "workers")

    def test_refuses_everything_else(self):
        for command in (["mkdir", "x"], ["touch", "x"], ["rm", "-f", "version"], ["mv", "info", "x"],
                        ["ln", "info", "x"], ["ln", "-s", "info", "x"], ["chmod", "600", "clone"], ["rmdir", "ctx"]):
            with self.subTest(command=command):
                res = self.run_as_user(command)
                self.assertEqual(1, res.returncode, res)
        self.assertEqual("clone\nctx\ninfo\nstats\nversion\n", self.shell("ls"))

    def test_mount_for_one_user(self):
        """The option of the mount decides who can use it. The daemon only sees one connection for all."""
        user = self.user().get("user", gpud.USER.pw_uid)
        self.unmount(self.mount_point)
        self.mount(access=user)
        other = user + 1
        for script in ("cat clone", "ls ctx"):
            res = subprocess.run(["bash", "-c", script], cwd=self.mount_point, check=False, capture_output=True,
                                 text=True, user=other, group=other, extra_groups=[], timeout=gpud.DEADLINE)
            self.assertNotEqual(0, res.returncode, res)
            self.assertRegex(res.stderr, "Permission denied|Operation not permitted")
        self.assertEqual(1, self.last_number())

    def test_start_that_takes_long_delays_nobody(self):
        self.set_mode("slow")
        begin = time.monotonic()
        waiting = [self.background(["cat", "clone"]) for _ in range(4)]  # More than there are threads
        self.becomes(4, lambda: len(self.contexts()), "contexts")
        for _ in range(5):
            self.assertEqual("9p-gpu 1\n", self.text("version"))
            self.assertIn("state: starting", self.text("ctx", "1", "status"))
        self.assertLess(time.monotonic() - begin, SOON)
        self.assertTrue(all(program.poll() is None for program in waiting))

        numbers = [int(program.communicate(timeout=gpud.DEADLINE)[0]) for program in waiting]
        self.assertEqual([1, 2, 3, 4], sorted(numbers))
        self.assertGreater(time.monotonic() - begin, 1)
        self.nothing_is_left()

    def test_killed_while_it_waits(self):
        self.set_mode("silent")
        for how in (signal.SIGKILL, signal.SIGINT):
            with self.subTest(how=how):
                program = self.background(["cat", "clone"])
                self.becomes(1, lambda: len(self.contexts()), "contexts")
                time.sleep(0.1)  # Until it reads
                self.assertIsNone(program.poll())
                begin = time.monotonic()
                program.send_signal(how)
                program.wait(gpud.DEADLINE)
                self.nothing_is_left()
                self.assertLess(time.monotonic() - begin, SOON)

    def test_start_that_fails(self):
        self.set_mode("exits")
        res = self.run_as_user(["cat", "clone"])
        self.assertEqual(1, res.returncode, res)
        self.assertIn("Input/output error", res.stderr)
        self.nothing_is_left()
        self.set_mode("honest")
        self.assertEqual("2\n", self.shell("cat clone"))

    def test_daemon_that_ends(self):
        """A program that waits gets an error, and the mount can be removed."""
        holder = self.background(["bash", "-c", "exec 3<clone; read c <&3; echo $c; read; cat ctx/$c/status"])
        self.assertEqual("1\n", holder.stdout.readline())
        self.set_mode("silent")
        waiting = self.background(["cat", "clone"])
        self.becomes(2, lambda: len(self.contexts()), "contexts")
        time.sleep(0.1)
        self.stop(self.daemon)
        self.assertEqual(1, waiting.wait(gpud.DEADLINE))
        holder.communicate("\n", timeout=gpud.DEADLINE)
        self.assertEqual(1, holder.returncode)
        # An ismount() would ask the daemon, which is gone
        subprocess.run(["umount", self.mount_point], check=True, timeout=gpud.DEADLINE)

    def test_attributes(self):
        for name, kind, mode in (("version", stat.S_IFREG, 0o444), ("clone", stat.S_IFREG, 0o666),
                                 ("ctx", stat.S_IFDIR, 0o555)):
            status = os.stat(os.path.join(self.mount_point, name))
            self.assertEqual((kind | mode, gpud.USER.pw_uid, 0 if kind == stat.S_IFREG else status.st_size),
                             (status.st_mode, status.st_uid, status.st_size), name)
        found = self.shell("exec 3<clone; read c <&3; cd ctx/$c/queue; stat -c '%n %a %F %s' . 0 0/*")
        self.assertEqual([". 555 directory", "0 555 directory", "0/ctl 666 regular empty file 0",
                          "0/events 444 regular empty file 0", "0/fence 444 regular empty file 0",
                          "0/submit 222 regular empty file 0"],
                         [line if "file" in line else line.rsplit(" ", 1)[0] for line in found.splitlines()])


class TlsMountTest(gpud.TlsTest, MountTest):
    """The same, and over the network: mount.9ps encrypts for the kernel's client, which can not do that."""

    TLS = ""  # More options for mount.9ps

    def setUp(self):
        super().setUp()
        os.chmod(self.directory, 0o711)

    def user(self):
        """Somebody whom the server does not know: on another computer, accounts have other numbers."""
        return {"user": 4321, "group": 4321, "extra_groups": []}

    def default_config(self, extra="", threads=2):
        return self.tls_config(f"gpu-threads: {threads}\n{extra}")

    def mount(self, name="gpu0", at=None, access="any"):
        at = at or self.mount_point
        keys = ",".join(f"{option}={self.keys[file]}" for option, file in
                        (("cert", "user.crt"), ("key", "user.key"), ("ca", "servers.crt")))
        done = subprocess.run([os.environ["MOUNT_9PS"], f"127.0.0.1:/{name}", at, "-o",
                               f"port={self.port},{keys},access={access},cache=none,msize=1048576{self.TLS}"],
                              capture_output=True, text=True, timeout=gpud.DEADLINE, check=False)
        self.assertEqual(0, done.returncode, done)
        self.addCleanup(self.unmount, at)


class KernelTlsMountTest(TlsMountTest):
    """Here the client's kernel encrypts."""

    TLS = ",ktls"

    def setUp(self):
        if ssl.OPENSSL_VERSION_INFO < (3, 2):
            self.skipTest("mount.9ps needs OpenSSL 3.2 for it")
        super().setUp()


def load_tests(loader, tests, _):
    """Those of TlsTest run without a mount, and some of MountTest are enough with the last one."""
    chosen = unittest.TestSuite()
    for case in (test for group in tests for test in group):
        name = case.id().rsplit(".", 1)[1]
        if isinstance(case, TlsMountTest) and not hasattr(MountTest, name):
            continue
        if isinstance(case, KernelTlsMountTest) and name not in ("test_walkthrough", "test_eight_programs"):
            continue
        chosen.addTest(case)
    return chosen


if __name__ == "__main__":
    unittest.main()
