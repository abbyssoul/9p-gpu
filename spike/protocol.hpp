// Phase 0 throwaway spike: shared IPC protocol, pidfd, memfd, and Landlock helpers.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <errno.h>
#include <fcntl.h>
#include <linux/landlock.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace spike {

constexpr uint32_t Magic = 0x53504B30U;  // "SPK0"

enum class MsgKind : uint32_t {
	Ready         = 1,  // Worker initialized OpenCL (and allocated initial buffer if requested)
	Running       = 2,  // Worker entered target phase (transfer / compile / kernel / fault)
	Done          = 3,  // Worker completed cleanly
	Error         = 4,  // Worker hit an error (code + text)
	Ping          = 5,  // Driver -> Worker: copy / ack request
	Pong          = 6,  // Worker -> Driver: copy / ack response
	HtoD          = 7,  // Driver -> Worker: upload bytes from memfd[0..size) to VRAM
	DtoH          = 8,  // Driver -> Worker: download bytes from VRAM to memfd[0..size)
	NeighborTick  = 9,  // Neighbor worker -> Driver: periodic iteration status
	Stop          = 10, // Driver -> Worker: exit cleanly
	InfoReply     = 11, // Worker -> Driver: device metadata
};

struct Msg {
	uint32_t magic{Magic};
	MsgKind  kind{MsgKind::Ready};
	int32_t  status{0};
	uint64_t val0{0};
	uint64_t val1{0};
	uint64_t val2{0};
	char     text[256]{};
};

inline bool
sendMsg(int fd, Msg const& msg) noexcept {
	auto const n = ::send(fd, &msg, sizeof(msg), MSG_NOSIGNAL);
	return n == static_cast<ssize_t>(sizeof(msg));
}

inline std::optional<Msg>
recvMsg(int fd, int timeoutMs = -1) noexcept {
	if (timeoutMs >= 0) {
		pollfd pfd{};
		pfd.fd     = fd;
		pfd.events = POLLIN;
		auto const rc = ::poll(&pfd, 1, timeoutMs);
		if (rc <= 0) {
			return std::nullopt;
		}
	}
	Msg msg{};
	auto const n = ::recv(fd, &msg, sizeof(msg), 0);
	if (n != static_cast<ssize_t>(sizeof(msg)) || msg.magic != Magic) {
		return std::nullopt;
	}
	return msg;
}

inline int
pidfdOpen(pid_t pid, unsigned int flags = 0) noexcept {
	return static_cast<int>(::syscall(SYS_pidfd_open, pid, flags));
}

inline int
pidfdSendSignal(int pidfd, int sig, siginfo_t* info = nullptr, unsigned int flags = 0) noexcept {
	return static_cast<int>(::syscall(SYS_pidfd_send_signal, pidfd, sig, info, flags));
}

inline double
msSince(std::chrono::steady_clock::time_point start) noexcept {
	auto const now = std::chrono::steady_clock::now();
	return std::chrono::duration<double, std::milli>(now - start).count();
}

// Create a shrink-sealed memfd of the given byte size (matching architecture.md §3.3).
inline int
createSealedMemfd(size_t bytes) noexcept {
	auto const fd = ::memfd_create("9p-gpu-spike", MFD_ALLOW_SEALING);
	if (fd < 0) {
		return -1;
	}
	if (::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
		::close(fd);
		return -1;
	}
	if (::fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
		::close(fd);
		return -1;
	}
	return fd;
}

// Newer than the headers of some distributions, so these are defined here.
struct RulesetAttr {
	uint64_t fs{0};
	uint64_t net{0};     // ABI 4
	uint64_t scoped{0};  // ABI 6
};
constexpr uint64_t FsRefer = 1ULL << 13, FsTruncate = 1ULL << 14, FsIoctlDev = 1ULL << 15;
constexpr uint64_t NetTcp = 3, ScopeSocketAndSignal = 3;

// Landlock wrappers (kernel ABI v1+).
inline int
landlockCreateRuleset(RulesetAttr const* attr, size_t size, uint32_t flags) noexcept {
	return static_cast<int>(::syscall(SYS_landlock_create_ruleset, attr, size, flags));
}

inline int
landlockAddRule(int rulesetFd, landlock_rule_type type, void const* attr, uint32_t flags) noexcept {
	return static_cast<int>(::syscall(SYS_landlock_add_rule, rulesetFd, type, attr, flags));
}

inline int
landlockRestrictSelf(int rulesetFd, uint32_t flags) noexcept {
	return static_cast<int>(::syscall(SYS_landlock_restrict_self, rulesetFd, flags));
}

struct LandlockResult {
	bool        applied{false};
	int         abiVersion{0};
	int         err{0};
	std::string detail;
};

inline LandlockResult
applyLandlock(std::vector<std::pair<std::string, bool>> const& allowedPaths, bool withScopes) {
	LandlockResult res{};
	auto const abi = landlockCreateRuleset(nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
	if (abi < 0) {
		res.err    = errno;
		res.detail = "landlock unsupported: " + std::string(::strerror(errno));
		return res;
	}
	res.abiVersion = abi;

	uint64_t fsAccess =
		LANDLOCK_ACCESS_FS_EXECUTE |
		LANDLOCK_ACCESS_FS_WRITE_FILE |
		LANDLOCK_ACCESS_FS_READ_FILE |
		LANDLOCK_ACCESS_FS_READ_DIR |
		LANDLOCK_ACCESS_FS_REMOVE_DIR |
		LANDLOCK_ACCESS_FS_REMOVE_FILE |
		LANDLOCK_ACCESS_FS_MAKE_CHAR |
		LANDLOCK_ACCESS_FS_MAKE_DIR |
		LANDLOCK_ACCESS_FS_MAKE_REG |
		LANDLOCK_ACCESS_FS_MAKE_SOCK |
		LANDLOCK_ACCESS_FS_MAKE_FIFO |
		LANDLOCK_ACCESS_FS_MAKE_BLOCK |
		LANDLOCK_ACCESS_FS_MAKE_SYM;
	if (abi >= 2) { fsAccess |= FsRefer; }
	if (abi >= 3) { fsAccess |= FsTruncate; }
	if (abi >= 5) { fsAccess |= FsIoctlDev; }

	RulesetAttr attr{};
	attr.fs = fsAccess;
	size_t attrSize = 8;
	if (abi >= 4) { attr.net = NetTcp; attrSize = 16; }  // No rule follows, so all of TCP is denied
	if (abi >= 6 && withScopes) { attr.scoped = ScopeSocketAndSignal; attrSize = 24; }

	auto const rulesetFd = landlockCreateRuleset(&attr, attrSize, 0);
	if (rulesetFd < 0) {
		res.err    = errno;
		res.detail = "landlock_create_ruleset failed: " + std::string(::strerror(errno));
		return res;
	}

	uint64_t const readOnlyAccess =
		LANDLOCK_ACCESS_FS_EXECUTE |
		LANDLOCK_ACCESS_FS_READ_FILE |
		LANDLOCK_ACCESS_FS_READ_DIR;

	uint64_t const rwAccess = fsAccess;
	// Devices are used, but never made or removed.
	uint64_t const deviceAccess = fsAccess & (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
	                                          LANDLOCK_ACCESS_FS_WRITE_FILE | FsIoctlDev);

	for (auto const& [path, writable] : allowedPaths) {
		auto const fd = ::open(path.c_str(), O_PATH | O_CLOEXEC);
		if (fd < 0) {
			continue;  // Skip paths that do not exist on this host (e.g., /dev/kfd on Intel/NVIDIA)
		}
		landlock_path_beneath_attr rule{};
		rule.parent_fd      = fd;
		rule.allowed_access = !writable ? readOnlyAccess
		                      : path.rfind("/dev/", 0) == 0 ? deviceAccess : rwAccess;
		// Regular files/devices cannot carry directory-only rights.
		struct stat st{};
		if (::fstat(fd, &st) == 0 && !S_ISDIR(st.st_mode)) {
			uint64_t fileMask = LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE |
			                    LANDLOCK_ACCESS_FS_WRITE_FILE;
			fileMask |= fsAccess & (FsTruncate | FsIoctlDev);
			rule.allowed_access &= fileMask;
		}
		auto const rc = landlockAddRule(rulesetFd, LANDLOCK_RULE_PATH_BENEATH, &rule, 0);
		auto const savedErr = errno;
		::close(fd);
		if (rc < 0) {
			::close(rulesetFd);
			res.err    = savedErr;
			res.detail = "landlock_add_rule(" + path + ") failed: " + std::string(::strerror(savedErr));
			return res;
		}
	}

	if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
		res.err = errno;
		::close(rulesetFd);
		res.detail = "prctl(NO_NEW_PRIVS) failed: " + std::string(::strerror(res.err));
		return res;
	}

	if (landlockRestrictSelf(rulesetFd, 0) != 0) {
		res.err = errno;
		::close(rulesetFd);
		res.detail = "landlock_restrict_self failed: " + std::string(::strerror(res.err));
		return res;
	}

	::close(rulesetFd);
	res.applied = true;
	res.detail  = "ok (ABI v" + std::to_string(abi) + ")";
	return res;
}

}  // namespace spike
