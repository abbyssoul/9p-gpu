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
/*******************************************************************************
 * 9p-gpud: the server daemon
 *	@file		daemon.hpp
 *	@brief		Serves synthetic GPU shares over 9P as a configuration says.
 ******************************************************************************/
#pragma once
#ifndef GPUD_DAEMON_HPP
#define GPUD_DAEMON_HPP

#include "config.hpp"
#include "log.hpp"
#include "signals.hpp"
#include "threadPool.hpp"

#include <apsio/server.hpp>

#include <kasofs/vfs.hpp>
#include <solace/memoryManager.hpp>
#include <solace/optional.hpp>

#include <memory>
#include <optional>
#include <string>

#include <sys/types.h>


namespace gpud {

/**
 * A server for GPU shares belonging to the user that runs it. Refuses to run as root.
 *
 * The thread that calls run is that of the server, and does nothing else. Another thread waits for signals and stops
 * the server on SIGTERM or SIGINT.
 */
class Daemon final {
private:
	struct PassKey {
		explicit PassKey() = default;
	};

	/// The account that runs the daemon.
	struct User {
		std::string	 name;
		kasofs::User ids;
	};

public:
	enum class Mode {
		Serve,
		Check  //!< Validate configuration and environment without listening
	};

	/// Get everything ready: check account, create shares, and listen.
	/// @param log Has to outlive the daemon.
	/// @param effectiveUid Override of geteuid(), for unit tests.
	static apsio::Result<std::unique_ptr<Daemon>> make(Config const& config, Log& log, Mode mode = Mode::Serve,
													   Solace::Optional<uid_t> effectiveUid = Solace::none);

	Daemon(PassKey, Config const& config, Log& log, User user, Mode mode);

	~Daemon();

	Daemon(Daemon const&)			  = delete;
	Daemon& operator= (Daemon const&) = delete;

	/// Serve until SIGTERM or SIGINT.
	/// @param signals Made before the log, and so before any thread.
	void run(Signals const& signals);

private:
	apsio::Result<void> makeServer();
	apsio::Result<void> share(Share const& share);
	apsio::Result<void> listen(Config const& config, Solace::DialString const& endpoint);

	/// Wait for signals until the server has to stop.
	void control(Signals const& signals) noexcept;

	Log& _log;
	User _user;

	// Destruction order matters: the server ends before its threads, VFS, and memory manager.
	Solace::MemoryManager		   _memory;
	kasofs::Vfs					   _vfs;
	std::optional<ThreadPool>	   _gpuThreads;
	std::unique_ptr<apsio::Server> _server;
};

}  // End of namespace gpud
#endif  // GPUD_DAEMON_HPP
