/*
 *  Copyright 2027 Ivan Ryabov
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */
#include "confinement.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <linux/landlock.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace gpud;


namespace {

// Newer than the headers of some systems that this is built on
struct Ruleset {
	std::uint64_t files{0};
	std::uint64_t net{0};  //!< From version 4
	std::uint64_t scoped{0};  //!< From version 6
};

constexpr std::uint64_t Refer				= 1ULL << 13;  //!< From version 2: move files between directories
constexpr std::uint64_t Truncate			= 1ULL << 14;  //!< From version 3
constexpr std::uint64_t UseDevices			= 1ULL << 15;  //!< From version 5: ioctl
constexpr std::uint64_t AllOfTcp			= 3;  //!< To listen, and to connect
constexpr std::uint64_t SocketsAndProcesses = 3;  //!< Abstract sockets, and signals

constexpr std::uint64_t Read	= LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR;
constexpr std::uint64_t Execute = Read | LANDLOCK_ACCESS_FS_EXECUTE;
constexpr std::uint64_t Use		= Read | LANDLOCK_ACCESS_FS_WRITE_FILE | UseDevices;
constexpr std::uint64_t Change	= Read | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR |
								  LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_DIR |
								  LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SYM | Refer | Truncate |
								  LANDLOCK_ACCESS_FS_EXECUTE;  // PoCL makes libraries there

/// What a kernel can be told of, if it is not a directory.
constexpr std::uint64_t OfFiles =
	LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_EXECUTE | Truncate | UseDevices;

struct Place {
	char const*	  path;
	std::uint64_t access;
};

/// Those that are not there are left out. No keys are among them, and nothing of users.
constexpr auto Places = std::array{
	Place{"/usr", Execute},
	Place{"/lib", Execute},
	Place{"/lib64", Execute},
	Place{"/bin", Execute},
	Place{"/etc/OpenCL", Read},
	Place{"/etc/ld.so.cache", Read},
	Place{"/sys", Read},
	// Not all of /proc: other processes of this user are there
	Place{"/proc/self", Read},
	Place{"/proc/driver", Read},
	Place{"/proc/sys", Read},
	Place{"/proc/cpuinfo", Read},
	Place{"/proc/devices", Read},
	Place{"/proc/filesystems", Read},
	Place{"/proc/meminfo", Read},
	Place{"/proc/modules", Read},
	Place{"/proc/stat", Read},
	Place{"/proc/version", Read},
	Place{"/dev/null", Use},
	Place{"/dev/zero", Use},
	Place{"/dev/full", Use},
	Place{"/dev/random", Read},
	Place{"/dev/urandom", Read},
	Place{"/dev/dri", Use},
	Place{"/dev/kfd", Use},
};

/// Directories of which only some entries are of interest.
struct Family {
	char const*	  directory;
	char const*	  beginning;
	std::uint64_t access;
};

constexpr auto Families = std::array{
	Family{"/opt", "rocm", Execute},
	Family{"/opt", "amdgpu", Execute},
	Family{"/dev", "nvidia", Use},
};


/// All rights that a version knows. What is not among them can not be denied.
constexpr std::uint64_t
rightsOf(int version) noexcept {
	auto rights = std::uint64_t{(1ULL << 13) - 1};
	rights |= version >= 2 ? Refer : 0;
	rights |= version >= 3 ? Truncate : 0;
	rights |= version >= 5 ? UseDevices : 0;

	return rights;
}

/// Allow something. @return False only if that fails, and not if there is no such file.
bool
allow(int rules, char const* path, std::uint64_t access) noexcept {
	auto const file = ::open(path, O_PATH | O_CLOEXEC);
	if (file < 0) {
		return true;
	}
	struct stat status{};
	if (::fstat(file, &status) == 0 && !S_ISDIR(status.st_mode)) {
		access &= OfFiles;
	}
	auto rule			= landlock_path_beneath_attr{};
	rule.allowed_access = access;
	rule.parent_fd		= file;
	auto const isDone	= ::syscall(SYS_landlock_add_rule, rules, LANDLOCK_RULE_PATH_BENEATH, &rule, 0) == 0;
	::close(file);

	return isDone;
}

bool
allow(int rules, Family const& family, std::uint64_t rights) noexcept {
	auto* const directory = ::opendir(family.directory);
	if (!directory) {
		return true;
	}
	auto isDone = true;
	while (auto const* const entry = ::readdir(directory)) {
		if (std::strncmp(entry->d_name, family.beginning, std::strlen(family.beginning)) == 0) {
			char path[300];
			std::snprintf(path, sizeof(path), "%s/%s", family.directory, entry->d_name);
			isDone = allow(rules, path, family.access & rights) && isDone;
		}
	}
	::closedir(directory);

	return isDone;
}

}  // anonymous namespace


int
gpud::landlockVersion() noexcept {
	auto const version = ::syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
	return version > 0 ? static_cast<int>(version) : 0;
}


bool
gpud::confineProcess(char const* directory) noexcept {
	auto const version = landlockVersion();
	if (version == 0 || ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		return false;
	}

	auto const rights = rightsOf(version);
	auto	   wanted = Ruleset{.files = rights};
	auto	   size	  = offsetof(Ruleset, net);
	if (version >= 4) {  // No rule follows, so all of TCP is denied
		wanted.net = AllOfTcp;
		size	   = offsetof(Ruleset, scoped);
	}
	if (version >= 6) {
		wanted.scoped = SocketsAndProcesses;
		size		  = sizeof(Ruleset);
	}
	auto const rules = static_cast<int>(::syscall(SYS_landlock_create_ruleset, &wanted, size, 0));
	if (rules < 0) {
		return false;
	}

	auto isDone = allow(rules, directory, Change & rights);
	for (auto const& place : Places) {
		isDone = allow(rules, place.path, place.access & rights) && isDone;
	}
	for (auto const& family : Families) {
		isDone = allow(rules, family, rights) && isDone;
	}
	isDone = isDone && ::syscall(SYS_landlock_restrict_self, rules, 0) == 0;
	::close(rules);

	return isDone;
}
