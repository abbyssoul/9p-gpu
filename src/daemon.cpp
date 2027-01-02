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
#include "daemon.hpp"

#include "confinement.hpp"
#include "gpuFs.hpp"
#include "serviceManager.hpp"
#include "shareQuota.hpp"

#include <solace/output_utils.hpp>
#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <sstream>
#include <thread>
#include <utility>  // std::exchange

#include <pwd.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using namespace Solace;
using namespace gpud;


namespace {

/// Fids of one client.
constexpr uint32 MaxFids = 4096;

/// Open files of one context while it starts: two sockets, the shared memory, and the process.
constexpr uint64 FilesOfContext = 4;

/// Open files of the daemon itself, generously: sockets, the log, and events. And up to 32 pipes that libapsio keeps
/// for large reads.
constexpr uint64 OwnFiles = 32 + 2 * 32;

constexpr uint64 MiB = 1024 * 1024;


std::string
toString(StringView text) {
	return {text.data(), text.size()};
}


template <typename T>
std::string
describe(T const& value) {
	auto text = std::ostringstream{};
	text << value;
	return text.str();
}

/// Allow as many open files as an administrator permits.
uint64
allowManyFiles() noexcept {
	rlimit limit;
	if (getrlimit(RLIMIT_NOFILE, &limit) != 0) {
		return RLIM_INFINITY;
	}

	auto const allowed = limit.rlim_cur;
	limit.rlim_cur	   = limit.rlim_max;

	return setrlimit(RLIMIT_NOFILE, &limit) == 0 ? limit.rlim_cur : allowed;
}

/// Whoever can read the key can pretend to be this server.
apsio::Result<void>
checkKeyFile(std::string const& path, Log& log) {
	struct stat status;
	if (::stat(path.c_str(), &status) != 0) {
		auto const error = errno;
		log.error("Can not use the key '{}': {}", path, std::generic_category().message(error));
		return makeSystemError(error, "tls-key");
	}
	if (status.st_mode & S_IRWXO) {
		log.error("The key '{}' is accessible to everybody: use chmod to protect it", path);
		return makeError(GenericError::PERM, "tls-key");
	}

	return Ok();
}

/// Remove the socket of a daemon that was killed. One that somebody listens on, or another kind of file, stays.
void
removeStaleSocket(StringView path) noexcept {
	sockaddr_un address{};
	struct stat status;
	if (path.size() >= sizeof(address.sun_path)) {
		return;
	}
	address.sun_family = AF_UNIX;
	std::ranges::copy(path, address.sun_path);
	if (lstat(address.sun_path, &status) != 0 || !S_ISSOCK(status.st_mode)) {
		return;
	}

	auto const fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		return;
	}
	if (::connect(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) != 0 && errno == ECONNREFUSED) {
		::unlink(address.sun_path);
	}
	::close(fd);
}

/// Accept only the user that runs the daemon. A certificate tells who it is, or for a Unix socket the kernel.
apsio::Result<apsio::Auth::Policy>
makePolicy(std::string const& userName, bool isLocal) {
	auto strategy = std::unique_ptr<apsio::Auth::Strategy>{};
	if (isLocal) {
		strategy = std::make_unique<apsio::Auth::PeerCredentials>(apsio::Auth::PeerCredentials::Root::Anyone);
	} else {
		strategy = std::make_unique<apsio::Auth::CertificateUsers>();
	}
	auto rules = makeArrayOf<apsio::Auth::Policy::ACL>(
		apsio::Auth::Policy::ACL{{StringView{userName.data(), userName.size()}, "*"}, mv(strategy)});
	if (!rules) {
		return rules.moveError();
	}

	return Ok(apsio::Auth::Policy{rules.moveResult()});
}

apsio::TlsConfig
toTlsConfig(Config const& config) {
	auto const& files = config.tls;

	return apsio::TlsConfig{
		.certificateChainFile = toString(files.certificate),
		.privateKeyFile		  = toString(files.key),
		.userAuthoritiesFile  = toString(files.userAuthorities),
		.userDomain			  = toString(files.userDomain),
		.revocationListFile	  = toString(files.revoked),
		.pinnedKeysFile		  = toString(files.pinnedKeys),
		.usesKernel			  = !config.usesKernelTls || *config.usesKernelTls,
	};
}

/// Threads of one kind. A check serves nobody.
uint16
countThreads(Daemon::Mode mode, Optional<uint16> const& wanted, uint16 byDefault) noexcept {
	if (mode == Daemon::Mode::Check) {
		return 0;
	}

	return wanted ? *wanted : byDefault;
}

/// Make a directory for workers. It is empty, so that they can use all that they find there.
/// @return Its path, or an empty one.
std::string
makeScratch() {
	auto const* const wanted = std::getenv("TMPDIR");  // NOLINT: there are no threads yet
	auto			  path	 = std::string{wanted && wanted[0] == '/' ? wanted : "/tmp"} + "/9p-gpud-XXXXXX";

	return ::mkdtemp(path.data()) ? path : std::string{};
}

uint64
reserveOf(Config const& config, uint64 total) noexcept {
	return config.reserveMiB ? *config.reserveMiB * MiB : MemoryGuard::defaultReserve(total);
}


/// Name of a device, from what a worker says about it.
std::string
nameIn(std::string const& deviceText) {
	constexpr auto Key	 = std::string_view{"name: "};
	auto const	   begin = deviceText.starts_with(Key) ? 0 : deviceText.find("\nname: ");
	if (begin == std::string::npos) {
		return "unknown";
	}
	auto const value = deviceText.find(Key, begin) + Key.size();

	return deviceText.substr(value, deviceText.find('\n', value) - value);
}


/// On some GPUs, a kernel of somebody else stops all transfers until its own limit. Nobody loses a context for that.
Supervisor::Limits
limitsFor(Config const& config) noexcept {
	auto const command = std::chrono::milliseconds{config.kernelTimeoutMs};

	return {.request = command + std::chrono::seconds{10},
			.command = command,
			.build	 = std::chrono::milliseconds{config.buildTimeoutMs}};
}

}  // anonymous namespace


Daemon::Daemon(PassKey, Config const& config, Log& log, User user, Mode mode, std::string const& directory)
	: _log{log}
	, _user{mv(user)}
	, _keyFile{toString(config.tls.key)}
	, _memory{MemoryManager::size_type{config.memoryMiB} * 1024 * 1024}
	, _scratch{directory}
	, _processes{{.directory = _scratch.path, .isConfined = config.confinesWorkers}}
	, _vfs{kasofs::User{0, 0}, kasofs::FilePermissions{0755}}  // Nobody attaches as root, so only startup writes here
	, _guard{reserveOf(config, _systemMemory.total())} {
	if (auto const count = countThreads(mode, config.gpuThreads, Config::DefaultGpuThreads); count > 0) {
		_gpuThreads.emplace(count);
	}
	if (auto const count = countThreads(mode, config.sendThreads, Config::DefaultSendThreads); count > 0) {
		_sendThreads.emplace(count);
	}
}


Daemon::~Daemon() = default;


/// All workers are gone. What can not be removed stays, as nobody would read an error.
Daemon::Scratch::~Scratch() {
	auto error = std::error_code{};
	std::filesystem::remove_all(path, error);
}


apsio::Result<void>
Daemon::makeSupervisor(Config const& config) {
	auto program = findWorkerProgram().then(openWorkerProgram);
	if (!program) {
		_log.error("There is no program for workers: {}. It has to be in ../libexec/9p-gpu of the daemon's program",
				   describe(program.getError()));
		return program.moveError();
	}
	auto supervisor = Supervisor::make(program.moveResult(), limitsFor(config), _processes, &_log);
	if (!supervisor) {
		_log.error("Can not look after workers: {}", describe(supervisor.getError()));
		return supervisor.moveError();
	}
	_supervisor = supervisor.moveResult();

	return Ok();
}


apsio::Result<void>
Daemon::makeServer() {
	auto const workers = apsio::Workers{
		.files = _gpuThreads ? &*_gpuThreads : nullptr,
		.sends = _sendThreads ? &*_sendThreads : nullptr,
	};
	auto server = apsio::Server::make(_vfs, _memory, workers, &_log);
	if (!server) {
		_log.error("Can not make a server: {}", describe(server.getError()));
		return server.moveError();
	}
	_server = server.moveResult();

	return Ok();
}


apsio::Result<std::unique_ptr<Daemon>>
Daemon::make(Config const& config, Log& log, Mode mode) {
	auto const uid = ::geteuid();
	if (uid == 0) {
		log.error("Run it as an unprivileged user, not as root");
		return makeError(GenericError::PERM, "user");
	}

	auto const* const account = getpwuid(uid);  // NOLINT(runtime/threadsafe_fn): there are no threads yet
	if (!account) {
		log.error("User {} has no account here", uid);
		return makeError(GenericError::PERM, "user");
	}

	auto const mostFiles = allowManyFiles();
	auto const contexts	 = uint64{config.shares.size()} * config.maxContexts;
	if (mode == Mode::Serve && OwnFiles + config.maxClients + contexts * FilesOfContext > mostFiles) {
		log.error("There can not be {} clients and {} contexts with only {} open files: raise that limit, or lower "
				  "'max-clients' or 'max-contexts'",
				  config.maxClients, contexts, mostFiles);
		return makeError(GenericError::MFILE, "max-clients");
	}

	if (config.confinesWorkers) {
		// It runs as the same user, so it could read the keys in the memory of this process
		::prctl(PR_SET_DUMPABLE, 0);
		auto const version = landlockVersion();
		if (version == 0) {
			log.error("This kernel has no Landlock, so code of clients could read all files of this user. With "
					  "'worker-confinement: no', that is accepted");
			return makeError(GenericError::PERM, "worker-confinement");
		}
		if (version < 6) {
			log.warning("Landlock of this kernel has version {}. Before 6, workers can send signals to this process{}",
						version, version < 4 ? ", and connect to other computers" : "");
		}
	} else {
		log.warning("Workers are not confined: code of clients can read all files of this user");
	}

	auto directory = makeScratch();
	if (directory.empty()) {
		log.error("Can not make a directory for workers in the one for temporary files: {}",
				  std::generic_category().message(errno));
		return makeError(GenericError::IO, "worker:directory");
	}
	auto daemon = std::make_unique<Daemon>(PassKey{}, config, log,
										   User{account->pw_name, kasofs::User{account->pw_uid, account->pw_gid}}, mode,
										   mv(directory));
	if (auto made = daemon->makeSupervisor(config); !made) {
		return made.moveError();
	}
	if (auto made = daemon->makeServer(); !made) {
		return made.moveError();
	}

	for (auto const& item : config.shares) {
		if (auto shared = daemon->share(config, item); !shared) {
			return shared.moveError();
		}
	}

	for (auto endpoint : config.endpoints) {
		if (mode == Mode::Check) {
			if (endpoint.protocol != apsio::kProtocolTLS) {
				continue;
			}
			// The real address may be in use, by the daemon that is to be restarted
			endpoint.address = StringLiteral{"127.0.0.1"};
			endpoint.service = StringLiteral{"0"};
		}
		if (auto listening = daemon->listen(config, endpoint); !listening) {
			return listening.moveError();
		}
	}

	return Ok(mv(daemon));
}


gpud::Result<Daemon::Device>
Daemon::askDevice(Share const& share) {
	auto const backend = toString(share.backend);
	auto const quota   = std::make_shared<ShareQuota>(1, 0);
	auto	   made	   = _supervisor->makeContext({.backend = backend.c_str(), .device = share.device},
												  ShareQuota::takePlace(quota).move());
	if (!made) {
		return made.moveError();
	}

	auto const context = made.moveResult();
	if (auto started = _supervisor->start(*context); !started) {
		return started.moveError();
	}
	auto const memory = context->deviceMemory();
	auto	   text	  = context->deviceText();
	context->end(EndReason::Closed);
	if (!text) {
		return text.moveError();
	}

	return Ok(Device{memory, text.moveResult()});
}


apsio::Result<void>
Daemon::share(Config const& config, Share const& share) {
	auto const name	  = toString(share.name);
	auto const device = toString(share.backend) + ':' + std::to_string(uint32{share.device});

	auto asked = askDevice(share);
	if (!asked) {
		_log.error("Can not use {} for '{}': {}", device, name, describe(asked.getError()));
		return asked.moveError();
	}
	auto const memory = (*asked).memory;
	auto const limit  = config.vramMiB ? *config.vramMiB * MiB : memory.total;
	if (limit > memory.total) {  // It would limit nothing
		_log.error("'vram-mib' is {}, but {} for '{}' only has {}", *config.vramMiB, device, name, memory.total / MiB);
		return makeError(GenericError::INVAL, "vram-mib");
	}

	auto const perContext = config.vramPerContextMiB ? *config.vramPerContextMiB * MiB : limit;
	if (perContext > limit) {
		_log.error("'vram-per-context-mib' is {}, but all contexts of '{}' together only have {}",
				   *config.vramPerContextMiB, name, limit / MiB);
		return makeError(GenericError::INVAL, "vram-per-context-mib");
	}

	auto shared =
		GpuFS::make(*_supervisor,
					{
						.backend		= toString(share.backend),
						.device			= share.device,
						.memory			= memory,
						.deviceText		= (*asked).text,
						.vramLimit		= limit,
						.vramPerContext = config.vramPerContextMiB ? perContext : 0,  // Errors name the one that is set
						.maxContexts	= config.maxContexts,
						.maxBuffers		= config.maxBuffers,
						.maxPrograms	= config.maxPrograms,
						.maxQueues		= config.maxQueues,
						.sharedBytes	= config.stagingMiB * MiB,
						.owner			= _user.ids,
					})
			.then([this](std::unique_ptr<GpuFS>&& driver) { return _vfs.registerFilesystem(mv(driver)); })
			.then([&](kasofs::VfsId id) { return _vfs.mount(_vfs.rootId(), share.name, id); });
	if (!shared) {
		_log.error("Can not share '{}': {}", name, describe(shared.getError()));
		return shared.moveError();
	}
	_log.info("Sharing {} ({}) as '{}': {} of its {} MiB, for up to {} contexts", device, nameIn((*asked).text), name,
			  limit / MiB, memory.total / MiB, config.maxContexts);

	return Ok();
}


apsio::Result<void>
Daemon::listen(Config const& config, DialString const& endpoint) {
	auto const isLocal = endpoint.protocol == kProtocolUnix;
	auto	   policy  = makePolicy(_user.name, isLocal);
	if (!policy) {
		return policy.moveError();
	}

	apsio::Server::Config settings{};
	settings.authPolicy		= policy.moveResult();
	settings.maxConnections = config.maxClients;
	settings.maxFids		= MaxFids;
	settings.logsMessages	= config.logLevel == apsio::LogLevel::Debug;
	if (isLocal) {
		removeStaleSocket(endpoint.address);
	} else {
		if (auto checked = checkKeyFile(_keyFile, _log); !checked) {
			return checked;
		}
		settings.tls = toTlsConfig(config);
	}

	auto listening = _server->listen(endpoint, mv(settings));
	if (!listening) {
		_log.error("Can not listen on '{}': {}", describe(endpoint), describe(listening.getError()));
	}

	return listening;
}


void
Daemon::run(Signals const& signals) {
	_log.info("Serving GPU shares for '{}'", _user.name);

	if (_guard.reserve() > 0 && !_systemMemory.available()) {
		_log.warning("Can not see how much memory is left. If it runs out, this can be ended with all clients");
	}

	auto controller = std::thread{[&]() noexcept { control(signals); }};
	notifyServiceManager("READY=1");
	_server->run();
	controller.join();
}


void
Daemon::control(Signals const& signals) noexcept {
	using Clock = std::chrono::steady_clock;

	auto lookAt = _guard.reserve() > 0 ? Optional<Clock::time_point>{Clock::now()} : none;
	while (true) {
		auto const signal = signals.wait(lookAt ? Optional<std::chrono::nanoseconds>{*lookAt - Clock::now()} : none);
		if (!signal) {
			if (lookAt && Clock::now() >= *lookAt) {
				auto pause = Optional<std::chrono::milliseconds>{};
				onServer([&]() noexcept { pause = guardMemory(); });
				lookAt = pause ? Optional<Clock::time_point>{Clock::now() + *pause} : none;
			}
			continue;
		}
		if (*signal == SIGHUP) {
			reload();
			continue;
		}
		_log.info("Stopping");
		notifyServiceManager("STOPPING=1");
		_supervisor->stop();  // First: the server waits for its threads, and those can wait for workers
		_server->stop();
		return;
	}
}


template <typename Function>
void
Daemon::onServer(Function&& function) noexcept {
	struct Call final : public apsio::Task {
		Call(Function& toCall, std::binary_semaphore& toTell) noexcept
			: function{toCall}
			, isDone{toTell} {}

		void run() noexcept override {
			function();
			isDone.release();  // This can be gone now
		}

		Function&			   function;
		std::binary_semaphore& isDone;
	};

	auto call = Call{function, _isDone};
	_server->post(call);  // Only the thread that calls this stops the server, so it still runs
	_isDone.acquire();
}


Optional<std::chrono::milliseconds>
Daemon::guardMemory() noexcept {
	auto const available = _systemMemory.available();
	if (!available) {
		return none;
	}

	auto const decision = _guard.decide(*available, _server->clientCount());
	auto const leftMiB	= *available / (1024 * 1024);
	if (decision.refusesClients != _refusesClients) {
		_refusesClients = decision.refusesClients;
		_server->refuseClients(_refusesClients);
		if (_refusesClients) {
			_log.warning("The system has only {} MiB of memory left: no more clients than {} for now", leftMiB,
						 _server->clientCount());
		} else {
			_log.info("The system has {} MiB of memory left: accepting clients again", leftMiB);
		}
	}

	guardContexts(*available);

	_closedClients += _server->shedClients(decision.clientsToClose);
	if (_refusesClients) {
		returnMemory();
	}

	auto const now = std::chrono::steady_clock::now();
	if (_closedClients > 0 && now - _loggedClosedAt >= std::chrono::seconds{1}) {
		_log.warning("Closed the connections of {} clients to get memory back. {} MiB were left, {} clients are",
					 std::exchange(_closedClients, 0), leftMiB, _server->clientCount());
		_loggedClosedAt = now;
	}

	return decision.nextLook;
}


void
Daemon::guardContexts(uint64 available) noexcept {
	auto const least = _refusesContexts ? _guard.reserve() + _guard.reserve() / 2 : _guard.reserve();
	if ((available < least) == _refusesContexts) {
		return;
	}
	_refusesContexts = !_refusesContexts;
	_supervisor->refuseContexts(_refusesContexts);
	if (_refusesContexts) {
		_log.warning("The system has only {} MiB of memory left: no new contexts for now", available / MiB);
	} else {
		_log.info("The system has {} MiB of memory left: there can be new contexts again", available / MiB);
	}
}


void
Daemon::returnMemory() noexcept {
	if (!_trimmer.begin(HeapTrimmer::Clock::now())) {
		return;
	}
	_gpuThreads->execute(_trimming);  // There is only one at a time
}


void
Daemon::reload() noexcept {
	auto isReloaded = false;
	try {
		if (_keyFile.empty() || checkKeyFile(_keyFile, _log)) {
			onServer([&]() noexcept { isReloaded = _server->reloadCredentials().isOk(); });
		}
	} catch (std::exception const&) {  // No memory
	}

	if (isReloaded) {
		_log.info("Certificates were read again. Other settings need a restart");
	} else {
		_log.error("Certificates were NOT read again: the old ones stay in use");
	}
}
