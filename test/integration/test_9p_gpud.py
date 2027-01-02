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
"""End-to-end tests of 9p-gpud: the real daemon over a Unix socket with a 9P2000.L client.

  NINEP_GPUD=path  the daemon binary to test. Required.
"""

import array
import errno
import hashlib
import os
import pwd
import random
import resource
import select
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

from certificates import Certificates

sys.path.append(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../examples"))
from batch import WHOLE_BATCH, Batch, events_of  # noqa: E402  pylint: disable=wrong-import-position

DAEMON = os.path.abspath(os.environ["NINEP_GPUD"])
WORKER = os.path.join(os.path.dirname(DAEMON), "../libexec/9p-gpu/9p-gpu-worker")
IS_ROOT = os.getuid() == 0
USER = (next(a for a in pwd.getpwall() if 1000 <= a.pw_uid < 60000) if IS_ROOT else pwd.getpwuid(os.getuid()))

NOFID = 0xFFFFFFFF
NOTAG = 0xFFFF
DEADLINE = 10
SHARE = ["clone", "ctx", "info", "stats", "version"]

# 9P2000.L message types
RLERROR = 7
TLOPEN = 12
TGETATTR = 24
TREADDIR = 40
TFSYNC = 50
TVERSION = 100
TATTACH = 104
TFLUSH = 108
TWALK = 110
TREAD = 116
TWRITE = 118
TCLUNK = 120


def as_user():
    """Run as an unprivileged user if the test suite itself runs as root."""
    return {"user": USER.pw_uid, "group": USER.pw_gid, "extra_groups": []} if IS_ROOT else {}


def command_as_root():
    """What to put before a command to run it as root, or None. A user namespace makes anybody root, if it is allowed."""
    if IS_ROOT:
        return []
    command = ["unshare", "--map-root-user"]
    try:
        made = subprocess.run([*command, "id", "-u"], capture_output=True, text=True, timeout=DEADLINE, check=False)
    except FileNotFoundError:
        return None
    return command if made.returncode == 0 and made.stdout.strip() == "0" else None


class RemoteError(Exception):
    def __init__(self, code):
        self.code = code
        super().__init__(f"errno {code} ({errno.errorcode.get(code, 'UNKNOWN')})")


class Client:
    """Minimal 9P2000.L client supporting single calls, fsync, and pipelined batches."""

    def __init__(self, connection):
        self.connection = connection
        self.connection.settimeout(DEADLINE)
        self._next_tag = 1

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.connection.close()

    @staticmethod
    def text(value):
        data = value.encode("utf-8")
        return struct.pack("<H", len(data)) + data

    def next_tag(self):
        tag = self._next_tag
        self._next_tag = 1 if self._next_tag >= 0xFFFE else self._next_tag + 1
        return tag

    def receive(self, size):
        data = bytearray(size)
        received = 0
        while received < size:
            count = self.connection.recv_into(memoryview(data)[received:])
            if count == 0:
                raise EOFError("connection closed")
            received += count
        return bytes(data)

    def send_frame(self, kind, body, tag=None):
        if tag is None:
            tag = NOTAG if kind == TVERSION else self.next_tag()
        self.connection.sendall(struct.pack("<IBH", 7 + len(body), kind, tag) + body)
        return tag

    def recv_frame(self):
        size, reply, tag = struct.unpack("<IBH", self.receive(7))
        payload = self.receive(size - 7)
        return reply, tag, payload

    def call(self, kind, body):
        tag = self.send_frame(kind, body)
        reply, reply_tag, payload = self.recv_frame()
        assert reply_tag == tag, (reply_tag, tag)
        if reply == RLERROR:
            raise RemoteError(struct.unpack("<I", payload)[0])
        assert reply == kind + 1, (reply, kind + 1)
        return payload

    def send_batch(self, frames):
        """Send several (kind, body) requests without waiting, then collect replies indexed by tag."""
        expected = {}
        wire = bytearray()
        for kind, body in frames:
            tag = NOTAG if kind == TVERSION else self.next_tag()
            wire.extend(struct.pack("<IBH", 7 + len(body), kind, tag) + body)
            expected[tag] = kind
        self.connection.sendall(bytes(wire))

        results = {}
        for _ in range(len(frames)):
            reply, tag, payload = self.recv_frame()
            kind = expected.pop(tag)
            if reply == RLERROR:
                results[tag] = RemoteError(struct.unpack("<I", payload)[0])
            else:
                assert reply == kind + 1, (reply, kind + 1)
                results[tag] = payload
        return results

    def version(self, dialect="9P2000.L+ordered", size=1048576):
        payload = self.call(TVERSION, struct.pack("<I", size) + self.text(dialect))
        msize, length = struct.unpack_from("<IH", payload, 0)
        return msize, payload[6:6 + length].decode("utf-8")

    def attach(self, aname, user=USER.pw_name, uid=USER.pw_uid, fid=0):
        body = struct.pack("<II", fid, NOFID) + self.text(user) + self.text(aname) + struct.pack("<I", uid)
        return self.call(TATTACH, body)

    def walk(self, fid, newfid, *names):
        body = struct.pack("<IIH", fid, newfid, len(names)) + b"".join(self.text(n) for n in names)
        reply = self.call(TWALK, body)
        count = struct.unpack_from("<H", reply, 0)[0]
        if count != len(names):
            raise RemoteError(errno.ENOENT)
        return count

    def lopen(self, fid, flags=0):
        return self.call(TLOPEN, struct.pack("<II", fid, flags))

    def readdir(self, fid, offset=0, count=65536):
        payload = self.call(TREADDIR, struct.pack("<IQI", fid, offset, count))
        data_len = struct.unpack_from("<I", payload, 0)[0]
        data = payload[4:4 + data_len]
        entries = []
        pos = 0
        while pos < len(data):
            # qid[13] offset[8] type[1] name[s]
            next_off, entry_type, name_len = struct.unpack_from("<QBH", data, pos + 13)
            name = data[pos + 24:pos + 24 + name_len].decode("utf-8")
            entries.append((name, entry_type, next_off))
            pos += 24 + name_len
        return entries

    def read(self, fid, offset=0, count=65536):
        payload = self.call(TREAD, struct.pack("<IQI", fid, offset, count))
        data_len = struct.unpack_from("<I", payload, 0)[0]
        return payload[4:4 + data_len]

    def write(self, fid, data, offset=0):
        payload = self.call(TWRITE, struct.pack("<IQI", fid, offset, len(data)) + data)
        return struct.unpack("<I", payload)[0]

    def fsync(self, fid, datasync=0):
        self.call(TFSYNC, struct.pack("<II", fid, datasync))

    def open(self, fid, *names, flags=os.O_RDONLY, start=0):
        self.walk(start, fid, *names)
        self.lopen(fid, flags)

    def read_text(self, *names, fid=8):
        """All of a small text file."""
        self.open(fid, *names)
        try:
            return self.read(fid).decode("utf-8")
        finally:
            self.clunk(fid)

    def command(self, fid, text):
        """Do a command of ctl, and read its reply."""
        self.write(fid, text.encode("utf-8"))
        return self.read(fid).decode("utf-8")

    def transfer(self, fid, parts, at_once=8):
        """Many reads or writes without waiting for each answer. A part is an offset and data, or an offset and a size.

        @return What the parts have read, or how many bytes they wrote, in their order. Errors are in the list too.
        """
        results = [None] * len(parts)
        under_way = {}
        sent = done = 0
        while done < len(parts):
            while sent < len(parts) and len(under_way) < at_once:
                offset, what = parts[sent]
                is_read = isinstance(what, int)
                head = struct.pack("<IQI", fid, offset, what if is_read else len(what))
                tag = self.send_frame(TREAD if is_read else TWRITE, head if is_read else head + what)
                under_way[tag] = sent
                sent += 1
            reply, tag, payload = self.recv_frame()
            index = under_way.pop(tag)
            if reply == RLERROR:
                results[index] = RemoteError(struct.unpack("<I", payload)[0])
            else:
                results[index] = payload[4:] if reply == TREAD + 1 else struct.unpack("<I", payload)[0]
            done += 1
        return results

    def clunk(self, fid):
        self.call(TCLUNK, struct.pack("<I", fid))

    def list_dir(self, dir_fid=0, scratch_fid=9):
        self.walk(dir_fid, scratch_fid)
        try:
            self.lopen(scratch_fid, 0)
            names = []
            offset = 0
            while True:
                entries = self.readdir(scratch_fid, offset)
                if not entries:
                    break
                for name, _, next_off in entries:
                    names.append(name)
                    offset = next_off
            return sorted(names)
        finally:
            self.clunk(scratch_fid)

    def list_dir_of(self, *names, fid=7):
        """What is in a directory, by its name."""
        self.walk(0, fid, *names)
        try:
            return self.list_dir(fid)
        finally:
            self.clunk(fid)


class DaemonTest(unittest.TestCase):
    """What tests need to run the daemon."""

    def setUp(self):
        self.directory = tempfile.mkdtemp(prefix="9p-gpud-test-")
        self.addCleanup(shutil.rmtree, self.directory)
        if IS_ROOT:
            os.chown(self.directory, USER.pw_uid, USER.pw_gid)
        self.socket_path = os.path.join(self.directory, "gpu.sock")

    def write_config(self, text, name="9p-gpud.conf"):
        path = os.path.join(self.directory, name)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        os.chmod(path, 0o644)
        return path

    def default_config(self, extra="", threads=2):
        return (
            f"listen: unix:{self.socket_path}\n"
            "share: gpu0 mock:0\n"
            "auth: local\n"
            f"gpu-threads: {threads}\n"
            f"{extra}"
        )

    def run_daemon(self, *args, program=DAEMON):
        return subprocess.run([program, *args], capture_output=True, text=True, timeout=DEADLINE, check=False, **as_user())

    def start_daemon(self, config_text, name="9p-gpud.conf", program=DAEMON, **options):
        config_path = self.write_config(config_text, name)
        log_path = os.path.join(self.directory, f"log-{name}")
        log_file = open(log_path, "w+", encoding="utf-8")
        self.addCleanup(log_file.close)
        proc = subprocess.Popen([program, "--config", config_path], stdout=log_file, stderr=log_file, **options,
                                **as_user())
        proc.log_path = log_path
        self.addCleanup(self._kill_if_running, proc)

        # Wait until the Unix socket accepts connections.
        deadline = time.monotonic() + DEADLINE
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                self.fail(f"daemon exited early ({proc.returncode}): {self._read_log(proc)}")
            if os.path.exists(self.socket_path):
                probe = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                try:
                    probe.connect(self.socket_path)
                    probe.close()
                    return proc
                except OSError:
                    probe.close()
            time.sleep(0.01)
        self.fail(f"daemon did not listen in time: {self._read_log(proc)}")

    @staticmethod
    def _kill_if_running(proc):
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    @staticmethod
    def _read_log(proc):
        with open(proc.log_path, encoding="utf-8") as f:
            return f.read()

    def connect(self, dialect="9P2000.L+ordered"):
        conn = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            conn.connect(self.socket_path)
        except BaseException:
            conn.close()
            raise
        client = Client(conn)
        try:
            _, negotiated = client.version(dialect=dialect)
        except BaseException:
            conn.close()
            raise
        self.assertEqual(dialect, negotiated)
        return client


class ServingTest(DaemonTest):
    def test_version_and_help(self):
        res = self.run_daemon("--version")
        self.assertEqual(0, res.returncode, res)
        self.assertIn("9p-gpud", res.stdout)

        res = self.run_daemon("--help")
        self.assertEqual(0, res.returncode, res)

        res = self.run_daemon("--no-such-flag")
        self.assertNotEqual(0, res.returncode)

    def test_check_valid_and_invalid_configs(self):
        ok_cfg = self.write_config(self.default_config())
        res = self.run_daemon("--check", "--config", ok_cfg)
        self.assertEqual(0, res.returncode, res)
        self.assertIn("no problems found", res.stdout)

        bad_cases = [
            ("unknown-key", self.default_config("no-such-setting: 1024\n"), "line 5"),
            ("out-of-range", self.default_config("max-contexts: 0\n"), "max-contexts"),
            ("tls-auth", "listen: tls:[::]:5641\nshare: gpu0 mock:0\nauth: local\n", "'auth'"),
            ("tls-files", "listen: tls:[::]:5641\nshare: gpu0 mock:0\nauth: certificate\n", "'tls-certificate'"),
            ("opencl-share", f"listen: unix:{self.socket_path}\nshare: gpu0 cuda:0\nauth: local\n", "line 2"),
            ("cert-auth", f"listen: unix:{self.socket_path}\nshare: gpu0 mock:0\nauth: certificate\n", "'auth'"),
            ("no-threads", f"listen: unix:{self.socket_path}\nshare: gpu0 mock:0\nauth: local\ngpu-threads: 0\n", "line 4"),
            ("device-name", f"listen: unix:{self.socket_path}\nshare: gpu0 mock:banana\nauth: local\n", "line 2"),
            ("long-path", f"listen: unix:/{'x' * 150}\nshare: gpu0 mock:0\nauth: local\n", "line 1"),
            ("same-path", f"listen: unix:{self.socket_path}\nlisten: unix:{self.socket_path}\n", "line 2"),
            ("missing-share", f"listen: unix:{self.socket_path}\nauth: local\n", "'share'"),
        ]
        for label, text, expected in bad_cases:
            with self.subTest(label=label):
                cfg = self.write_config(text, f"{label}.conf")
                checked = self.run_daemon("--check", "--config", cfg)
                self.assertEqual(78, checked.returncode, checked)  # EX_CONFIG
                self.assertIn(expected, checked.stderr)

    def test_device_that_is_not_there(self):
        """Whether there is no OpenCL at all, or no device with that number: the log says it."""
        config = self.write_config(self.default_config().replace("mock:0", "opencl:255"))
        for arguments in (["--check"], []):
            res = self.run_daemon(*arguments, "--config", config)
            self.assertEqual(1, res.returncode, res)
            self.assertIn("Can not use opencl:255 for 'gpu0'", res.stderr)
            self.assertRegex(res.stderr, "no such device|no libOpenCL")

    def test_refuses_root(self):
        as_root = command_as_root()
        if as_root is None:
            # In CI it must not go unnoticed that this was not tested
            (self.fail if os.environ.get("CI") else self.skipTest)("nobody can be root here")

        cfg = self.write_config(self.default_config())
        for arguments in (["--check"], []):
            with self.subTest(arguments=arguments):
                res = subprocess.run([*as_root, DAEMON, *arguments, "--config", cfg], capture_output=True, text=True,
                                     timeout=DEADLINE, check=False)
                self.assertEqual(1, res.returncode, res)
                self.assertIn("not as root", res.stderr)
                self.assertFalse(os.path.exists(self.socket_path))

    def test_attach_and_list(self):
        cfg = self.default_config("share: gpu1 mock:1\n")
        daemon = self.start_daemon(cfg)

        with self.connect() as client:
            client.attach("gpu0")
            self.assertEqual(SHARE, client.list_dir())

        with self.connect() as client:
            client.attach("")
            self.assertEqual(["gpu0", "gpu1"], client.list_dir())

        # Pipelined walk + lopen + readdir + clunk in a single send under 9P2000.L+ordered.
        with self.connect("9P2000.L+ordered") as client:
            client.attach("gpu0")
            results = client.send_batch([
                (TWALK, struct.pack("<IIH", 0, 5, 0)),
                (TLOPEN, struct.pack("<II", 5, 0)),
                (TREADDIR, struct.pack("<IQI", 5, 0, 4096)),
                (TCLUNK, struct.pack("<I", 5)),
            ])
            for value in results.values():
                self.assertNotIsInstance(value, RemoteError)

        daemon.send_signal(signal.SIGTERM)
        self.assertEqual(0, daemon.wait(DEADLINE), self._read_log(daemon))

    def test_rejects_other_user(self):
        daemon = self.start_daemon(self.default_config())
        with self.connect() as client:
            with self.assertRaises(RemoteError):
                client.attach("gpu0", user="not-this-user")
        daemon.send_signal(signal.SIGTERM)
        self.assertEqual(0, daemon.wait(DEADLINE), self._read_log(daemon))

    def test_stops_within_one_second_with_client_connected(self):
        daemon = self.start_daemon(self.default_config())
        with self.connect() as c1, self.connect() as c2:
            c1.attach("gpu0")
            c2.attach("gpu0")
            self.assertEqual(SHARE, c1.list_dir())

            start = time.monotonic()
            daemon.send_signal(signal.SIGTERM)
            rc = daemon.wait(timeout=2.0)
            elapsed = time.monotonic() - start
            self.assertEqual(0, rc, self._read_log(daemon))
            self.assertLess(elapsed, 1.0, f"shutdown took {elapsed:.3f}s")

    def test_removes_stale_socket_and_refuses_active_socket(self):
        stale = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        stale.bind(self.socket_path)
        stale.close()
        self.assertTrue(os.path.exists(self.socket_path))

        daemon = self.start_daemon(self.default_config())
        # A second daemon on the same active socket must fail.
        second = self.run_daemon("--config", os.path.join(self.directory, "9p-gpud.conf"))
        self.assertNotEqual(0, second.returncode)

        daemon.send_signal(signal.SIGTERM)
        self.assertEqual(0, daemon.wait(DEADLINE), self._read_log(daemon))


class WorkerTest(DaemonTest):
    """What tests of contexts need. A copy of it gets a worker that can be told to misbehave, and can be found."""

    def setUp(self):
        super().setUp()
        os.makedirs(os.path.join(self.directory, "bin"))
        os.makedirs(os.path.join(self.directory, "libexec/9p-gpu"))
        self.program = shutil.copy(DAEMON, os.path.join(self.directory, "bin"))
        self.real_worker = shutil.copy(WORKER, os.path.join(self.directory, "real-worker"))
        self.mode_path = os.path.join(self.directory, "mode")
        self.worker = os.path.join(self.directory, "libexec/9p-gpu/9p-gpu-worker")
        self.set_mode("honest")
        with open(self.worker, "w", encoding="utf-8") as f:
            f.write("#!/bin/sh\n"
                    f"read mode < '{self.mode_path}'\n"
                    'case "$mode" in\n'
                    f"honest) exec '{self.real_worker}' \"$@\";;\n"
                    f"slow) sleep 1; exec '{self.real_worker}' \"$@\";;\n"
                    f"silent) exec tail -f '{self.mode_path}';;\n"
                    "esac\n"
                    "exit 7\n")
        os.chmod(self.worker, 0o755)

    def set_mode(self, mode):
        """How workers behave that start from now on."""
        with open(self.mode_path + ".new", "w", encoding="utf-8") as f:
            f.write(mode + "\n")
        os.chmod(self.mode_path + ".new", 0o644)
        os.rename(self.mode_path + ".new", self.mode_path)

    def workers(self):
        """The processes of this test's workers, whoever is their parent now, but no zombies."""
        found = []
        for pid in filter(str.isdigit, os.listdir("/proc")):
            try:
                with open(f"/proc/{pid}/cmdline", "rb") as f:
                    words = f.read().split(b"\0")
            except OSError:
                continue
            mine = {self.real_worker.encode(), self.mode_path.encode()}
            if mine.intersection(words):
                found.append(int(pid))
        return found

    @staticmethod
    def children(daemon):
        """All children, also those that only have to be reaped."""
        found = []
        for task in os.listdir(f"/proc/{daemon.pid}/task"):
            with open(f"/proc/{daemon.pid}/task/{task}/children", encoding="ascii") as f:
                found += f.read().split()
        return found

    @staticmethod
    def descriptors(daemon):
        """Without pipes: libapsio keeps up to 32 for large reads."""
        kinds = []
        for name in os.listdir(f"/proc/{daemon.pid}/fd"):
            try:
                kinds.append(os.readlink(f"/proc/{daemon.pid}/fd/{name}"))
            except FileNotFoundError:
                pass  # It was just closed
        pipes = sum(kind.startswith("pipe:") for kind in kinds)
        assert pipes <= 64 + 2, pipes
        return len(kinds) - pipes

    def becomes(self, expected, ask, what):
        deadline = time.monotonic() + DEADLINE
        while (value := ask()) != expected:
            if time.monotonic() > deadline:
                self.fail(f"{what}: {value} instead of {expected}")
            time.sleep(0.005)

    def start(self, extra="", threads=2):
        """Without confinement: otherwise nobody can see the daemon's descriptors, and count them."""
        daemon = self.start_daemon(self.default_config("worker-confinement: no\n" + extra, threads), program=self.program)
        # The connection that start_daemon tried is closed some time later
        with self.share():
            pass
        self.becomes([], lambda: self.children(daemon), "workers after the start")
        self.becomes(True, lambda: self.descriptors(daemon) == self._settled(daemon), "descriptors do not settle")
        return daemon

    def _settled(self, daemon):
        time.sleep(0.05)
        return self.descriptors(daemon)

    def share(self, name="gpu0"):
        client = self.connect()
        try:
            client.attach(name)
        except BaseException:
            client.connection.close()
            raise
        return client

    def clone(self, client, fid=1):
        client.open(fid, "clone", flags=os.O_RDWR)
        return client.read(fid).decode("utf-8").strip()

    def list_of(self, client, *names):
        client.walk(0, 20, *names)
        try:
            return client.list_dir(20, 21)
        finally:
            client.clunk(20)

    def stop(self, daemon):
        """SIGTERM. It has to end soon, whatever it does, and to leave nothing behind."""
        start = time.monotonic()
        daemon.send_signal(signal.SIGTERM)
        self.assertEqual(0, daemon.wait(DEADLINE), self._read_log(daemon))
        elapsed = time.monotonic() - start
        self.assertLess(elapsed, 2.0, self._read_log(daemon))
        self.assertEqual([], self.workers())
        self.assertFalse(os.path.exists(self.socket_path))


class ContextTest(WorkerTest):
    """The daemon with contexts."""

    def check(self, extra=""):
        cfg = self.write_config(self.default_config(extra), "check.conf")
        return self.run_daemon("--check", "--config", cfg, program=self.program)

    def test_check_asks_the_device(self):
        res = self.check("vram-mib: 8192\n")
        self.assertEqual(0, res.returncode, res)
        self.assertIn("8192 of its 8192 MiB", res.stdout + res.stderr)

        def fails(extra, *expected):
            for arguments in (["--check"], []):
                cfg = self.write_config(self.default_config(extra), "check.conf")
                res = self.run_daemon(*arguments, "--config", cfg, program=self.program)
                self.assertEqual(1, res.returncode, res)
                for text in expected:
                    self.assertIn(text, res.stderr)
                self.assertEqual([], self.workers())
                self.assertFalse(os.path.exists(self.socket_path))

        fails("vram-mib: 8193\n", "'vram-mib' is 8193", "mock:0", "only has 8192")
        fails("vram-mib: 8\nvram-per-context-mib: 9\n", "'vram-per-context-mib' is 9", "only have 8")
        self.set_mode("exits")
        fails("", "Can not use mock:0 for 'gpu0'")
        os.remove(self.worker)
        fails("", "no program for workers")

    def test_refuses_more_than_its_open_files(self):
        def few():
            resource.setrlimit(resource.RLIMIT_NOFILE, (200, 200))

        for contexts, expected in ((24, 0), (25, 1)):  # 96 + 8 + 4 * 24 is 200
            with self.subTest(contexts=contexts):
                text = self.default_config(f"max-clients: 8\nmax-contexts: {contexts}\n")
                if expected == 0:
                    self.stop(self.start_daemon(text, program=self.program, preexec_fn=few))
                    continue
                cfg = self.write_config(text)
                res = subprocess.run([self.program, "--config", cfg], capture_output=True, text=True, timeout=DEADLINE,
                                     check=False, preexec_fn=few, **as_user())
                self.assertEqual(expected, res.returncode, res)
                self.assertIn("max-contexts", res.stderr)

    def test_context_from_clone_to_destroy(self):
        daemon = self.start("vram-mib: 64\nmax-contexts: 3\nmax-buffers-per-context: 2\nkernel-timeout-ms: 2500\n")
        before = self.descriptors(daemon)
        with self.share() as client:
            self.assertEqual("9p-gpu 1\n", client.read_text("version"))
            info = client.read_text("info").splitlines()
            for line in ("backend: mock", f"vram-total-bytes: {8192 << 20}", f"vram-limit-bytes: {64 << 20}",
                         "max-contexts: 3", "kernel-timeout-ms: 2500"):
                self.assertIn(line, info)

            number = self.clone(client)
            self.assertEqual("1", number)
            self.assertEqual([number], self.list_of(client, "ctx"))
            client.open(2, "ctx", number, "ctl", flags=os.O_RDWR)

            self.assertEqual("ok 1\n", client.command(2, "alloc 1048576\n"))
            self.assertEqual("ok 2\n", client.command(2, "alloc 16"))
            self.assertEqual("error ENOSPC", client.command(2, "alloc 16")[:12])  # A third buffer
            self.assertEqual("ok\n", client.command(2, "free 2"))
            self.assertEqual("error ENOMEM", client.command(2, f"alloc {64 << 20}")[:12])
            self.assertEqual("error EINVAL", client.command(2, "alloc many")[:12])
            status = client.read_text("ctx", number, "status").splitlines()
            for line in ("state: active", "buffers: 1", "vram-allocated-bytes: 1048576"):
                self.assertIn(line, status)

            # Another client of the same user, and the other lease, keep nothing once it is destroyed
            with self.share() as other:
                self.assertEqual([number], self.list_of(other, "ctx"))
                other.open(1, "ctx", number, "ctl", flags=os.O_RDWR)
                self.assertEqual("ok\n", other.command(1, "destroy"))
                self.assertEqual("error ECANCELED", client.command(2, "alloc 16")[:15])
                self.assertEqual([], self.list_of(client, "ctx"))
            self.becomes([], lambda: self.children(daemon), "workers")
        self.becomes(before, lambda: self.descriptors(daemon), "descriptors")
        self.stop(daemon)

    def test_lease_outlives_clone_but_not_the_client(self):
        daemon = self.start("max-contexts: 1\n")
        with self.share() as watcher:
            with self.share() as client:
                number = self.clone(client)
                client.open(2, "ctx", number, "ctl", flags=os.O_RDWR)
                client.clunk(1)
                self.assertEqual("ok 1\n", client.command(2, "alloc 16"))
                with self.assertRaises(RemoteError) as refused:
                    self.clone(watcher)
                self.assertEqual(errno.ENOSPC, refused.exception.code)
                watcher.clunk(1)
            self.becomes([], lambda: self.list_of(watcher, "ctx"), "contexts")
            self.becomes([], lambda: self.children(daemon), "workers")
            self.assertEqual("2", self.clone(watcher))
        self.stop(daemon)

    def test_shares_are_separate(self):
        daemon = self.start("share: gpu1 mock:1\nmax-contexts: 1\n")
        with self.share() as first, self.share("gpu1") as second:
            self.assertEqual(self.clone(first), "1")
            self.assertEqual(self.clone(second), "1")
            self.assertEqual(2, len(self.workers()))
            first.clunk(1)
            self.becomes(1, lambda: len(self.workers()), "workers")
            second.open(2, "ctx", "1", "ctl", flags=os.O_RDWR)
            self.assertEqual("ok 1\n", second.command(2, "alloc 16"))
        self.stop(daemon)

    def test_start_that_takes_long_delays_nobody(self):
        daemon = self.start()
        before = self.descriptors(daemon)
        self.set_mode("silent")
        with self.share() as client, self.share() as other:
            client.open(1, "clone", flags=os.O_RDWR)
            waiting = client.send_frame(TREAD, struct.pack("<IQI", 1, 0, 100))

            # The same session, more often than there are threads, and another one
            for _ in range(5):
                self.assertEqual("9p-gpu 1\n", client.read_text("version"))
                self.assertIn("state: starting", client.read_text("ctx", "1", "status"))
                self.assertEqual(["1"], self.list_of(other, "ctx"))

            # A program that is interrupted: its request ends, and then only the lease is left
            flush = client.send_frame(TFLUSH, struct.pack("<H", waiting))
            answers = []
            while not answers or answers[-1][1] != flush:
                answers.append(client.recv_frame())
            self.assertEqual(TFLUSH + 1, answers[-1][0])
            for reply, tag, payload in answers[:-1]:
                self.assertEqual((RLERROR, waiting, struct.pack("<I", errno.EINTR)), (reply, tag, payload))
            self.assertEqual(["1"], self.list_of(other, "ctx"))
            client.clunk(1)
            self.assertEqual([], self.list_of(other, "ctx"))
        self.becomes([], lambda: self.children(daemon), "workers")
        self.becomes(before, lambda: self.descriptors(daemon), "descriptors")
        self.stop(daemon)

    def test_worker_that_ends_at_once(self):
        daemon = self.start()
        self.set_mode("exits")
        with self.share() as client:
            client.open(1, "clone", flags=os.O_RDWR)
            with self.assertRaises(RemoteError) as failed:
                client.read(1)
            self.assertEqual(errno.EIO, failed.exception.code)
            self.assertIn("lost-reason: worker-exit", client.read_text("ctx", "1", "status"))
            self.set_mode("honest")
            self.assertEqual("2", self.clone(client, 2))
        self.stop(daemon)

    def leave_during_clone(self, moment):
        """Send all of a clone at once, and close the connection after some answers and a pause."""
        frames = [
            (TVERSION, struct.pack("<I", 65536) + Client.text("9P2000.L+ordered")),
            (TATTACH, struct.pack("<II", 0, NOFID) + Client.text(USER.pw_name) + Client.text("gpu0")
             + struct.pack("<I", USER.pw_uid)),
            (TWALK, struct.pack("<IIH", 0, 1, 1) + Client.text("clone")),
            (TLOPEN, struct.pack("<II", 1, os.O_RDWR)),
            (TREAD, struct.pack("<IQI", 1, 0, 100)),
        ]
        connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        connection.connect(self.socket_path)
        with Client(connection) as client:
            client.call(*frames[0])
            for kind, body in frames[1:]:
                client.send_frame(kind, body)
            replies = moment.randrange(len(frames))
            for _ in range(replies):
                reply, _, payload = client.recv_frame()
                if reply == RLERROR:  # All places are taken, which is tested elsewhere
                    self.assertEqual(errno.ENOSPC, struct.unpack("<I", payload)[0])
                    return "full"
            time.sleep(moment.choice([0, 0, moment.uniform(0, 0.004)]))
            return replies

    def test_clients_that_leave_at_any_moment_of_clone(self):
        contexts = 8
        daemon = self.start(f"max-contexts: {contexts}\n")
        before = self.descriptors(daemon)
        left = []
        failures = []

        def leave(seed):
            moment = random.Random(seed)
            try:
                for _ in range(60):
                    left.append(self.leave_during_clone(moment))
            except Exception as error:  # pylint: disable=broad-except
                failures.append(error)

        threads = [threading.Thread(target=leave, args=(seed,)) for seed in range(6)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        self.assertEqual([], failures)
        for replies in range(5):
            self.assertGreater(left.count(replies), 5, "too few left at this moment")

        self.becomes([], lambda: self.children(daemon), "workers")
        self.becomes(before, lambda: self.descriptors(daemon), "descriptors")
        with self.share() as client:
            self.assertEqual([], self.list_of(client, "ctx"))
            numbers = [int(self.clone(client, fid)) for fid in range(1, contexts + 1)]  # Each place is free
            self.assertGreater(numbers[0], 100)  # So the others did make contexts
            self.assertEqual(contexts, len(self.workers()))
        self.stop(daemon)

    def open_buffer(self, client, size, flags=os.O_RDWR):
        """A context with a buffer: fid 1 is its clone, 2 its ctl, and 3 the buffer. @return Its number."""
        number = self.clone(client)
        client.open(2, "ctx", number, "ctl", flags=os.O_RDWR)
        self.assertEqual("ok 1\n", client.command(2, f"alloc {size}"))
        client.open(3, "ctx", number, "mem", "1", flags=flags)
        return number

    def test_buffer_has_what_was_written(self):
        size = 20_000_001
        part = 1048576 - 24  # As much as fits into a message
        data = random.Random(1).randbytes(size)
        offsets = range(0, size, part)
        daemon = self.start("max-contexts: 1\n")
        before = self.descriptors(daemon)
        with self.share() as client, self.share() as other:
            number = self.open_buffer(client, size)
            self.assertEqual(["1"], self.list_of(client, "ctx", number, "mem"))
            shuffled = random.Random(2).sample(offsets, len(offsets))
            written = client.transfer(3, [(offset, data[offset:offset + part]) for offset in shuffled])
            self.assertEqual([min(part, size - offset) for offset in shuffled], written)
            self.assertTrue(data == b"".join(client.transfer(3, [(offset, part) for offset in offsets])))

            # Another client, sizes that libapsio treats in another way, and the end
            other.open(3, "ctx", number, "mem", "1")
            for count in (1, 4096, 131071, 131072, 131073, 1000000):
                for offset in (0, 77, size - count, size - 1, size, size + 5):
                    with self.subTest(count=count, offset=offset):
                        self.assertTrue(data[offset:offset + count] == other.read(3, offset, count))
            for offset, count, expected in ((size - 5, 6, errno.EFBIG), (size, 1, errno.EINVAL),
                                            (size - 200000, 200001, errno.EFBIG)):
                with self.assertRaises(RemoteError) as refused:
                    client.write(3, b"x" * count, offset)
                self.assertEqual(expected, refused.exception.code)
            client.fsync(3)
            self.assertTrue(data[-200000:] == other.read(3, size - 200000, 200000), "nothing of those was written")

            # Freed, destroyed, and closed, while it is open
            self.assertEqual("ok\n", client.command(2, "free 1"))
            for user in (client, other):
                with self.assertRaises(RemoteError) as refused:
                    user.read(3, 0, 10)
                self.assertEqual(errno.ENOENT, refused.exception.code)
            self.assertEqual("ok 2\n", client.command(2, "alloc 1000"))
            other.open(4, "ctx", number, "mem", "2")
            self.assertEqual(bytes(10), other.read(4, 990, 100))
            client.clunk(2)
            client.clunk(1)
            with self.assertRaises(RemoteError) as refused:
                other.read(4, 0, 10)
            self.assertEqual(errno.ECANCELED, refused.exception.code)
            self.becomes([], lambda: self.children(daemon), "workers")
            self.assertEqual("2", self.clone(client), "a buffer that is open takes no place")
        self.becomes([], lambda: self.children(daemon), "workers")
        self.becomes(before, lambda: self.descriptors(daemon), "descriptors")
        self.stop(daemon)

    def test_clients_that_leave_during_transfers(self):
        daemon = self.start("max-contexts: 4\nstaging-mib: 2\n")
        before = self.descriptors(daemon)
        part = 1000000
        for seed in range(40):
            moment = random.Random(seed)
            with self.share() as client:
                self.open_buffer(client, 8 * part)
                for i in range(moment.randrange(1, 9)):
                    if moment.random() < 0.5:
                        client.send_frame(TREAD, struct.pack("<IQI", 3, i * part, part))
                    else:
                        client.send_frame(TWRITE, struct.pack("<IQI", 3, i * part, part) + bytes(part))
                if moment.random() < 0.3:  # In the middle of a message
                    client.connection.sendall(struct.pack("<IBHIQI", 23 + part, TWRITE, 99, 3, 0, part) + bytes(5000))
                time.sleep(moment.uniform(0, 0.003))
        self.becomes([], lambda: self.children(daemon), "workers")
        self.becomes(before, lambda: self.descriptors(daemon), "descriptors")
        with self.share() as client:
            self.assertEqual([], self.list_of(client, "ctx"))
            self.open_buffer(client, 100)
            self.assertEqual(bytes(100), client.read(3))
        self.stop(daemon)

    def test_context_that_hangs_delays_no_other_client(self):
        daemon = self.start("staging-mib: 1\n", threads=9)  # So one waits for the worker, and the others for it
        with self.share() as client, self.share() as other:
            self.open_buffer(client, 100)
            hanging = self.workers()
            self.open_buffer(other, 2000000)
            os.kill(hanging[0], signal.SIGSTOP)
            for _ in range(8):  # As many as a session can have at work
                client.send_frame(TREAD, struct.pack("<IQI", 3, 0, 100))
            time.sleep(0.1)
            begin = time.monotonic()
            for _ in range(20):
                other.transfer(3, [(0, bytes(1000000)), (1000000, 1000000)])
            self.assertEqual("9p-gpu 1\n", other.read_text("version"))
            self.assertLess(time.monotonic() - begin, 5)
            answered, _, _ = select.select([client.connection], [], [], 0)
            self.assertEqual([], answered, "nothing hung")

            # Who sees that can end it, and then all get an answer
            other.open(5, "ctx", "1", "ctl", flags=os.O_RDWR)
            self.assertEqual("ok\n", other.command(5, "destroy"))
            for _ in range(8):
                reply, _, payload = client.recv_frame()
                self.assertEqual((RLERROR, struct.pack("<I", errno.ECANCELED)), (reply, payload))
        self.stop(daemon)

    def test_sigterm_during_transfers(self):
        for seed in range(6):
            with self.subTest(seed=seed):
                daemon = self.start()
                with self.share() as client, self.share() as other:
                    self.open_buffer(client, 8000000)
                    self.open_buffer(other, 8000000)
                    if seed % 2:
                        os.kill(self.workers()[0], signal.SIGSTOP)
                    for user in (client, other):
                        for i in range(6):
                            user.send_frame(TWRITE, struct.pack("<IQI", 3, i * 1000000, 1000000) + bytes(1000000))
                    time.sleep(random.Random(seed).uniform(0, 0.01))
                    self.stop(daemon)

    def test_sigterm_during_start_of_worker(self):
        daemon = self.start()
        self.set_mode("silent")
        with self.share() as client:
            client.open(1, "clone", flags=os.O_RDWR)
            client.send_frame(TREAD, struct.pack("<IQI", 1, 0, 100))
            self.becomes(1, lambda: len(self.workers()), "workers")
            self.stop(daemon)

    def test_sigterm_during_commands(self):
        daemon = self.start()
        clients = [self.share() for _ in range(3)]  # More than there are threads
        try:
            for client in clients:
                client.open(2, "ctx", self.clone(client), "ctl", flags=os.O_RDWR)
            stopped = self.workers()
            self.assertEqual(3, len(stopped))
            for pid in stopped:
                os.kill(pid, signal.SIGSTOP)
            for client in clients:
                client.send_frame(TWRITE, struct.pack("<IQI", 2, 0, 8) + b"alloc 16")
            time.sleep(0.1)
            answered, _, _ = select.select([client.connection for client in clients], [], [], 0)
            self.assertEqual([], answered, "the threads do not wait")
            self.stop(daemon)
        finally:
            for client in clients:
                client.connection.close()

    def test_sigterm_at_any_moment(self):
        for seed in range(12):
            with self.subTest(seed=seed):
                daemon = self.start("max-contexts: 64\n")
                ends = threading.Event()
                made = []

                def work(ends=ends, made=made):
                    try:
                        while not ends.is_set():
                            with self.share() as client:
                                client.open(2, "ctx", self.clone(client), "ctl", flags=os.O_RDWR)
                                client.command(2, "alloc 4096")
                                client.command(2, "free 1")
                                client.command(2, "destroy")
                                made.append(1)
                    except (OSError, EOFError, RemoteError):
                        pass  # It is stopping

                threads = [threading.Thread(target=work) for _ in range(4)]
                for thread in threads:
                    thread.start()
                self.becomes(True, lambda made=made: len(made) > 8, "contexts")
                time.sleep(random.Random(seed).uniform(0, 0.02))
                try:
                    self.assertTrue(all(thread.is_alive() for thread in threads), self._read_log(daemon))
                    self.stop(daemon)
                finally:
                    ends.set()
                    for thread in threads:
                        thread.join()


class QueueTest(WorkerTest):
    """Kernels: dispatch, and fsync that waits for them."""

    SLEEP = "dispatch 0 sleep_ms 1 --args u32:%d\n"

    def open_queue(self, client, flags=os.O_RDWR):
        """A context with its queue: fid 1 is its clone, 2 its ctl, 4 that of the queue, and 5 submit. @return Its number."""
        number = self.clone(client)
        client.open(2, "ctx", number, "ctl", flags=os.O_RDWR)
        client.open(4, "ctx", number, "queue", "0", "ctl", flags=flags)
        client.open(5, "ctx", number, "queue", "0", "submit", flags=os.O_WRONLY)
        return number

    def fails(self, expected, what, *arguments):
        with self.assertRaises(RemoteError) as refused:
            what(*arguments)
        self.assertEqual(expected, refused.exception.code)

    @staticmethod
    def answers(client, count):
        """The next ones, by their tags: 0 or an errno."""
        found = {}
        for _ in range(count):
            reply, tag, payload = client.recv_frame()
            found[tag] = struct.unpack("<I", payload)[0] if reply == RLERROR else 0
        return found

    @staticmethod
    def begin_fsync(client, fid=5):
        return client.send_frame(TFSYNC, struct.pack("<II", fid, 0))

    def test_runs_kernels(self):
        count = 300000
        daemon = self.start()
        with self.share() as client:
            number = self.open_queue(client)
            self.assertEqual(["ctl", "events", "fence", "submit"], self.list_of(client, "ctx", number, "queue", "0"))
            a = array.array("f", (i % 1000 for i in range(count)))
            b = array.array("f", (i % 7 for i in range(count)))
            for fid, data in ((11, a), (12, b), (13, None)):
                self.assertEqual(f"ok {fid - 10}\n", client.command(2, f"alloc {4 * count}"))
                client.open(fid, "ctx", number, "mem", str(fid - 10), flags=os.O_RDWR)
                if data:
                    client.transfer(fid, [(i, data.tobytes()[i:i + 400000]) for i in range(0, 4 * count, 400000)])
            self.assertEqual("ok 1\n", client.command(4, f"dispatch 0 vec_add {count} --args buf:1 buf:2 buf:3\n"))
            client.fsync(5)
            found = b"".join(client.transfer(13, [(i, 400000) for i in range(0, 4 * count, 400000)]))
            self.assertTrue(array.array("f", (x + y for x, y in zip(a, b))).tobytes() == found)
            self.fails(errno.EINVAL, client.write, 5, b"9PGQ")
            client.fsync(5)
        self.stop(daemon)

    @staticmethod
    def nap(number, ms, **options):
        return bytes(Batch(number, **options).bind(0, "sleep_ms").value(0, "I", ms).dispatch(1))

    def test_batches_sent_together(self):
        """All numbers at once, and the fsync with them. They run in their order, whatever that of their arrival was."""
        daemon = self.start()
        with self.share() as client:
            number = self.open_queue(client)
            self.assertEqual("ok 1\n", client.command(2, "alloc 4096"))
            client.open(3, "ctx", number, "mem", "1", flags=os.O_RDWR)
            client.open(6, "ctx", number, "queue", "0", "fence")
            ids = list(range(8))
            for turn in range(50):
                random.shuffle(ids)
                frames = []
                for i in ids:  # Each writes over what those before it have written
                    batch = bytes(Batch(8 * turn + i + 1).write(1, 4 * i, struct.pack("<I", turn * 100 + i) * (8 - i)))
                    frames.append((TWRITE, struct.pack("<IQI", 5, 0, len(batch)) + batch))
                results = client.send_batch([*frames, (TFSYNC, struct.pack("<II", 5, 0))])
                self.assertEqual([], [result for result in results.values() if isinstance(result, RemoteError)])
                self.assertEqual(struct.pack("<8I", *(turn * 100 + i for i in range(8))), client.read(3, 0, 32))
                self.assertEqual(f"{8 * turn + 8}\n", client.read(6).decode())

            # One of them is wrong, and the answers say which. Those before it have run
            first = 401
            frames = [bytes(Batch(first + i).fill(2 if i == 2 else 1, 0, 4, struct.pack("<I", i))) for i in range(4)]
            results = client.send_batch([(TWRITE, struct.pack("<IQI", 5, 0, len(batch)) + batch) for batch in frames] +
                                        [(TFSYNC, struct.pack("<II", 5, 0))])
            codes = [getattr(result, "code", 0) for _, result in sorted(results.items())]
            self.assertEqual([0, 0, errno.ENOENT], codes[:3])
            self.assertIn(codes[3], (0, errno.ECANCELED), "before or after that one")
            self.assertEqual(errno.ENOENT, codes[4])
            self.assertEqual(1, struct.unpack("<I", client.read(3, 0, 4))[0])
            self.assertRegex(client.command(4, "reset"), "^ok 40[45]\n$")
        self.stop(daemon)

    def test_events(self):
        daemon = self.start()
        with self.share() as client:
            number = self.open_queue(client)
            client.open(6, "ctx", number, "queue", "0", "events")
            read = (TREAD, struct.pack("<IQI", 6, 0, 4096))
            reading = client.send_frame(*read)
            client.send_frame(*read)
            reply, tag, payload = client.recv_frame()
            self.assertEqual((RLERROR, errno.EBUSY), (reply, struct.unpack("<I", payload)[0]))
            self.assertNotEqual(reading, tag)
            self.assertEqual("9p-gpu 1\n", client.read_text("version"), "others do not wait")

            client.connection.settimeout(0.2)  # It waits for as long as nothing happens
            self.assertRaises(TimeoutError, client.connection.recv, 1)
            client.connection.settimeout(DEADLINE)
            client.send_frame(TWRITE, struct.pack("<IQI", 5, 0, len(self.nap(1, 1))) + self.nap(1, 1))
            replies = {tag: (reply, payload) for reply, tag, payload in (client.recv_frame(), client.recv_frame())}
            reply, payload = replies[reading]
            self.assertEqual(TREAD + 1, reply)
            (event,) = events_of(payload[4:])
            self.assertEqual((1, WHOLE_BATCH, 0), event[:3])
            self.assertGreaterEqual(event.end_ns - event.start_ns, 1_000_000)

            # Given up, and then again
            reading = client.send_frame(*read)
            flush = client.send_frame(TFLUSH, struct.pack("<H", reading))
            self.assertEqual({reading: errno.EINTR, flush: 0}, self.answers(client, 2))
            client.write(5, self.nap(2, 1, profile=True))
            done = []
            while not done or done[-1].command != WHOLE_BATCH:
                done += events_of(client.read(6))
            self.assertEqual([(2, 2, 0), (2, WHOLE_BATCH, 0)], [event[:3] for event in done])

            reading = client.send_frame(*read)
            cancel = client.send_frame(TWRITE, struct.pack("<IQI", 4, 0, 6) + b"cancel")
            self.assertEqual({reading: errno.ECANCELED, cancel: 0}, self.answers(client, 2))
            reading = client.send_frame(*read)
            client.send_frame(TWRITE, struct.pack("<IQI", 2, 0, 7) + b"destroy")
            found = {tag: payload for _, tag, payload in (client.recv_frame(), client.recv_frame())}
            self.assertEqual(struct.pack("<I", 0), found[reading], "the end of the file")
        self.stop(daemon)

    def test_news_of_fences(self):
        """9P2000.L+changes: one request waits for the fences of many queues."""
        daemon = self.start("max-queues-per-context: 3\n")
        watch = 1 << 63
        with self.connect(dialect="9P2000.L+ordered+changes") as client:
            client.attach("gpu0")
            number = self.open_queue(client)
            client.command(2, "queue")
            client.open(6, "ctx", number, "queue", "1", "submit", flags=os.O_WRONLY)
            client.walk(0, 30, "/changes")
            qids = {}
            for queue, fid in ((0, 31), (1, 32)):
                client.walk(0, fid, "ctx", number, "queue", str(queue), "fence")
                reply = client.call(TGETATTR, struct.pack("<IQ", fid, watch | 0x7FF))
                self.assertTrue(struct.unpack_from("<Q", reply)[0] & watch, "it is watched")
                qids[reply[8 + 5:8 + 13]] = queue
            client.walk(0, 33, "stats")
            reply = client.call(TGETATTR, struct.pack("<IQ", 33, watch | 0x7FF))
            self.assertFalse(struct.unpack_from("<Q", reply)[0] & watch, "nobody would notice that this changes")

            news = (TREAD, struct.pack("<IQI", 30, 0, 4096))
            reading = client.send_frame(*news)
            self.assertEqual("9p-gpu 1\n", client.read_text("version"), "others do not wait")
            for queue, fid in ((1, 6), (0, 5), (1, 6)):
                done = int(client.read_text("ctx", number, "queue", str(queue), "fence"))
                batch = self.nap(done + 1, 20)
                sent = client.send_frame(TWRITE, struct.pack("<IQI", fid, 0, len(batch)) + batch)
                reply, tag, _ = client.recv_frame()
                self.assertEqual((TWRITE + 1, sent), (reply, tag))
                reply, tag, payload = client.recv_frame()
                self.assertEqual((TREAD + 1, reading), (reply, tag))
                kind, path, length = struct.unpack_from("<B5x8sH", payload, 4)
                self.assertEqual((4 + 16, 1, queue, 0), (len(payload), kind, qids[path], length))
                reading = client.send_frame(*news)
                self.assertEqual(f"{done + 1}\n", client.read_text("ctx", number, "queue", str(queue), "fence"))
        self.stop(daemon)

    def test_statistics(self):
        daemon = self.start("kernel-timeout-ms: 400\n")

        def stats(client):
            return dict(line.split(": ") for line in client.read_text("stats").splitlines())

        with self.share() as client, self.share() as other:
            number = self.open_queue(client)
            self.assertEqual("ok 1\n", client.command(2, "alloc 4096"))
            client.open(3, "ctx", number, "mem", "1", flags=os.O_RDWR)
            client.write(3, bytes(1000))
            client.read(3, 0, 50)
            client.write(5, self.nap(1, 0))
            client.fsync(5)
            expected = {"active-contexts": "1", "vram-allocated-bytes": "4096", "buffers-live": "1",
                        "programs-live": "0", "queues-live": "1", "dispatches-total": "1", "bytes-htod-total": "1000",
                        "bytes-dtoh-total": "50", "timeouts-total": "0", "contexts-lost-total": "0", "workers-stuck": "0"}
            self.assertEqual(expected, {name: value for name, value in stats(other).items() if name != "vram-limit-bytes"})
            client.command(4, "dispatch 0 hang 1\n")
            self.fails(errno.EIO, client.fsync, 5)
            self.becomes("0", lambda: stats(other)["vram-allocated-bytes"], "memory of a context that was lost")
            self.assertEqual(("0", "1", "1"), tuple(stats(other)[name] for name in (
                "active-contexts", "timeouts-total", "contexts-lost-total")))
        self.stop(daemon)

    def test_several_queues(self):
        daemon = self.start("max-queues-per-context: 2\n")
        with self.share() as client:
            number = self.open_queue(client)
            self.assertEqual("ok 1\n", client.command(2, "queue"))
            self.assertEqual("error ENOSPC max-queues-per-context\n", client.command(2, "queue"))
            self.assertEqual(["0", "1"], self.list_of(client, "ctx", number, "queue"))
            client.open(6, "ctx", number, "queue", "1", "submit", flags=os.O_WRONLY)
            client.write(6, self.nap(2, 1))  # It waits for the first one, and the other queue does not
            self.fails(errno.EINVAL, client.fsync, 6)
            client.write(5, self.nap(1, 1))
            client.fsync(5)
            self.assertEqual("error EBUSY it has batches that are not done\n", client.command(2, "free-queue 1"))
            client.write(6, self.nap(1, 1))
            client.fsync(6)
            self.assertEqual("ok\n", client.command(2, "free-queue 1"))
            self.assertEqual(["0"], self.list_of(client, "ctx", number, "queue"))
            self.fails(errno.ENOENT, client.fsync, 6)
        self.stop(daemon)

    def test_programs(self):
        daemon = self.start("build-timeout-ms: 1000\nmax-programs-per-context: 2\n")
        with self.share() as client, self.share() as other:
            number = self.open_queue(client)
            self.assertEqual("ok 1\n", client.command(2, "prog"))
            self.assertEqual("ok 2\n", client.command(2, "prog"))
            self.assertEqual("error ENOSPC max-programs-per-context\n", client.command(2, "prog"))
            self.assertEqual(["build", "kernels", "log", "source"], self.list_of(client, "ctx", number, "prog", "1"))
            client.open(6, "ctx", number, "prog", "1", "source", flags=os.O_WRONLY | os.O_TRUNC)
            client.write(6, b"kernel void fill(global uint* to, uint value) { to[get_global_id(0)] = value; }")
            client.open(7, "ctx", number, "prog", "1", "build", flags=os.O_RDWR)
            self.assertEqual("state: unbuilt\n", client.read(7).decode("utf-8"))

            # Others do not wait for the compiler
            text = b"format=opencl-c options=-mock-sleep\n"
            tag = client.send_frame(TWRITE, struct.pack("<IQI", 7, 0, len(text)) + text)
            begin = time.monotonic()
            self.becomes("state: building\n", lambda: other.read_text("ctx", number, "prog", "1", "build"), "state")
            self.open_queue(other)
            self.assertLess(time.monotonic() - begin, 0.4)
            self.assertEqual((TWRITE + 1, tag), client.recv_frame()[:2])
            self.assertEqual("ok\n", client.read(7).decode("utf-8"))
            self.assertEqual("kernel fill: 2 arguments\n", client.read_text("ctx", number, "prog", "1", "log"))
            self.assertEqual("ok 1\n", client.command(2, "alloc 4"))
            self.assertEqual("ok 1\n", client.command(4, "dispatch 1 fill 1 --args buf:1 u32:7\n"))
            client.fsync(5)
            client.open(9, "ctx", number, "mem", "1", flags=os.O_RDONLY)
            self.assertEqual(struct.pack("<I", 7), client.read(9))

            begin = time.monotonic()
            self.assertEqual("error EIO build-timeout\n", client.command(7, "format=opencl-c options=-mock-hang\n"))
            self.assertGreaterEqual(time.monotonic() - begin, 1)
            self.assertIn("lost-reason: build-timeout\n", client.read_text("ctx", number, "status"))
            self.fails(errno.EIO, client.fsync, 5)
        self.stop(daemon)

    def test_sigterm_during_a_build(self):
        daemon = self.start()
        with self.share() as client:
            number = self.open_queue(client)
            client.command(2, "prog")
            client.open(7, "ctx", number, "prog", "1", "build", flags=os.O_RDWR)
            text = b"format=opencl-c options=-mock-hang"
            client.send_frame(TWRITE, struct.pack("<IQI", 7, 0, len(text)) + text)
            time.sleep(0.05)
            self.assertEqual("state: building\n", client.read_text("ctx", number, "prog", "1", "build"))
            self.stop(daemon)

    def test_dispatch_and_fsync_sent_together(self):
        daemon = self.start()
        with self.share() as client:
            number = self.open_queue(client)
            client.command(2, "alloc 4")
            client.open(3, "ctx", number, "mem", "1", flags=os.O_RDWR)
            fsync = (TFSYNC, struct.pack("<II", 5, 0))
            for i in range(200):
                for text, least in ((self.SLEEP % 3, 0.003), (f"dispatch 0 fill 1 --args buf:1 u32:{i}\n", 0)):
                    begin = time.monotonic()
                    results = client.send_batch([(TWRITE, struct.pack("<IQI", 4, 0, len(text)) + text.encode()), fsync])
                    self.assertGreaterEqual(time.monotonic() - begin, least, "fsync did not wait for what came with it")
                    self.assertEqual([], [result for result in results.values() if isinstance(result, RemoteError)])
                self.assertEqual(i, struct.unpack("<I", client.read(3, 0, 4))[0])

            # Both answers have to be looked at: what was refused is not waited for
            client.open(6, "ctx", number, "queue", "0", "ctl", flags=os.O_WRONLY)
            bad = b"dispatch 0 nothing 1\n"
            results = client.send_batch([(TWRITE, struct.pack("<IQI", 6, 0, len(bad)) + bad),
                                         fsync])
            self.assertEqual([errno.ENOENT] * 2, [getattr(result, "code", 0) for result in results.values()])
            self.assertEqual("error ECANCELED the queue is broken, and needs a reset\n", client.command(4, self.SLEEP % 0))
            self.assertIn("last-error: ENOENT there is no such kernel\n", client.read_text("ctx", number, "status"))
            self.assertEqual("ok 401\n", client.command(4, "reset"))
            client.fsync(5)
        self.stop(daemon)

    def test_fsync_before_during_and_after(self):
        daemon = self.start()
        with self.share() as client:
            self.open_queue(client)
            client.fsync(5)
            begin = time.monotonic()
            self.assertEqual("ok 1\n", client.command(4, self.SLEEP % 300))
            first = self.begin_fsync(client)
            time.sleep(0.05)
            second = self.begin_fsync(client, 4)
            self.assertEqual("9p-gpu 1\n", client.read_text("version"))
            self.assertLess(time.monotonic() - begin, 0.25, "something has waited for the kernel")
            self.assertEqual({first: 0, second: 0}, self.answers(client, 2))
            self.assertGreaterEqual(time.monotonic() - begin, 0.3)
            begin = time.monotonic()
            client.fsync(5)
            self.assertLess(time.monotonic() - begin, 0.1)
        self.stop(daemon)

    def test_fsync_that_is_given_up(self):
        daemon = self.start()
        with self.share() as client:
            self.open_queue(client)
            client.command(4, self.SLEEP % 300)
            given_up = self.begin_fsync(client)
            stays = self.begin_fsync(client)
            time.sleep(0.05)
            begin = time.monotonic()
            flush = client.send_frame(TFLUSH, struct.pack("<H", given_up))
            found = {}
            while flush not in found:
                found.update(self.answers(client, 1))
            self.assertLess(time.monotonic() - begin, 0.2)
            self.assertIn(found, ({flush: 0}, {flush: 0, given_up: errno.EINTR}))
            self.assertEqual({stays: 0}, self.answers(client, 1))
            self.assertEqual("ok 2\n", client.command(4, self.SLEEP % 0), "the work has gone on")
            client.fsync(5)
        self.stop(daemon)

    def test_many_that_wait_take_no_thread(self):
        daemon = self.start(threads=2)
        before = self.descriptors(daemon)
        with self.share() as client, self.share() as other:
            self.open_queue(client)
            number = self.open_queue(other)
            other.command(2, "alloc 1000000")
            other.open(3, "ctx", number, "mem", "1", flags=os.O_RDWR)
            client.command(4, self.SLEEP % 1000)
            begin = time.monotonic()
            waiting = [self.begin_fsync(client) for _ in range(64)]
            one_more = self.begin_fsync(client)
            self.assertEqual({one_more: errno.EBUSY}, self.answers(client, 1))
            for i in range(20):
                other.write(3, bytes([i]) * 1000000)
                other.command(4, f"dispatch 0 fill 1 --args buf:1 u32:{i}\n")
                other.fsync(5)
                self.assertEqual(struct.pack("<I", i) + bytes([i]), other.read(3, 0, 5))
            self.assertEqual("9p-gpu 1\n", client.read_text("version"))
            self.assertLess(time.monotonic() - begin, 0.9)
            self.assertEqual(dict.fromkeys(waiting, 0), self.answers(client, 64))
            self.assertGreaterEqual(time.monotonic() - begin, 0.9)
            client.fsync(5)
        self.becomes([], lambda: self.children(daemon), "workers")
        self.becomes(before, lambda: self.descriptors(daemon), "descriptors")
        self.stop(daemon)

    def test_context_that_ends_during_fsync(self):
        daemon = self.start()
        for how, expected in (("destroy", errno.ECANCELED), ("close", errno.ECANCELED), ("crash", errno.EIO),
                              ("kill", errno.EIO)):
            with self.subTest(how=how), self.share() as client, self.share() as other:
                number = self.open_queue(client)
                client.open(6, "ctx", number, "queue", "0", "ctl", flags=os.O_WRONLY)
                other.open(5, "ctx", number, "queue", "0", "submit", flags=os.O_WRONLY)
                client.command(4, self.SLEEP % 100)
                client.command(4, "dispatch 0 crash 1\n" if how == "crash" else "dispatch 0 hang 1\n")
                waiting = [(user, self.begin_fsync(user)) for user in (client, other)]
                self.assertEqual("state: active\n", client.read_text("ctx", number, "status").splitlines(True)[1])
                if how == "destroy":  # By a third one, as answers to the others can come before its own
                    with self.share() as third:
                        third.open(2, "ctx", number, "ctl", flags=os.O_RDWR)
                        self.assertEqual("ok\n", third.command(2, "destroy"))
                elif how == "close":
                    client.clunk(2)
                    client.clunk(1)
                elif how == "kill":
                    os.kill(self.workers()[0], signal.SIGKILL)
                for user, tag in waiting:
                    self.assertEqual({tag: expected}, self.answers(user, 1))
                self.fails(expected, client.fsync, 5)
                self.fails(expected, client.write, 6, b"reset")
                reply = client.command(4, self.SLEEP % 0)
                self.assertTrue(reply.startswith(f"error {errno.errorcode[expected]} "), reply)
            self.becomes([], lambda: self.children(daemon), "workers")
        self.stop(daemon)

    def test_time_limits(self):
        """That of a kernel, and the longer one of a request. The second takes 10 s, so much else is done meanwhile."""
        daemon = self.start("kernel-timeout-ms: 400\n", threads=4)
        with self.share() as client, self.share() as silent, self.share() as held:
            # Two whose workers do not answer. One goes on later than a kernel might
            self.open_queue(silent)
            stuck = self.workers()
            self.open_queue(held)
            paused = [pid for pid in self.workers() if pid not in stuck]
            for pid in stuck + paused:
                os.kill(pid, signal.SIGSTOP)
            stopped = time.monotonic()
            for user in (silent, held):
                user.send_frame(TWRITE, struct.pack("<IQI", 2, 0, 9) + b"alloc 100")

            number = self.open_queue(client)
            for _ in range(4):  # Each has the time for itself
                client.command(4, self.SLEEP % 200)
            client.fsync(5)
            begin = time.monotonic()
            client.command(4, "dispatch 0 hang 1\n")
            client.command(4, self.SLEEP % 0)
            self.fails(errno.EIO, client.fsync, 5)
            elapsed = time.monotonic() - begin
            self.assertGreaterEqual(elapsed, 0.4)
            self.assertLess(elapsed, 1.5)
            self.assertIn("lost-reason: kernel-timeout", client.read_text("ctx", number, "status"))

            self.assertGreater(time.monotonic() - stopped, 1)
            os.kill(paused[0], signal.SIGCONT)
            self.assertEqual(TWRITE + 1, held.recv_frame()[0])
            self.assertEqual("ok 1\n", held.read(2).decode("utf-8"), "a request has more time than a kernel")

            silent.connection.settimeout(2 * DEADLINE)
            self.assertEqual(TWRITE + 1, silent.recv_frame()[0])
            elapsed = time.monotonic() - stopped
            self.assertEqual("error EIO worker-timeout\n", silent.read(2).decode("utf-8"))
            self.assertGreaterEqual(elapsed, 10.4)
            self.assertLess(elapsed, 12)
        self.stop(daemon)

    def test_clients_that_leave_while_they_wait(self):
        daemon = self.start("max-contexts: 4\n")
        before = self.descriptors(daemon)
        for seed in range(60):
            moment = random.Random(seed)
            with self.share() as client:
                self.open_queue(client)
                for i in range(moment.randrange(1, 7)):
                    text = (self.SLEEP % moment.choice([0, 1, 1000])).encode()
                    client.send_frame(TWRITE, struct.pack("<IQI", 4, 0, len(text)) + text)
                    self.begin_fsync(client, moment.choice([4, 5]))
                    if moment.random() < 0.1:
                        client.send_frame(TCLUNK, struct.pack("<I", 1))
                time.sleep(moment.uniform(0, 0.004))
        self.becomes([], lambda: self.children(daemon), "workers")
        self.becomes(before, lambda: self.descriptors(daemon), "descriptors")
        with self.share() as client:
            self.assertEqual([], self.list_of(client, "ctx"))
            self.open_queue(client)
            client.command(4, self.SLEEP % 0)
            client.fsync(5)
        self.stop(daemon)

    def can_take_all(self, client):
        """Two contexts, and 8 MiB."""
        opened = []
        try:
            for fid in (1, 2):
                opened.append(fid)  # Also if it is refused: then only its walk has worked
                client.open(fid, "clone", flags=os.O_RDWR)
            number = client.read(2).decode("utf-8").strip()
            opened.append(3)
            client.open(3, "ctx", number, "ctl", flags=os.O_RDWR)
            return client.command(3, f"alloc {8 << 20}") == "ok 1\n"
        except RemoteError as error:
            self.assertEqual(errno.ENOSPC, error.code)
            return False
        finally:
            for fid in opened:
                client.clunk(fid)

    def test_clients_that_leave_during_a_hang(self):
        """All that they had can be used again at once, and not only once the kernel has had its time."""
        daemon = self.start("max-contexts: 2\nvram-mib: 8\nkernel-timeout-ms: 60000\n")
        for seed in range(10):
            users = [self.share() for _ in range(2)]
            try:
                for user in users:
                    self.open_queue(user)
                    self.assertEqual("ok 1\n", user.command(2, f"alloc {4 << 20}"))
                    user.command(4, "dispatch 0 hang 1\n")
                    self.begin_fsync(user)
                time.sleep(random.Random(seed).uniform(0, 0.005))
                with self.share() as client:
                    self.fails(errno.ENOSPC, client.open, 1, "clone")
            finally:
                for user in users:
                    user.connection.close()
            begin = time.monotonic()
            with self.share() as client:
                self.becomes(True, lambda client=client: self.can_take_all(client), "all places and memory are free")
                self.assertLess(time.monotonic() - begin, 5)
            self.becomes([], lambda: self.children(daemon), "workers")
        self.stop(daemon)

    def test_sigterm_during_crash(self):
        for seed in range(20):
            with self.subTest(seed=seed):
                daemon = self.start()
                clients = [self.share() for _ in range(3)]
                try:
                    for client in clients:
                        self.open_queue(client)
                    text = b"dispatch 0 crash 1\n"
                    for client in clients:
                        client.send_frame(TWRITE, struct.pack("<IQI", 4, 0, len(text)) + text)
                        self.begin_fsync(client)
                    time.sleep(random.Random(seed).uniform(0, 0.004))
                    self.stop(daemon)
                finally:
                    for client in clients:
                        client.connection.close()

    def test_sigterm_while_they_wait(self):
        for what in ("dispatch 0 hang 1\n", self.SLEEP % 100, self.SLEEP % 1):
            with self.subTest(what=what):
                daemon = self.start()
                clients = [self.share() for _ in range(3)]
                try:
                    for client in clients:
                        self.open_queue(client)
                        for _ in range(5):
                            client.command(4, what)
                        for _ in range(10):
                            self.begin_fsync(client)
                    time.sleep(0.01)
                    self.stop(daemon)
                finally:
                    for client in clients:
                        client.connection.close()


class TlsTest(DaemonTest):
    """Over the network, with certificates."""

    @classmethod
    def setUpClass(cls):
        cls.directory_of_keys = tempfile.mkdtemp(prefix="9p-gpud-keys-")
        cls.addClassCleanup(shutil.rmtree, cls.directory_of_keys)
        os.chmod(cls.directory_of_keys, 0o755)
        cls.keys = Certificates(cls.directory_of_keys, USER.pw_name)
        for name in os.listdir(cls.directory_of_keys):
            if IS_ROOT:
                os.chown(cls.keys[name], USER.pw_uid, USER.pw_gid)

    def tls_config(self, extra="", listen="127.0.0.1", **changes):
        with socket.create_server((listen.strip("[]"), 0),
                                  family=socket.AF_INET6 if ":" in listen else socket.AF_INET) as probe:
            self.port = probe.getsockname()[1]
        files = {"tls-certificate": self.keys["server.crt"], "tls-key": self.keys["server.key"],
                 "tls-user-ca": self.keys["users.crt"], "tls-user-domain": "example.org"}
        files.update({name.replace("_", "-"): value for name, value in changes.items()})
        # The socket comes last, as it is what start_daemon waits for
        return (f"listen: tls:{listen}:{self.port}\nlisten: unix:{self.socket_path}\nshare: gpu0 mock:0\n"
                "auth: local, certificate\n"
                + "".join(f"{name}: {value}\n" for name, value in files.items() if value) + extra)

    def connect_tls(self, certificate="user", address="127.0.0.1", dialect="9P2000.L+ordered"):
        context = ssl.create_default_context(cafile=self.keys["servers.crt"])
        if certificate:
            context.load_cert_chain(self.keys[f"{certificate}.crt"], self.keys[f"{certificate}.key"])
        plain = socket.create_connection((address, self.port), DEADLINE)
        try:
            client = Client(context.wrap_socket(plain, server_hostname=address))
        except OSError:
            plain.close()
            raise
        try:
            client.version(dialect=dialect)
        except (OSError, EOFError):
            client.connection.close()
            raise
        return client

    def assertDenied(self, certificate="user", tree="gpu0", user=USER.pw_name, uid=NOFID):
        with self.assertRaises((OSError, EOFError, RemoteError)):
            with self.connect_tls(certificate) as client:
                client.attach(tree, user, uid)

    def wait_for_log(self, daemon, text, count=1):
        end = time.monotonic() + DEADLINE
        while self._read_log(daemon).count(text) < count:
            self.assertLess(time.monotonic(), end, f"No '{text}' in: {self._read_log(daemon)}")
            time.sleep(0.01)

    def stop(self, daemon):
        daemon.send_signal(signal.SIGTERM)
        self.assertEqual(0, daemon.wait(DEADLINE), self._read_log(daemon))

    def assertRefused(self, config, reason):
        """It neither passes a check nor starts."""
        path = self.write_config(config)
        for arguments in (["--check"], []):
            done = self.run_daemon(*arguments, "--config", path)
            self.assertEqual(1, done.returncode, done)
            self.assertIn(reason, done.stderr)

    def compute(self, client):
        """Build a kernel, run it, and compare the results."""
        client.attach("gpu0", uid=NOFID)
        client.open(1, "clone", flags=os.O_RDWR)
        number = client.read(1).decode().split()[0]
        path = ("ctx", number)
        deadline = time.monotonic() + DEADLINE
        while "state: active" not in client.read_text(*path, "status"):
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.01)
        client.open(2, *path, "ctl", flags=os.O_RDWR)
        self.assertEqual("ok 1\n", client.command(2, "prog"))
        client.open(3, *path, "prog", "1", "source", flags=os.O_WRONLY)
        client.write(3, b"kernel void vec_add(global float const* a, global float const* b, global float* c) {}")
        client.open(4, *path, "prog", "1", "build", flags=os.O_RDWR)
        self.assertEqual("ok\n", client.command(4, "format=opencl-c"))
        count = 1_000_000
        a = array.array("f", (random.randrange(1000) for _ in range(count)))
        b = array.array("f", (random.randrange(1000) for _ in range(count)))
        for i, data in ((1, a), (2, b), (3, None)):
            self.assertEqual(f"ok {i}\n", client.command(2, f"alloc {4 * count}"))
            client.open(10 + i, *path, "mem", str(i), flags=os.O_RDWR)
            if data:
                raw = data.tobytes()
                client.transfer(10 + i, [(at, raw[at:at + 800_000]) for at in range(0, 4 * count, 800_000)])
        client.open(5, *path, "queue", "0", "ctl", flags=os.O_RDWR)
        client.open(6, *path, "queue", "0", "submit", flags=os.O_WRONLY)
        self.assertEqual("ok 1\n", client.command(5, f"dispatch 1 vec_add {count} --args buf:1 buf:2 buf:3\n"))
        client.fsync(6)
        found = b"".join(client.transfer(13, [(at, 800_000) for at in range(0, 4 * count, 800_000)]))
        self.assertTrue(found == array.array("f", (x + y for x, y in zip(a, b))).tobytes(), "wrong results")
        return number

    def test_compute(self):
        """With and without the kernel's encryption, and with and without threads that send."""
        for listen, address, extra in (("127.0.0.1", "127.0.0.1", ""), ("[::1]", "::1", "tls-kernel: no\n"),
                                       ("127.0.0.1", "127.0.0.1", "send-threads: 0\n")):
            with self.subTest(listen=listen, extra=extra):
                daemon = self.start_daemon(self.tls_config(extra, listen))
                with self.connect_tls(address=address) as client:
                    self.compute(client)
                with self.connect() as client:  # Both kinds of endpoint at once
                    client.attach("gpu0")
                self.stop(daemon)

    def test_others_are_denied(self):
        daemon = self.start_daemon(self.tls_config())
        for certificate in ("guest", "stranger", "foreign", None):
            with self.subTest(certificate):
                self.assertDenied(certificate)
        self.assertDenied("guest", user="somebody-else")  # Its certificate is valid, but nobody else gets in
        self.assertDenied("other", user="nobody")
        self.assertDenied("other", user="nobody", tree="")
        self.assertDenied(user="root")
        plain = socket.create_connection(("127.0.0.1", self.port), DEADLINE)
        with Client(plain) as client:  # No encryption
            self.assertRaises((OSError, EOFError), client.version)
        with self.connect_tls() as client:
            client.attach("gpu0", uid=NOFID)
        self.stop(daemon)

    def test_pinned_key(self):
        key = subprocess.run(["openssl", "x509", "-in", self.keys["foreign.crt"], "-noout", "-pubkey"], check=True,
                             capture_output=True).stdout
        der = subprocess.run(["openssl", "pkey", "-pubin", "-outform", "DER"], input=key, check=True,
                             capture_output=True).stdout
        pins = self.write_config(f"{hashlib.sha256(der).hexdigest()} {USER.pw_name}\n", "pins")
        self.start_daemon(self.tls_config(tls_pinned_keys=pins, tls_user_ca=None, tls_user_domain=None))
        with self.connect_tls("foreign") as client:
            client.attach("gpu0", uid=NOFID)
        self.assertDenied()

    def test_files(self):
        key = os.path.join(self.directory, "server.key")
        shutil.copy(self.keys["server.key"], key)
        if IS_ROOT:
            os.chown(key, USER.pw_uid, -1)
        os.chmod(key, 0o604)
        self.assertRefused(self.tls_config(tls_key=key), "is accessible to everybody")
        os.chmod(key, 0o640)
        config = self.write_config(self.tls_config(tls_key=key))
        self.assertEqual(0, self.run_daemon("--check", "--config", config).returncode)
        missing = os.path.join(self.directory, "none")
        self.assertRefused(self.tls_config(tls_key=missing), "No such file")
        self.assertRefused(self.tls_config(tls_key=self.keys["user.key"]), "Can not listen")
        for setting in ("tls-certificate", "tls-user-ca", "tls-revoked", "tls-pinned-keys"):
            with self.subTest(setting):
                self.assertRefused(self.tls_config(**{setting: missing}), "Can not listen")

    def test_check_beside_a_running_daemon(self):
        config = self.tls_config()
        daemon = self.start_daemon(config)
        checked = self.run_daemon("--check", "--config", self.write_config(config, "same.conf"))
        self.assertEqual(0, checked.returncode, checked)
        self.stop(daemon)

    def test_reload(self):
        """A revoked client is closed at once, and its context ends."""
        revoked = os.path.join(self.directory, "revoked")
        self.keys.revocation_list(revoked)
        daemon = self.start_daemon(self.tls_config(tls_revoked=revoked))
        with self.connect() as local, self.connect_tls() as client:
            local.attach("gpu0")
            number = self.compute(client)
            self.keys.revocation_list(revoked, "guest")
            daemon.send_signal(signal.SIGHUP)
            self.wait_for_log(daemon, "Certificates were read again")
            self.assertIn("state: active\n", client.read_text("ctx", number, "status"))

            self.keys.revocation_list(revoked, "user")
            daemon.send_signal(signal.SIGHUP)
            self.wait_for_log(daemon, "Certificates were read again", 2)
            self.assertRaises((OSError, EOFError), client.walk, 2, 20)
            deadline = time.monotonic() + DEADLINE
            while local.list_dir_of("ctx"):
                self.assertLess(time.monotonic(), deadline, "The context is still there")
                time.sleep(0.01)
        self.assertDenied()

        with open(revoked, "w", encoding="ascii") as file:
            file.write("damaged")
        daemon.send_signal(signal.SIGHUP)
        self.wait_for_log(daemon, "Certificates were NOT read again")
        self.assertDenied()
        self.keys.revocation_list(revoked)
        daemon.send_signal(signal.SIGHUP)
        self.wait_for_log(daemon, "Certificates were read again", 3)
        self.connect_tls().connection.close()
        self.stop(daemon)

    def test_client_that_is_gone_frees_its_context(self):
        daemon = self.start_daemon(self.tls_config())
        with self.connect() as local:
            local.attach("gpu0")
            client = self.connect_tls()
            self.compute(client)
            self.assertEqual(1, len(local.list_dir_of("ctx")))
            client.connection.close()
            deadline = time.monotonic() + DEADLINE
            while local.list_dir_of("ctx"):
                self.assertLess(time.monotonic(), deadline, "The context is still there")
                time.sleep(0.01)
        self.stop(daemon)

    def test_no_contexts_without_memory(self):
        """No computer has as much memory left as is asked for here, so there always is too little."""
        daemon = self.start_daemon(self.default_config("reserve-mib: 1048576\n"))
        self.wait_for_log(daemon, "no new contexts for now")
        with self.connect() as client:
            client.attach("gpu0")
            self.assertEqual("9p-gpu 1\n", client.read_text("version"))
            with self.assertRaises(RemoteError) as caught:
                client.open(1, "clone", flags=os.O_RDWR)
            self.assertEqual(errno.ENOMEM, caught.exception.code)
        self.stop(daemon)

    def test_confinement(self):
        """Code in a worker reaches nothing of this user. Without confinement it would, or this test shows nothing."""
        secret = self.write_config("secret\n", "secret.key")
        for setting, expected in (("yes", "read: EACCES, write: EACCES, signal: EPERM, memory: EACCES, environment: EACCES, "
                                          "tcp: EACCES, own: possible"),
                                  ("no", "read: possible, write: possible, signal: possible, ")):
            with self.subTest(setting):
                before = set(os.listdir(self.directory))
                daemon = self.start_daemon(self.default_config(f"worker-confinement: {setting}\n"),
                                           env={**os.environ, "TMPDIR": self.directory, "HTTP_PROXY": "secret"})
                made = set(os.listdir(self.directory)) - before - {os.path.basename(self.socket_path)}
                self.assertEqual(1, len([name for name in made if name.startswith("9p-gpud-")]), made)
                with self.connect() as client:
                    client.attach("gpu0")
                    client.open(1, "clone", flags=os.O_RDWR)
                    number = client.read(1).decode().split()[0]
                    while "state: active" not in client.read_text("ctx", number, "status"):
                        time.sleep(0.01)
                    client.open(2, "ctx", number, "ctl", flags=os.O_RDWR)
                    self.assertEqual("ok 1\n", client.command(2, "prog"))
                    client.open(3, "ctx", number, "prog", "1", "source", flags=os.O_WRONLY)
                    client.write(3, b"kernel void hang() {}")
                    client.open(4, "ctx", number, "prog", "1", "build", flags=os.O_RDWR)
                    self.assertEqual("ok\n", client.command(4, f"format=opencl-c options=-mock-escape={secret}"))
                    log = client.read_text("ctx", number, "prog", "1", "log").replace("\n", ", ")
                self.assertTrue(log.startswith(expected), log)
                self.stop(daemon)
                self.assertFalse([name for name in os.listdir(self.directory) if name.startswith("9p-gpud-")])
                self.assertEqual(setting == "no", "not confined" in self._read_log(daemon))

    def test_tells_the_service_manager(self):
        path = os.path.join(self.directory, "notify")
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as notifications:
            notifications.bind(path)
            os.chmod(path, 0o666)
            notifications.settimeout(DEADLINE)
            daemon = self.start_daemon(self.default_config(), env={**os.environ, "NOTIFY_SOCKET": path})
            self.assertEqual(b"READY=1", notifications.recv(100))
            self.stop(daemon)
            self.assertEqual(b"STOPPING=1", notifications.recv(100))


if __name__ == "__main__":
    unittest.main()
