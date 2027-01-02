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
 * 9p-gpud: the processes of workers
 *	@file		workerProcess.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_WORKERPROCESS_HPP
#define GPUD_WORKERPROCESS_HPP

#include "descriptor.hpp"

#include <solace/error.hpp>
#include <solace/optional.hpp>
#include <solace/result.hpp>
#include <solace/types.hpp>

#include <string>

#include <sys/types.h>


namespace gpud {

template <typename T>
using Result = Solace::Result<T, Solace::Error>;


/// A process that was started, and was not reaped yet.
struct WorkerProcess {
	pid_t	   id{-1};  //!< For people. To use it for a signal could hit another process, once this one was reaped
	Descriptor handle{};  //!< A pidfd
};


/// How a process ended.
struct WorkerExit {
	bool wasKilled{false};  //!< By a signal
	int	 status{0};  //!< Number of the signal, or exit code. Less than 0 if nobody knows
};


/// The system calls for processes. It is an interface so that a test can have a process that does not end.
class WorkerProcesses {
public:
	struct StartRequest {
		int			   program{-1};  //!< File to run, as openWorkerProgram returns it
		int			   socket{-1};
		int			   memory{-1};
		char const*	   backend{nullptr};
		Solace::uint16 device{0};
	};

	/// What all workers have in common.
	struct Room {
		std::string directory{"/nonexistent"};  //!< The only one that they can write to, as an absolute path
		bool		isConfined{false};  //!< See confineProcess
	};

	WorkerProcesses() = default;
	explicit WorkerProcesses(Room room)
		: _room{std::move(room)} {}

	virtual ~WorkerProcesses();

	/// Start a worker. It gets these descriptors, and nothing else of this process. It can be called on any thread.
	virtual auto start(StartRequest const& request) -> Result<WorkerProcess>;

	/// Send SIGKILL. This does not wait, and does no harm if the process has ended.
	virtual void kill(WorkerProcess const& process) noexcept;

	/// Reap a process if it has ended. This does not wait. @return None if it still exists.
	virtual auto reap(WorkerProcess const& process) noexcept -> Solace::Optional<WorkerExit>;

private:
	Room _room{};
};


/// Path of the worker: always the same, relative to the program of this process.
auto findWorkerProgram() -> Result<std::string>;

/// Open a program to run it from now on, even if the file is replaced meanwhile.
auto openWorkerProgram(std::string const& path) -> Result<Descriptor>;

}  // End of namespace gpud
#endif  // GPUD_WORKERPROCESS_HPP
