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
"""What the package has beside the daemon: 9p-gpu-keys, the example of settings, and the manual.

  NINEP_GPUD=path  the daemon to test. Required.
"""

import os
import re
import signal
import socket
import ssl
import stat
import subprocess
import sys
import unittest

import test_9p_gpud as gpud

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../..")
KEYS = os.path.join(ROOT, "scripts/9p-gpu-keys")
EXAMPLE = os.path.join(ROOT, "docs/example.conf")


def text_of(path):
    with open(path, encoding="utf-8") as file:
        return file.read()


@unittest.skipIf(gpud.IS_ROOT, "it would change the owners of files")
class KeysTest(gpud.DaemonTest):
    def setUp(self):
        super().setUp()
        self.etc = os.path.join(self.directory, "etc")
        with socket.create_server(("127.0.0.1", 0)) as probe:
            self.port = probe.getsockname()[1]

    def keys(self, *arguments, fails=False):
        done = subprocess.run([KEYS, *arguments], cwd=self.directory, capture_output=True, text=True, check=False,
                              timeout=60, env={**os.environ, "NINEP_GPU_ETC": self.etc,
                                               "NINEP_GPU_ACCOUNT": gpud.USER.pw_name})
        self.assertEqual(fails, done.returncode != 0, done)
        self.assertEqual(fails, done.stderr != "", done)
        self.assertEqual([], [name for name in os.listdir(self.etc) if name.startswith(".")]
                         if os.path.isdir(self.etc) else [], "temporary files")
        return done.stderr if fails else done.stdout

    def mode(self, *names):
        return stat.S_IMODE(os.stat(os.path.join(self.directory, *names)).st_mode)

    def config(self):
        """The example, with what differs here: the port, the directory, and a GPU that every computer has."""
        text = text_of(EXAMPLE)
        for old, new in (("tls:[::]:5641", f"tls:127.0.0.1:{self.port}\nlisten: unix:{self.socket_path}"),
                         ("auth: certificate", "auth: certificate, local"), ("gpu0 opencl:0", "gpu0 mock:0"),
                         ("/etc/9p-gpu", self.etc)):
            self.assertIn(old, text)
            text = text.replace(old, new)
        return text

    def version_for(self, client, address="127.0.0.1"):
        """Connect as a client, and read a file."""
        files = os.path.join(self.directory, client)
        context = ssl.create_default_context(cafile=os.path.join(files, "server-ca.crt"))
        context.load_cert_chain(os.path.join(files, "client.crt"), os.path.join(files, "client.key"))
        plain = socket.create_connection(("127.0.0.1", self.port), gpud.DEADLINE)
        try:
            connection = context.wrap_socket(plain, server_hostname=address)
        except OSError:
            plain.close()
            raise
        with gpud.Client(connection) as client9p:
            client9p.version()
            client9p.attach("gpu0", uid=gpud.NOFID)
            return client9p.read_text("version")

    def test_keys_let_clients_in(self):
        self.assertIn("first use", self.keys("client", "laptop", fails=True))
        self.keys("server", "127.0.0.1", "gpuhost.example.org", "2001:db8::1")
        names = subprocess.run(["openssl", "x509", "-noout", "-ext", "subjectAltName", "-in",
                                os.path.join(self.etc, "server.crt")], capture_output=True, text=True, check=True).stdout
        self.assertIn("IP Address:127.0.0.1, DNS:gpuhost.example.org, IP Address:2001:DB8:0:0:0:0:0:1", names)
        said = self.keys("client", "laptop")
        self.assertIn("mount -t 9ps 127.0.0.1:/gpu0 ", said)
        self.keys("client", "my.pc", "elsewhere")
        self.assertEqual("laptop\nmy.pc\n", self.keys("list"))
        for name in ("server.key", "servers-ca.key"):
            self.assertEqual(0o600, self.mode("etc", name), name)
        for name in ("server.crt", "servers-ca.crt", "clients"):
            self.assertEqual(0o644, self.mode("etc", name), name)
        self.assertEqual((0o700, 0o600), (self.mode("9p-gpu-laptop"), self.mode("9p-gpu-laptop", "client.key")))

        daemon = self.start_daemon(self.config())
        for client in ("9p-gpu-laptop", "elsewhere"):
            self.assertEqual("9p-gpu 1\n", self.version_for(client))
        with self.assertRaises(ssl.SSLCertVerificationError):
            self.version_for("elsewhere", "other.example.org")

        # Another key for the server, and other names: clients need nothing new
        self.keys("server", "other.example.org")
        self.keys("remove", "my.pc")
        self.assertEqual("laptop\n", self.keys("list"))
        daemon.send_signal(signal.SIGHUP)
        for _ in range(gpud.DEADLINE * 100):
            try:
                self.version_for("9p-gpu-laptop", "other.example.org")
                break
            except ssl.SSLCertVerificationError:
                pass
        self.assertEqual("9p-gpu 1\n", self.version_for("9p-gpu-laptop", "other.example.org"))
        with self.assertRaises((OSError, EOFError)):
            self.version_for("elsewhere", "other.example.org")
        daemon.terminate()
        self.assertEqual(0, daemon.wait(gpud.DEADLINE), self._read_log(daemon))

    def test_mistakes_change_nothing(self):
        self.keys(fails=True)
        self.keys("other", fails=True)
        self.keys("server", fails=True)
        for name in ("a b", "x,DNS:y", "a\nb", ""):
            self.keys("server", name, fails=True)
        self.keys("server", "localhost")
        self.keys("client", "my.pc")
        before = text_of(os.path.join(self.etc, "clients"))
        for arguments in (("client",), ("client", "my.pc"), ("client", "../x"), ("client", "a b"), ("client", "-x"),
                          ("client", "#"), ("client", "other", "9p-gpu-my.pc"), ("remove",), ("remove", "myxpc"),
                          ("remove", "pc"), ("remove", ".*")):
            self.keys(*arguments, fails=True)
            self.assertEqual(before, text_of(os.path.join(self.etc, "clients")), arguments)
        self.keys("client", "myxpc")  # Not taken for the other, as if the dot was any character


class ManualTest(gpud.DaemonTest):
    def test_has_all_settings(self):
        """Those of the source are in the manual, and nothing else is there or in the example."""
        source = text_of(os.path.join(ROOT, "src/config.cpp"))
        settings = set(re.findall(r'key\.equals\("([a-z-]+)"\)', source)) | set(re.findall(r'\{"(tls-[a-z-]+)", &', source))
        self.assertGreater(len(settings), 20)
        manual = text_of(os.path.join(ROOT, "man/9p-gpud.conf.5"))
        self.assertEqual(settings, set(re.findall(r"^\.TP\n\.BI?R? \"?([a-z-]+): ?\"", manual, re.MULTILINE)))
        self.assertEqual(settings, set(re.findall(r"^#?([a-z-]+): ", text_of(EXAMPLE), re.MULTILINE)))

    def test_defaults_of_the_example(self):
        """What is commented out there is what holds anyway. So it changes nothing to turn it on."""
        text = re.sub(r"^(listen|auth|tls-[a-z-]+): .*\n", "", text_of(EXAMPLE), flags=re.MULTILINE)
        text = re.sub(r"^#(share|tls|vram|reserve)-?[a-z-]*: .*\n", "", text, flags=re.MULTILINE)
        text = re.sub(r"^#([a-z-]+: )", r"\1", text, flags=re.MULTILINE).replace("opencl:0", "mock:0")
        done = self.run_daemon("--check", "--config", self.write_config(
            f"listen: unix:{self.socket_path}\nauth: local\n{text}"))
        self.assertEqual(0, done.returncode, done)
        header = text_of(os.path.join(ROOT, "src/config.hpp"))
        for value, member in ((16, "maxContexts"), (256, "maxBuffers"), (64, "maxPrograms"), (4, "maxQueues"),
                              (32, "stagingMiB"),
                              (10000, "kernelTimeoutMs"), (60000, "buildTimeoutMs"), (16, "maxClients"), (512, "memoryMiB")):
            self.assertIn(f"{member}{{{value}}};", header)
            self.assertRegex(text, rf"(?m)^[a-z-]+: {value}$")


if __name__ == "__main__":
    unittest.main(argv=sys.argv)
