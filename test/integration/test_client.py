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
"""Run the tests of lib9pgpu-client with a daemon: over a Unix socket, and over TLS with keys of 9p-gpu-keys.

  NINEP_GPUD         the daemon
  NINEP_TEST_CLIENT  test_client, if it is not beside the daemon
"""

import os
import socket
import subprocess
import unittest

import test_9p_gpud as gpud

HERE = os.path.dirname(os.path.abspath(__file__))
TEST_CLIENT = os.environ.get("NINEP_TEST_CLIENT") or os.path.join(os.path.dirname(gpud.DAEMON), "test_client")


class ClientTest(gpud.WorkerTest):
    def run_tests(self, line, *arguments):
        """@param line For the settings of the client."""
        path = self.write_config(f"gpu: {line}\n", "client.conf")
        result = subprocess.run([TEST_CLIENT, "--gtest_brief=1", *arguments], env={**os.environ, "NINEPGPU_CONFIG": path},
                                capture_output=True, text=True, timeout=120, check=False)
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertNotIn("SKIPPED", result.stdout)

    def test_unix(self):
        daemon = self.start("max-queues-per-context: 4\n", threads=4)
        self.run_tests(f"unix:{self.socket_path} gpu0")
        self.becomes([], self.workers, "workers that nobody uses")
        self.stop(daemon)

    def test_tls(self):
        keys = os.path.join(self.directory, "etc")
        environment = {**os.environ, "NINEP_GPU_ETC": keys, "NINEP_GPU_ACCOUNT": gpud.USER.pw_name}
        for arguments in (["server", "127.0.0.1", "localhost"], ["client", "me", f"{self.directory}/me"],
                          ["client", "other", f"{self.directory}/other"], ["remove", "other"]):
            subprocess.run([os.path.join(HERE, "../../scripts/9p-gpu-keys"), *arguments], env=environment, check=True,
                           capture_output=True)
        with socket.create_server(("127.0.0.1", 0)) as probe:
            port = probe.getsockname()[1]
        config = self.default_config(f"tls-certificate: {keys}/server.crt\ntls-key: {keys}/server.key\n"
                                     f"tls-pinned-keys: {keys}/clients\n", threads=4)
        config = config.replace("auth: local", "auth: local, certificate")
        daemon = self.start_daemon(f"listen: tls:127.0.0.1:{port}\n{config}", program=self.program)
        self.run_tests(f"tls:127.0.0.1:{port} gpu0 {self.directory}/me")
        self.run_tests(f"tls:localhost:{port} gpu0 {self.directory}/me", "--gtest_filter=*readsInfo")

        denied = self.write_config(f"gpu: tls:127.0.0.1:{port} gpu0 {self.directory}/other\n", "other.conf")
        result = subprocess.run([TEST_CLIENT, "--gtest_filter=*goesOnAfterErrors"], capture_output=True, check=False,
                                env={**os.environ, "NINEPGPU_CONFIG": denied}, timeout=60)
        self.assertEqual(1, result.returncode, "a key that is not on the list")
        self.becomes([], self.workers, "workers that nobody uses")
        self.stop(daemon)


if __name__ == "__main__":
    unittest.main()
