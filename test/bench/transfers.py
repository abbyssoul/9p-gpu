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
"""Speed of buffers and of kernels that do nothing, over a Unix socket, with one connection of a 9P client in Python. That
takes a part of the time itself.

  NINEP_GPUD=path  the daemon to measure. Required.
"""

import os
import socket
import struct
import sys
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "../integration"))

import test_9p_gpud as gpud  # noqa: E402  pylint: disable=wrong-import-position

LARGEST = 1048576 - 24  # As much as fits into a message
TIME_OF_EACH = 0.4  # Seconds


class Transfers(gpud.DaemonTest):
    def measure(self, client, data, size, at_once, writes):
        """Copies nothing in Python, as that would be what it measures."""
        data = memoryview(data)
        connection = client.connection
        reply = memoryview(bytearray(size + 100))
        places = len(data) // size
        kind = gpud.TWRITE if writes else gpud.TREAD
        sent = done = 0
        begin = time.monotonic()
        while (elapsed := time.monotonic() - begin) < TIME_OF_EACH or done < sent:
            while elapsed < TIME_OF_EACH and sent - done < at_once:
                offset = sent % places * size
                length = 23 + (size if writes else 0)
                connection.sendall(struct.pack("<IBHIQI", length, kind, sent % 1000, 3, offset, size))
                if writes:
                    connection.sendall(data[offset:offset + size])
                sent += 1
            length = received = 7
            connection.recv_into(reply[:7], 7, socket.MSG_WAITALL)
            length, answer = struct.unpack_from("<IB", reply)
            self.assertEqual(kind + 1, answer)
            self.assertEqual(11 + (0 if writes else size), length)
            while received < length:
                received += connection.recv_into(reply[received:length])
            done += 1
        elapsed = time.monotonic() - begin
        print(f"{'write' if writes else 'read':5} {size:8} bytes, {at_once:2} at once: {elapsed / done * 1e6:8.1f} us each, "
              f"{done * size / elapsed / 1048576:7.0f} MiB/s", flush=True)

    def measure_commands(self, client, what, requests):
        """Send these at once, and wait for all answers, again and again."""
        wire = b"".join(struct.pack("<IBH", 7 + len(body), kind, tag) + body for tag, (kind, body) in enumerate(requests))
        done = 0
        begin = time.monotonic()
        while (elapsed := time.monotonic() - begin) < TIME_OF_EACH:
            client.connection.sendall(wire)
            for _ in requests:
                reply, _, _ = client.recv_frame()
                self.assertNotEqual(gpud.RLERROR, reply)
            done += 1
        print(f"{what}: {elapsed / done * 1e6:8.1f} us each", flush=True)

    def test_speed_of_commands(self):
        daemon = self.start_daemon(self.default_config(threads=16))
        with self.connect() as client:
            client.attach("gpu0")
            client.open(1, "clone", flags=os.O_RDWR)
            number = client.read(1).decode("utf-8").strip()
            client.open(2, "ctx", number, "ctl", flags=os.O_RDWR)
            self.assertEqual("ok 1\n", client.command(2, "alloc 4"))
            client.open(3, "ctx", number, "mem", "1", flags=os.O_RDWR)
            client.open(4, "ctx", number, "queue", "0", "ctl", flags=os.O_RDWR)
            client.open(5, "ctx", number, "queue", "0", "submit", flags=os.O_WRONLY)
            text = b"dispatch 0 fill 1 --args buf:1 u32:77\n"
            dispatch = (gpud.TWRITE, struct.pack("<IQI", 4, 0, len(text)) + text)
            fsync = (gpud.TFSYNC, struct.pack("<II", 5, 0))
            self.measure_commands(client, "fsync, with nothing to wait for  ", [fsync])
            self.measure_commands(client, "dispatch and fsync, sent together", [dispatch, fsync])
            self.measure_commands(client, "8 dispatch and fsync, together   ", [dispatch] * 8 + [fsync])
            self.assertEqual(struct.pack("<I", 77), client.read(3, 0, 4))
            self.assertRegex(client.command(4, "reset"), r"^ok [0-9]{3,}\n$")  # They have run
        daemon.terminate()
        self.assertEqual(0, daemon.wait(gpud.DEADLINE))

    def test_speed(self):
        daemon = self.start_daemon(self.default_config(threads=16))
        data = os.urandom(64 * LARGEST)
        with self.connect() as client:
            client.attach("gpu0")
            client.open(1, "clone", flags=os.O_RDWR)
            number = client.read(1).decode("utf-8").strip()
            client.open(2, "ctx", number, "ctl", flags=os.O_RDWR)
            self.assertEqual("ok 1\n", client.command(2, f"alloc {len(data)}"))
            client.open(3, "ctx", number, "mem", "1", flags=os.O_RDWR)
            for size in (4096, 65536, LARGEST):
                for at_once in (1, 4, 8):
                    for writes in (True, False):
                        self.measure(client, data, size, at_once, writes)
            found = b"".join(client.transfer(3, [(offset, LARGEST) for offset in range(0, len(data), LARGEST)]))
            self.assertTrue(found == data, "the data is wrong")
        daemon.terminate()
        self.assertEqual(0, daemon.wait(gpud.DEADLINE))


if __name__ == "__main__":
    unittest.main()
