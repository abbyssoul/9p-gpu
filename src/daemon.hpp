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
#include "memoryGuard.hpp"
#include "signals.hpp"
#include "supervisor.hpp"
#include "threadPool.hpp"
#include "workerProcess.hpp"

#include <apsio/server.hpp>

#include <kasofs/vfs.hpp>
#include <solace/memoryManager.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>


namespace gpud {

/**
 * A server for GPU shares belonging to the user that runs it. Refuses to run as root.
 *
 * The thread that calls run is that of the server, and does nothing else. Another thread waits for signals, and on
 * SIGTERM or SIGINT ends all contexts, and then stops the server.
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
		Check  //!< Find mistakes only, devices and certificates included: no client can connect
	};

	/// Get everything ready: check account, ask the devices, create shares, and listen.
	/// @param log Has to outlive the daemon.
	static apsio::Result<std::unique_ptr<Daemon>> make(Config const& config, Log& log, Mode mode = Mode::Serve);

	/// @param directory The only one that workers can write to. It is removed at the end.
	Daemon(PassKey, Config const& config, Log& log, User user, Mode mode, std::string const& directory);

	~Daemon();

	Daemon(Daemon const&)			  = delete;
	Daemon& operator= (Daemon const&) = delete;

	/// Serve until SIGTERM or SIGINT. SIGHUP reads the certificates again.
	/// @param signals Made before the log, and so before any thread.
	void run(Signals const& signals);

private:
	apsio::Result<void> makeSupervisor(Config const& config);
	apsio::Result<void> makeServer();
	apsio::Result<void> share(Config const& config, Share const& share);

	/// Start a worker to learn what the device has, and end it.
	struct Device {
		DeviceMemory memory{};
		std::string	 text{};
	};
	Result<Device> askDevice(Share const& share);

	apsio::Result<void> listen(Config const& config, Solace::DialString const& endpoint);

	/// Wait for signals, and look after the memory of the computer, until the server has to stop.
	void control(Signals const& signals) noexcept;

	/// Have the server's thread do something, and wait for that. It can take long if that thread has much to do.
	template <typename Function>
	void onServer(Function&& function) noexcept;

	/// Read the certificates again.
	void reload() noexcept;

	/// Look how much memory the computer has left. If it is too little, there are no new contexts, and if clients take
	/// it, some are closed. On the server's thread.
	/// @return How long to wait before the next time. None if the system does not tell.
	Solace::Optional<std::chrono::milliseconds> guardMemory() noexcept;
	void										guardContexts(Solace::uint64 available) noexcept;

	/// Give memory that was freed back to the system, on one of the threads.
	void returnMemory() noexcept;

	/// What a thread does for returnMemory.
	struct Trimming final : public apsio::Task {
		explicit Trimming(HeapTrimmer& heap) noexcept
			: trimmer{heap} {}

		void run() noexcept override { trimmer.run(); }

		HeapTrimmer& trimmer;
	};

	/// A directory that is removed at the end, with all that is in it.
	struct Scratch {
		explicit Scratch(std::string thePath) noexcept
			: path{std::move(thePath)} {}
		~Scratch();

		std::string path;
	};

	Log&		_log;
	User		_user;
	std::string _keyFile;  //!< Private key, or empty

	// Destruction order matters: the server ends before its threads and VFS, as they have its work. All of them have
	// contexts, so the supervisor comes after them.
	Solace::MemoryManager		   _memory;
	Scratch						   _scratch;
	WorkerProcesses				   _processes;
	std::unique_ptr<Supervisor>	   _supervisor;
	HeapTrimmer					   _trimmer;
	Trimming					   _trimming{_trimmer};
	kasofs::Vfs					   _vfs;
	std::optional<ThreadPool>	   _sendThreads;  //!< They encrypt and send what is large
	std::optional<ThreadPool>	   _gpuThreads;  //!< They wait for workers
	std::unique_ptr<apsio::Server> _server;

	SystemMemory						  _systemMemory;
	MemoryGuard							  _guard;
	bool								  _refusesClients{false};
	bool								  _refusesContexts{false};
	size_t								  _closedClients{0};  //!< Since that was logged
	std::chrono::steady_clock::time_point _loggedClosedAt{};

	std::binary_semaphore _isDone{0};  //!< What onServer asked for
};

}  // End of namespace gpud
#endif  // GPUD_DAEMON_HPP
