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

#include <solace/output_utils.hpp>
#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <cerrno>
#include <sstream>
#include <thread>

#include <pwd.h>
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

/// Accept only the user that runs the daemon, verified by Unix socket peer credentials.
apsio::Result<apsio::Auth::Policy>
makePolicy(std::string const& userName) {
	auto strategy = std::make_unique<apsio::Auth::PeerCredentials>(apsio::Auth::PeerCredentials::Root::Anyone);
	auto rules	  = makeArrayOf<apsio::Auth::Policy::ACL>(
		apsio::Auth::Policy::ACL{{StringView{userName.data(), userName.size()}, "*"}, mv(strategy)});
	if (!rules) {
		return rules.moveError();
	}

	return Ok(apsio::Auth::Policy{rules.moveResult()});
}

uint16
countThreads(Config const& config, Daemon::Mode mode) noexcept {
	if (mode == Daemon::Mode::Check) {
		return 0;
	}

	return config.gpuThreads ? *config.gpuThreads : Config::DefaultGpuThreads;
}

}  // anonymous namespace


Daemon::Daemon(PassKey, Config const& config, Log& log, User user, Mode mode)
	: _log{log}
	, _user{mv(user)}
	, _memory{MemoryManager::size_type{config.memoryMiB} * 1024 * 1024}
	, _vfs{kasofs::User{0, 0}, kasofs::FilePermissions{0755}}  // Nobody attaches as root, so only startup writes here
{
	if (auto const count = countThreads(config, mode); count > 0) {
		_gpuThreads.emplace(count);
	}
}


Daemon::~Daemon() = default;


apsio::Result<void>
Daemon::makeServer() {
	auto const workers = apsio::Workers{
		.files = _gpuThreads ? &*_gpuThreads : nullptr,
		.sends = nullptr,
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
Daemon::make(Config const& config, Log& log, Mode mode, Optional<uid_t> effectiveUid) {
	auto const uid = effectiveUid ? *effectiveUid : ::geteuid();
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
	if (mode == Mode::Serve && config.maxClients >= mostFiles) {
		log.error("There can not be {} clients with only {} open files: raise that limit, or lower 'max-clients'",
				  config.maxClients, mostFiles);
		return makeError(GenericError::MFILE, "max-clients");
	}

	auto daemon = std::make_unique<Daemon>(
		PassKey{}, config, log, User{account->pw_name, kasofs::User{account->pw_uid, account->pw_gid}}, mode);
	if (auto made = daemon->makeServer(); !made) {
		return made.moveError();
	}

	for (auto const& item : config.shares) {
		if (auto shared = daemon->share(item); !shared) {
			return shared.moveError();
		}
	}

	if (mode == Mode::Serve) {
		for (auto const& endpoint : config.endpoints) {
			if (auto listening = daemon->listen(config, endpoint); !listening) {
				return listening.moveError();
			}
		}
	}

	return Ok(mv(daemon));
}


apsio::Result<void>
Daemon::share(Share const& share) {
	// Step 1 exposes an empty directory per configured share. GpuFS replaces this in Step 3.
	auto created = _vfs.createDirectory(_vfs.rootId(), share.name, kasofs::User{0, 0}, kasofs::FilePermissions{0555});
	if (!created) {
		_log.error("Can not share '{}': {}", std::string{share.name.data(), share.name.size()},
				   describe(created.getError()));
		return created.moveError();
	}

	return Ok();
}


apsio::Result<void>
Daemon::listen(Config const& config, DialString const& endpoint) {
	auto policy = makePolicy(_user.name);
	if (!policy) {
		return policy.moveError();
	}

	removeStaleSocket(endpoint.address);

	apsio::Server::Config settings{};
	settings.authPolicy		= policy.moveResult();
	settings.maxConnections = config.maxClients;
	settings.maxFids		= MaxFids;
	settings.logsMessages	= config.logLevel == apsio::LogLevel::Debug;

	auto listening = _server->listen(endpoint, mv(settings));
	if (!listening) {
		_log.error("Can not listen on '{}': {}", describe(endpoint), describe(listening.getError()));
	}

	return listening;
}


void
Daemon::run(Signals const& signals) {
	_log.info("Serving GPU shares for '{}'", _user.name);

	auto controller = std::thread{[&]() noexcept { control(signals); }};
	_server->run();
	controller.join();
}


void
Daemon::control(Signals const& signals) noexcept {
	while (true) {
		auto const signal = signals.wait(none);
		if (!signal) {
			continue;
		}
		if (*signal == SIGHUP) {
			_log.info("Nothing to reload");
			continue;
		}
		_log.info("Stopping");
		_server->stop();
		return;
	}
}
