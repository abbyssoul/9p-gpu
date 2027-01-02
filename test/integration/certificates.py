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
"""Certificates for tests. They need the openssl command."""

import os
import subprocess

OTHERS = ("somebody-else", "nobody")


class Certificates:
    """Authorities for servers and for users, and what they issued."""

    def __init__(self, directory, user):
        self.directory = directory
        for name in ("servers", "users"):
            self.openssl("req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
                         "-days", "2", "-subj", f"/CN={name}", "-addext",
                         "keyUsage=critical,keyCertSign,cRLSign", "-keyout", self[f"{name}.key"],
                         "-out", self[f"{name}.crt"])
        self.issue("server", "servers", "DNS:localhost,IP:127.0.0.1,IP:::1", "serverAuth")
        self.issue("user", "users", f"email:{user}@example.org", "clientAuth")
        self.issue("guest", "users", f"email:{OTHERS[0]}@example.org", "clientAuth")
        self.issue("other", "users", f"email:{OTHERS[1]}@example.org", "clientAuth")
        self.issue("stranger", "users", f"email:{user}@example.com", "clientAuth")
        self.issue("foreign", "servers", f"email:{user}@example.org", "clientAuth")
        self.issue("renewed", "users", f"email:{user}@example.org", "clientAuth")

    def __getitem__(self, name):
        return os.path.join(self.directory, name)

    @staticmethod
    def openssl(*arguments):
        subprocess.run(["openssl", *arguments], check=True, capture_output=True)

    def issue(self, name, authority, subject, usage):
        with open(self["extensions"], "w", encoding="ascii") as file:
            file.write(f"subjectAltName={subject}\nextendedKeyUsage={usage}\n")
        self.openssl("req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-subj", f"/CN={name}",
                     "-keyout", self[f"{name}.key"], "-out", self["request"])
        self.openssl("x509", "-req", "-in", self["request"], "-days", "2", "-CA", self[f"{authority}.crt"],
                     "-CAkey", self[f"{authority}.key"], "-CAcreateserial", "-extfile", self["extensions"],
                     "-out", self[f"{name}.crt"])

    def revocation_list(self, path, *revoked):
        """Write the list of certificates of users that are not valid any more."""
        with open(self["ca.conf"], "w", encoding="ascii") as file:
            file.write(f"[ca]\ndefault_ca=x\n[x]\ndatabase={self['index']}\ncrlnumber={self['number']}\n"
                       "default_md=sha256\ndefault_crl_days=2\n")
        with open(self["index"], "w", encoding="ascii"):
            pass
        with open(self["number"], "w", encoding="ascii") as file:
            file.write("01\n")
        authority = ("-config", self["ca.conf"], "-cert", self["users.crt"], "-keyfile", self["users.key"])
        for name in revoked:
            self.openssl("ca", *authority, "-revoke", self[f"{name}.crt"])
        self.openssl("ca", *authority, "-gencrl", "-out", path)
        os.chmod(path, 0o644)
