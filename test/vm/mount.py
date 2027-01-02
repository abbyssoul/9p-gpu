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
        options = f"trans=unix,version=9p2000.L,uname={gpud.USER.pw_name},aname={name},access=any,cache=none"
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
        self.assertEqual("1\nctl\nmem\nstatus\n", self.shell("exec 3<clone; read c <&3; ls ctx; ls ctx/$c"))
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
