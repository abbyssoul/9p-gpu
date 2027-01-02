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

import errno
import os
import signal
import stat
import subprocess
import sys
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../integration"))

import test_9p_gpud as gpud  # noqa: E402  pylint: disable=wrong-import-position

SOON = 0.5  # Seconds. Far less than the 1 s that a slow worker takes


class MountTest(gpud.WorkerTest):
    def setUp(self):
        super().setUp()
        self.assertEqual(0, os.getuid(), "only root can mount")
        self.mount_point = os.path.join(self.directory, "mount")
        os.mkdir(self.mount_point)
        self.daemon = self.start_daemon(self.default_config(), program=self.program)
        self.addCleanup(self.ends_well)
        self.mount()

    def mount(self, name="gpu0"):
        options = (f"trans=unix,version=9p2000.L,uname={gpud.USER.pw_name},aname={name},access=any,cache=none,"
                   "msize=1048576")
        subprocess.run(["mount", "-i", "-t", "9p", self.socket_path, self.mount_point, "-o", options], check=True,
                       timeout=gpud.DEADLINE)
        self.addCleanup(self.unmount)

    def ends_well(self):
        """Whatever the test did, no context is left without the mount, and a sanitizer found nothing."""
        if self.daemon.poll() is None:
            self.becomes([], lambda: self.children(self.daemon), "workers after the mount")
            self.stop(self.daemon)
        self.assertEqual(0, self.daemon.returncode, self._read_log(self.daemon))

    def unmount(self):
        if os.path.ismount(self.mount_point):
            subprocess.run(["umount", self.mount_point], check=True, timeout=gpud.DEADLINE)

    def run_as_user(self, command, **options):
        return subprocess.run(command, cwd=self.mount_point, capture_output=True, text=True, timeout=gpud.DEADLINE,
                              check=False, **gpud.as_user(), **options)

    def shell(self, script, shell="bash"):
        """What a script prints. It may not fail, nor complain."""
        res = self.run_as_user([shell, "-c", script])
        self.assertEqual((0, ""), (res.returncode, res.stderr), script)
        return res.stdout

    def python(self, script):
        return self.run_as_user([sys.executable, "-c", "import errno, os\n" + script])

    def background(self, command):
        proc = subprocess.Popen(command, cwd=self.mount_point, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, **gpud.as_user())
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
        self.assertEqual("clone\nctx\ninfo\nversion\n", self.shell("ls"))
        self.assertEqual("9p-gpu 1\n", self.shell("cat version"))
        self.assertIn("backend: mock\n", self.shell("cat info"))
        self.assertEqual("1\nctl\nmem\nqueue\nstatus\n", self.shell("exec 3<clone; read c <&3; ls ctx; ls ctx/$c"))
        self.nothing_is_left()

    def test_all_shares_in_one_mount(self):
        self.unmount()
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
                    touch -d 2001-01-01 ctl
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
        """Linux does not pass on errors of write. If this fails with another kernel, correct the documents."""
        res = self.python("""
def fails(what, expected):
    try:
        what()
    except OSError as error:
        assert error.errno == expected, error
    else:
        raise AssertionError("no error")
clone = os.open("clone", os.O_RDONLY)
name = "ctx/" + os.read(clone, 100).decode().strip()
status = lambda: open(name + "/status").read()
ctl = os.open(name + "/ctl", os.O_WRONLY)
assert os.write(ctl, b"free 77") == 0
fails(lambda: os.write(ctl, b"alloc 16"), errno.EIO)
assert "buffers: 0\\n" in status() and "last-error: ENOENT" in status(), status()
assert os.write(ctl, b"free 77") == 0
fails(lambda: os.fsync(ctl), errno.ENOENT)
assert os.write(ctl, b"alloc 16") == 8
assert "buffers: 1\\n" in status(), status()
""")
        self.assertEqual((0, ""), (res.returncode, res.stderr))
        for shell in ("bash", "dash"):
            with self.subTest(shell=shell):
                res = self.run_as_user([shell, "-c", "exec 3<clone; read c <&3; echo 'free 77' > ctx/$c/ctl"])
                self.assertEqual(1, res.returncode, res)
                self.assertIn("I/O error" if shell == "dash" else "Input/output error", res.stderr)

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
                    self.assertEqual(f"1\nsame\nthe rest stays\n{size} 660\n", out)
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
        """What a failed write does to the next call is Linux. If this fails with another kernel, correct the documents."""
        res = self.python("""
import mmap
def fails(what, expected):
    try:
        what()
    except OSError as error:
        assert error.errno == expected, error
    else:
        raise AssertionError("no error")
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

assert os.pwrite(f, b"x" * 100, size - 10) == 0
fails(lambda: os.pread(f, 10, 0), errno.EIO)
assert os.pread(f, 10, size - 10) == data[-10:]
assert os.pwrite(f, b"x" * 100, size - 10) == 0
fails(lambda: os.fsync(f), errno.EFBIG)
assert os.pwrite(f, b"x", size) == 0
fails(lambda: os.fsync(f), errno.EINVAL)
written = os.pwrite(f, b"y" * size, 1000)  # Linux divides it, and what comes before the end is written
assert 0 < written < size - 1000, written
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
assert os.pwrite(f, b"x", 0) == 0
fails(lambda: os.fsync(f), errno.ENOENT)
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

    def test_refuses_everything_else(self):
        for command in (["mkdir", "x"], ["touch", "x"], ["rm", "-f", "version"], ["mv", "info", "x"],
                        ["ln", "info", "x"], ["ln", "-s", "info", "x"], ["chmod", "600", "clone"], ["rmdir", "ctx"]):
            with self.subTest(command=command):
                res = self.run_as_user(command)
                self.assertEqual(1, res.returncode, res)
        self.assertEqual("clone\nctx\ninfo\nversion\n", self.shell("ls"))

        # Nobody else gets in, though there is only one connection for all users
        other = gpud.USER.pw_uid + 1
        for script in ("cat clone", "ls ctx"):
            res = subprocess.run(["bash", "-c", script], cwd=self.mount_point, check=False, capture_output=True,
                                 text=True, user=other, group=other, extra_groups=[], timeout=gpud.DEADLINE)
            self.assertNotEqual(0, res.returncode, res)
            self.assertIn("Permission denied", res.stderr)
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
        for name, kind, mode in (("version", stat.S_IFREG, 0o444), ("clone", stat.S_IFREG, 0o660),
                                 ("ctx", stat.S_IFDIR, 0o550)):
            status = os.stat(os.path.join(self.mount_point, name))
            self.assertEqual((kind | mode, gpud.USER.pw_uid, 0 if kind == stat.S_IFREG else status.st_size),
                             (status.st_mode, status.st_uid, status.st_size), name)


if __name__ == "__main__":
    unittest.main()
