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
#include "workerProcess.hpp"

#include "workerProtocol.hpp"

#include <solace/posixErrorDomain.hpp>

#include <array>
#include <cerrno>
#include <climits>
#include <csignal>

#include <fcntl.h>
#include <spawn.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace Solace;
using namespace gpud;


namespace {

constexpr char WorkerName[]	  = "9p-gpu-worker";
constexpr char WorkerFolder[] = "/../libexec/9p-gpu/";

/// P_PIDFD, which the C library of Ubuntu 22.04 does not have yet. Linux has it since 5.4.
constexpr auto ByDescriptor = static_cast<idtype_t>(3);

/// For functions that return an errno.
Error
makeCode(int code, StringLiteral tag) noexcept {
	return makeError(static_cast<GenericError>(code), tag);
}

/// What posix_spawn does in the new process before it runs the program.
class SpawnSettings final {
public:
	SpawnSettings() noexcept
		: _error{posix_spawn_file_actions_init(&_actions)} {
		if (_error != 0) {
			return;
		}
		_error = posix_spawnattr_init(&_attributes);
		if (_error != 0) {
			posix_spawn_file_actions_destroy(&_actions);
		}
		_isMade = _error == 0;
	}

	~SpawnSettings() {
		if (_isMade) {
			posix_spawnattr_destroy(&_attributes);
			posix_spawn_file_actions_destroy(&_actions);
		}
	}

	SpawnSettings(SpawnSettings const&)				= delete;
	SpawnSettings& operator= (SpawnSettings const&) = delete;

	/// @return An errno, or 0
	int prepare(int socket, int memory, int program) noexcept {
		if (_error != 0) {
			return _error;
		}

		check(posix_spawn_file_actions_addopen(&_actions, STDIN_FILENO, "/dev/null", O_RDWR, 0));
		check(posix_spawn_file_actions_adddup2(&_actions, STDIN_FILENO, STDOUT_FILENO));
		check(posix_spawn_file_actions_adddup2(&_actions, STDIN_FILENO, STDERR_FILENO));
		check(posix_spawn_file_actions_adddup2(&_actions, socket, worker::SocketDescriptor));
		check(posix_spawn_file_actions_adddup2(&_actions, memory, worker::MemoryDescriptor));
		check(posix_spawn_file_actions_adddup2(&_actions, program, worker::ProgramDescriptor));
		check(posix_spawn_file_actions_addclosefrom_np(&_actions, worker::DescriptorsEnd));

		// This process blocks signals for the thread that waits for them, and a program inherits that
		sigset_t none;
		sigset_t all;
		sigemptyset(&none);
		sigfillset(&all);
		sigdelset(&all, SIGKILL);
		sigdelset(&all, SIGSTOP);
		check(posix_spawnattr_setsigmask(&_attributes, &none));
		check(posix_spawnattr_setsigdefault(&_attributes, &all));
		// A session of its own: Ctrl-C in the terminal of the daemon is not for workers
		check(posix_spawnattr_setflags(&_attributes,
									   POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSID));

		return _error;
	}

	posix_spawn_file_actions_t const* actions() const noexcept { return &_actions; }
	posix_spawnattr_t const*		  attributes() const noexcept { return &_attributes; }

private:
	void check(int error) noexcept {
		if (_error == 0) {
			_error = error;
		}
	}

	posix_spawn_file_actions_t _actions{};
	posix_spawnattr_t		   _attributes{};
	int						   _error;
	bool					   _isMade{false};
};

/// A copy that is not one of those that the worker gets: to make these would close it.
Descriptor
duplicateAbove(int fd) noexcept {
	return Descriptor{::fcntl(fd, F_DUPFD_CLOEXEC, worker::DescriptorsEnd)};
}

}  // anonymous namespace


WorkerProcesses::~WorkerProcesses() = default;


gpud::Result<WorkerProcess>
WorkerProcesses::start(StartRequest const& request) {
	auto const socket  = duplicateAbove(request.socket);
	auto const memory  = duplicateAbove(request.memory);
	auto const program = duplicateAbove(request.program);
	if (!socket.isOpen() || !memory.isOpen() || !program.isOpen()) {
		return makeErrno("worker:descriptors");
	}

	auto settings = SpawnSettings{};
	if (auto const error = settings.prepare(socket.get(), memory.get(), program.get()); error != 0) {
		return makeCode(error, "worker:settings");
	}

	auto	   name		 = std::string{WorkerName};
	auto	   backend	 = std::string{request.backend};
	auto	   device	 = std::to_string(uint32{request.device});
	auto	   room		 = std::string{_room.isConfined ? worker::Confined : worker::NotConfinedArgument};
	auto const arguments = std::array<char*, 5>{name.data(), backend.data(), device.data(), room.data(), nullptr};

	// Nothing of the daemon's. Drivers keep what they have compiled, and some compile in files
	auto	   programs	 = std::string{"PATH=/usr/bin:/bin"};
	auto	   home		 = "HOME=" + _room.directory;
	auto	   cache	 = "XDG_CACHE_HOME=" + _room.directory;
	auto	   temporary = "TMPDIR=" + _room.directory;
	auto	   ofPocl	 = "POCL_CACHE_DIR=" + _room.directory + "/pocl";
	auto const environment =
		std::array<char*, 6>{programs.data(), cache.data(), home.data(), temporary.data(), ofPocl.data(), nullptr};
	auto const path = "/proc/self/fd/" + std::to_string(worker::ProgramDescriptor);

	auto	   process = WorkerProcess{};
	auto const error   = posix_spawn(&process.id, path.c_str(), settings.actions(), settings.attributes(),
									 arguments.data(), environment.data());
	if (error != 0) {
		return makeCode(error, "worker:start");
	}

	// Nobody else reaps it, so the number still means this process
	process.handle = Descriptor{static_cast<int>(::syscall(SYS_pidfd_open, process.id, 0))};
	if (!process.handle.isOpen()) {
		auto const reason = errno;
		::kill(process.id, SIGKILL);
		while (::waitpid(process.id, nullptr, 0) < 0 && errno == EINTR) {}
		return makeCode(reason, "worker:pidfd");
	}

	return Ok(mv(process));
}


void
WorkerProcesses::kill(WorkerProcess const& process) noexcept {
	::syscall(SYS_pidfd_send_signal, process.handle.get(), SIGKILL, nullptr, 0);
}


Optional<WorkerExit>
WorkerProcesses::reap(WorkerProcess const& process) noexcept {
	// Others that it has started would stay, with what they have of the GPU. They are in its group, unless they have
	// left that. Its number belongs to nobody else, as long as it was not reaped
	::kill(-process.id, SIGKILL);

	auto info	= siginfo_t{};
	auto result = 0;
	do {
		result = ::waitid(ByDescriptor, static_cast<id_t>(process.handle.get()), &info, WEXITED | WNOHANG);
	} while (result != 0 && errno == EINTR);

	if (result != 0) {  // Somebody else has reaped it
		return Optional<WorkerExit>{WorkerExit{.wasKilled = false, .status = -1}};
	}
	if (info.si_pid == 0) {
		return none;
	}

	return Optional<WorkerExit>{WorkerExit{.wasKilled = info.si_code != CLD_EXITED, .status = info.si_status}};
}


gpud::Result<std::string>
gpud::findWorkerProgram() {
	auto	   path = std::array<char, PATH_MAX>{};
	auto const size = ::readlink("/proc/self/exe", path.data(), path.size());
	if (size < 0) {
		return makeErrno("worker:find");
	}
	if (static_cast<size_t>(size) == path.size()) {
		return makeCode(ENAMETOOLONG, "worker:find");
	}

	auto const program = std::string{path.data(), static_cast<size_t>(size)};

	return Ok(program.substr(0, program.rfind('/')) + WorkerFolder + WorkerName);
}


gpud::Result<Descriptor>
gpud::openWorkerProgram(std::string const& path) {
	auto file = Descriptor{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
	if (!file.isOpen()) {
		return makeErrno("worker:open");
	}
	if (::faccessat(file.get(), "", X_OK, AT_EMPTY_PATH | AT_EACCESS) != 0) {
		return makeErrno("worker:open");
	}

	return Ok(mv(file));
}
