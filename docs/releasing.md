# Release

The [release workflow](../.github/workflows/release.yml) builds the packages for x86_64 and arm64, installs them on Debian and Ubuntu, runs kernels on the
service with PoCL, and publishes a release on GitHub. It is that of [apsiod](https://github.com/abbyssoul/apsiod/blob/main/docs/releasing.md), which says more about the
reasons.

1. Set the version in `CMakeLists.txt` (`GPUD_CORE_VERSION`) and the pages in `man/`. `packaging/version.sh 1.2.3` checks that they agree.
2. Rehearse. The packages are artifacts of the run:

   ```shell
   gh workflow run release.yml -f version=1.2.3 -f publish=false
   ```

3. Publish. This makes the tag `v1.2.3` and the release, after the same tests:

   ```shell
   gh workflow run release.yml -f version=1.2.3 -f publish=true
   ```

4. CI has no GPU. So install the release on computers with an AMD and a NVIDIA GPU, as [install.md](install.md) says, and run the examples from another computer.
   Publish a version such as `1.2.3-rc1` first: it becomes a pre-release, and Debian sorts it before `1.2.3`.

On your own computer, with podman, `packaging/container.sh 1.2.3` builds them, and `packaging/test-install.sh build/packages` tests them. This takes several GiB.

- **Ubuntu 22.04** builds, as its C library is the oldest one that the programs run with. All else is linked into them, but OpenCL, which is looked for when a context
  starts. `packaging/build.sh` checks that.
- **Nothing changes unnoticed:** `packaging/conan.lock` has the recipes of all libraries of others, `packaging/requirements.txt` the checksums of what installs Conan, and
  `ci/export-deps.sh` the commits of our own. To take newer libraries:

  ```shell
  UPDATE_LOCK=1 packaging/container.sh 1.2.3 && cp build/packages/conan.lock packaging/
  ```

- **After a security release of OpenSSL,** do that, and release: it is a part of the programs.
