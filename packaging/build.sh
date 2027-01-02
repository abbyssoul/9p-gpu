#!/usr/bin/env bash
# Build the .deb packages. Runs as root in a new container of Ubuntu 22.04: use packaging/container.sh.
# usage: packaging/build.sh <version> <directory for the results>
#
# The programs contain all libraries but the C library. That of Ubuntu 22.04, 2.35, is the oldest one they run with, so
# Debian 12, Raspberry Pi OS 12 and all that is newer can use them. OpenCL is only looked for when a worker needs it.
set -euo pipefail

version=${1:?usage: packaging/build.sh <version> <directory>}
results=$(realpath "${2:?usage: packaging/build.sh <version> <directory>}")
source=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
debian_version=$(bash "$source/packaging/version.sh" "$version")

export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -qy --no-install-recommends software-properties-common gpg gpg-agent ca-certificates curl git python3-pip cmake \
    pkg-config patch perl make dpkg-dev file binutils openssl ocl-icd-opencl-dev > /dev/null
add-apt-repository -y ppa:ubuntu-toolchain-r/test > /dev/null
apt-get update -q
apt-get install -qy --no-install-recommends gcc-13 g++-13 > /dev/null
update-alternatives --quiet --install /usr/bin/gcc gcc /usr/bin/gcc-13 100 --slave /usr/bin/g++ g++ /usr/bin/g++-13
python3 -m pip install --quiet --require-hashes --only-binary :all: -r "$source/packaging/requirements.txt"

export CC=gcc-13 CXX=g++-13 CONAN_HOME=/cache/conan DEPS_WORK=/cache/deps
git config --global --add safe.directory '*'
conan profile detect --force > /dev/null

# A copy, as the sources can not be written to, and without what a developer has built there
work=$(mktemp -d)
mkdir "$work/9p-gpu"
tar -C "$source" --exclude=./build --exclude=./.git -cf - . | tar -C "$work/9p-gpu" -xf -
cd "$work/9p-gpu"
bash ci/export-deps.sh
helper=$(bash ci/fetch-mount-helper.sh)

# OpenSSL looks for the settings and the authorities of the system where Debian has them. The default is a directory of
# the build, which means nothing on another computer, or something else
options=(--version="$version" -s build_type=Release -s compiler.cppstd=23 -o "&:with_client=True"
    -o "openssl/*:openssldir=/etc/ssl" -c "lib*/*:tools.build:skip_test=True")

# Nobody can give us another version of a library than the one that we have looked at. "partial" is for our own, whose
# commits are in ci/export-deps.sh. To take newer ones: UPDATE_LOCK=1 packaging/container.sh <version>
if [[ -n ${UPDATE_LOCK:-} ]]; then
    locks=()
    for processor in x86_64 armv8; do
        conan lock create . "${options[@]}" --build=missing -s:a arch=$processor --lockfile="" \
            --lockfile-out="$work/$processor.lock"
        locks+=("$work/$processor.lock")
    done
    python3 packaging/check-lock.py --update packaging/conan.lock "${locks[@]}"
    cp packaging/conan.lock "$results"
fi
conan install . "${options[@]}" --build=missing --lockfile=packaging/conan.lock --lockfile-partial \
    --lockfile-out="$work/used.lock"
python3 packaging/check-lock.py packaging/conan.lock "$work/used.lock"

export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-$(git -C "$source" log -1 --format=%ct 2>/dev/null || date +%s)}
build=build/Release
cmake -S . -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE=generators/conan_toolchain.cmake -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr -DGPUD_VERSION="$version" -DGPUD_PACKAGE_VERSION="$debian_version" \
    -DGPUD_BUILD_CLIENT=ON -DGPUD_MOUNT_HELPER_DIR="$helper" \
    -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" \
    -DCMAKE_MODULE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" > "$work/configure.log" ||
    { cat "$work/configure.log"; exit 1; }
cmake --build "$build" --target all test_9p-gpud -- -k 0
# The daemon refuses root, and so do tests of it
useradd -m tester
chown -R tester "$work"
chmod 755 "$work"
(cd "$build" && setpriv --reuid=tester --regid=tester --clear-groups env HOME=/home/tester \
    ctest --output-on-failure --timeout 300)
(cd "$build" && cpack -G DEB)

mkdir "$work/look"
for package in "$build"/*.deb; do
    file=$(basename "$package")
    dpkg-deb -x "$package" "$work/look"
    dpkg-deb -c "$package" | grep '/THIRD-PARTY-LICENSES$' > /dev/null || { echo "$package has no licenses" >&2; exit 1; }
    mv "$package" "$results/${file//\~/-}"  # GitHub does not keep a "~" in the names of files
done
grep -q '^openssl ' "$work"/look/usr/share/doc/*/THIRD-PARTY-LICENSES

# Nothing but the C library, and no version of it that is newer than promised
for program in "$work"/look/usr/sbin/{9p-gpud,mount.9ps} "$work/look/usr/libexec/9p-gpu/9p-gpu-worker" \
        "$work"/look/usr/lib/*/9p-gpu/lib9pgpu-ocl.so; do
    needed=$(readelf -d "$program" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | grep -vE '^(libc|libm|ld-linux.*)\.so' || true)
    [[ -z $needed ]] || { echo "$program needs $needed" >&2; exit 1; }
    readelf -h "$program" | grep -q 'DYN (' || { echo "$program is not position independent" >&2; exit 1; }
done
# It is loaded into programs that can have another OpenSSL, or another C++ library
driver=$(echo "$work"/look/usr/lib/*/9p-gpu/lib9pgpu-ocl.so)
[[ $(nm -D --defined-only "$driver" | awk '{print $3}' | sort | xargs) = "clGetExtensionFunctionAddress clGetPlatformInfo clIcdGetPlatformIDsKHR" ]]
[[ $(cat "$work/look/etc/OpenCL/vendors/9pgpu.icd") = "${driver#"$work/look"}" ]]
says=$("$work/look/usr/sbin/9p-gpud" --version)
[[ $says = *" $version" ]] || { echo "9p-gpud says '$says' and not $version" >&2; exit 1; }
ls -l "$results"
