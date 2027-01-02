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

import errno
import os
import pwd
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest

DAEMON = os.path.abspath(os.environ["NINEP_GPUD"])
IS_ROOT = os.getuid() == 0
USER = (next(a for a in pwd.getpwall() if 1000 <= a.pw_uid < 60000) if IS_ROOT else pwd.getpwuid(os.getuid()))

NOFID = 0xFFFFFFFF
NOTAG = 0xFFFF
DEADLINE = 10

# 9P2000.L message types
RLERROR = 7
TLOPEN = 12
TREADDIR = 40
TFSYNC = 50
TVERSION = 100
TATTACH = 104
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
        data = bytearray()
        while len(data) < size:
            part = self.connection.recv(size - len(data))
            if not part:
                raise EOFError("connection closed")
            data.extend(part)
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


class DaemonTest(unittest.TestCase):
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

    def default_config(self, extra=""):
        return (
            f"listen: unix:{self.socket_path}\n"
            "share: gpu0 mock:0\n"
            "auth: local\n"
            "gpu-threads: 2\n"
            f"{extra}"
        )

    def run_daemon(self, *args):
        return subprocess.run([DAEMON, *args], capture_output=True, text=True, timeout=DEADLINE, check=False, **as_user())

    def start_daemon(self, config_text, name="9p-gpud.conf"):
        config_path = self.write_config(config_text, name)
        log_path = os.path.join(self.directory, f"log-{name}")
        log_file = open(log_path, "w+", encoding="utf-8")
        self.addCleanup(log_file.close)
        proc = subprocess.Popen([DAEMON, "--config", config_path], stdout=log_file, stderr=log_file, **as_user())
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
        conn.connect(self.socket_path)
        client = Client(conn)
        _, negotiated = client.version(dialect=dialect)
        self.assertEqual(dialect, negotiated)
        return client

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
            ("tls-listen", "listen: tls:[::]:5641\nshare: gpu0 mock:0\nauth: local\n", "line 1"),
            ("opencl-share", f"listen: unix:{self.socket_path}\nshare: gpu0 opencl:0\nauth: local\n", "line 2"),
            ("cert-auth", f"listen: unix:{self.socket_path}\nshare: gpu0 mock:0\nauth: certificate\n", "line 3"),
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

    def test_attach_and_list_empty_directory(self):
        cfg = self.default_config("share: gpu1 mock:1\n")
        daemon = self.start_daemon(cfg)

        with self.connect() as client:
            client.attach("gpu0")
            self.assertEqual([], client.list_dir())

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
            self.assertEqual([], c1.list_dir())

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


if __name__ == "__main__":
    unittest.main()
