"""Conan 2 recipe for 9p-gpu.

This recipe builds the package from the sources in this repository. It is used for local development
(`conan install .`) and for CI (`conan create .`). Dependencies that are not released yet must be exported
to the Conan cache first: see ci/export-deps.sh.
"""
import os
import re
from pathlib import Path

from conan import ConanFile
from conan.errors import ConanInvalidConfiguration
from conan.tools.build import can_run, check_min_cppstd
from conan.tools.cmake import CMake, CMakeDeps, CMakeToolchain, cmake_layout
from conan.tools.files import copy, save
from conan.tools.scm import Git, Version

required_conan_version = ">=2.0"


class NinepGpuConan(ConanFile):
    name = "9p-gpu"
    description = "Synthetic 9P filesystem server for remote GPU compute"
    license = "Apache-2.0"
    url = "https://github.com/abbyssoul/9p-gpu"
    homepage = "https://github.com/abbyssoul/9p-gpu"
    topics = ("9p", "gpu", "server", "daemon", "compute")

    package_type = "application"
    settings = "os", "arch", "compiler", "build_type"
    # The client needs the sources of 9p-serial, see ci/fetch-mount-helper.sh. Not for "conan create"
    options = {"with_client": [True, False]}
    default_options = {"with_client": False}
    exports_sources = (
        "CMakeLists.txt", "LICENSE", "client/*", "cmake/*", "docs/*.conf", "examples/*", "lib/*", "man/*", "packaging/*", "scripts/*",
        "src/*", "systemd/*", "test/*",
    )

    @property
    def _min_cppstd(self):
        return 23

    @property
    def _compilers_minimum_version(self):
        return {
            "gcc": "13",
            "clang": "16",
        }

    @property
    def _with_tests(self):
        return not self.conf.get("tools.build:skip_test", default=False, check_type=bool)

    def set_version(self):
        if self.version:
            return
        try:
            git = Git(self, self.recipe_folder)
            describe = git.run("describe --tags --always").lstrip("v")
        except Exception:
            self.version = "0.1.0"
            return
        if not re.match(r"\d+\.", describe):
            count = git.run("rev-list --count HEAD")
            describe = f"0.1.0-{count}-g{describe}"
        self.version = re.sub(r"-(\d+)-g([0-9a-f]+)$", r"-\1.g\2", describe)

    def layout(self):
        cmake_layout(self)

    def requirements(self):
        self.requires("libapsio/[>=0.1.3 <1, include_prerelease]", options={"with_tls": True})
        self.requires("libclime/[>=0.6 <1, include_prerelease]")
        self.requires("libkvic/[>=0.1 <1, include_prerelease]")
        self.requires("liblogq/[>=0.1 <1, include_prerelease]")
        self.requires("openssl/[>=3.5.10 <3.6]")  # Of libapsio too. Here it is for clients

    def validate(self):
        if self.settings.os != "Linux":
            raise ConanInvalidConfiguration(f"{self.ref} runs on Linux only")
        check_min_cppstd(self, self._min_cppstd)

        minimum_version = self._compilers_minimum_version.get(str(self.settings.compiler), False)
        if minimum_version and Version(self.settings.compiler.version) < minimum_version:
            raise ConanInvalidConfiguration(
                f"{self.ref} requires C++{self._min_cppstd}, which your compiler does not support."
            )

    def build_requirements(self):
        if self._with_tests:
            self.test_requires("gtest/1.18.0")

    def generate(self):
        tc = CMakeToolchain(self)
        tc.blocks.remove("output_dirs")
        tc.cache_variables["GPUD_VERSION"] = str(self.version)
        tc.variables["GPUD_VERSION"] = str(self.version)
        tc.cache_variables["GPUD_BUILD_TESTS"] = self._with_tests
        tc.variables["GPUD_BUILD_TESTS"] = self._with_tests
        tc.cache_variables["GPUD_BUILD_CLIENT"] = bool(self.options.with_client)
        tc.variables["GPUD_BUILD_CLIENT"] = bool(self.options.with_client)
        tc.generate()

        CMakeDeps(self).generate()
        self._collect_licenses("daemon", "9p-gpu", lambda name: True)
        self._collect_licenses("opencl", "9p-gpu-opencl", lambda name: name in ("libsolace", "openssl", "zlib"))
        if self.options.with_client:
            self._collect_licenses("client", "9p-gpu-client", lambda name: name in ("openssl", "zlib"))

    def _collect_licenses(self, component, package, is_used):
        """The programs contain these libraries, and most licenses want their text to go with them."""
        parts = []
        # Libraries for tests are not in the programs
        found = {str(each.ref): each for need, each in self.dependencies.host.items() if not need.test}
        for name, library in sorted(found.items()):
            if not is_used(library.ref.name):
                continue
            files = sorted(path for path in (Path(library.package_folder) / "licenses").rglob("*") if path.is_file())
            if not files:
                raise ConanInvalidConfiguration(f"{name} has no license text, which {package} has to contain")
            texts = [path.read_text(encoding="utf-8", errors="replace").strip("\n") for path in files]
            parts.append("\n\n".join([f"{'=' * 80}\n{library.ref.name} {library.ref.version}\n{'=' * 80}", *texts]))
        save(self, str(Path(self.generators_folder) / "licenses" / component / "THIRD-PARTY-LICENSES"),
             f"{package} contains these libraries.\n\n" + "\n\n\n".join(parts) + "\n")

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

        if self._with_tests and can_run(self):
            cmake.build(target="test_9p-gpud")
            cmake.ctest(cli_args=["--output-on-failure", "--timeout", "300"])

    def package(self):
        cmake = CMake(self)
        cmake.install()
        copy(self, "LICENSE", dst=os.path.join(self.package_folder, "licenses"), src=self.source_folder)

    def package_info(self):
        self.cpp_info.libs = []
        self.cpp_info.includedirs = []
