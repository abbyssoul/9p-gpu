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
 * 9p-gpud: a context, and what is known of its worker
 *	@file		gpuContext.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_GPUCONTEXT_HPP
#define GPUD_GPUCONTEXT_HPP

#include "descriptor.hpp"
#include "shareQuota.hpp"
#include "workerProcess.hpp"

#include <solace/types.hpp>

#include <chrono>
#include <mutex>
#include <semaphore>


namespace gpud {

/// The life of a worker process, as the others see it.
enum class ContextState : Solace::byte {
	Starting,
	Active,
	Ending,  //!< It was killed, and can still be stuck in the kernel. Nothing new begins
	Gone,  //!< It was reaped, and its place was given back
};

/// Why a context ended. The first reason stays.
enum class EndReason : Solace::byte {
	None,
	Closed,  //!< By its client, or as the daemon ends
	KernelTimeout,
	WorkerTimeout,
	WorkerExit,
	Protocol,
};

/// Name of a reason, as in the file "status".
auto nameOf(EndReason reason) noexcept -> Solace::StringLiteral;

/// The error that operations get in a context that ended for this reason.
auto errorFor(EndReason reason) noexcept -> Solace::Error;


/// Sizes of a device, as the worker tells them.
struct DeviceMemory {
	Solace::uint64 total{0};
	Solace::uint64 largestBuffer{0};
};


/**
 * A context, which is a worker process. Any thread can use it, but only the supervisor finishes what was begun.
 *
 * Who wants to use it has a shared_ptr. The supervisor has one too until the process was reaped. All descriptors belong
 * to this, and are only closed with the last reference: so none that is in use can become another file.
 */
class GpuContext final {
	struct PassKey {
		explicit PassKey() = default;
	};

public:
	struct Settings {
		Solace::uint32 id{0};  //!< For the log
		char const*	   backend{nullptr};  //!< It has to stay valid until the context was started
		Solace::uint16 device{0};
		Solace::uint64 sharedBytes{0};  //!< Size of the shared memory
	};

	GpuContext(PassKey, class Supervisor& supervisor, Settings const& settings, ShareQuota::Place&& place,
			   Descriptor&& socket, Descriptor&& workerSocket, Descriptor&& memory) noexcept;

	GpuContext(GpuContext const&)			  = delete;
	GpuContext& operator= (GpuContext const&) = delete;

	/**
	 * End it: kill the process, and have the supervisor do the rest. This does not wait or allocate. Any thread can
	 * call it at any time, and again.
	 */
	void end(EndReason reason) noexcept;

	ContextState   state() const noexcept;
	EndReason	   reason() const noexcept;  //!< None, as long as it was not ended
	DeviceMemory   deviceMemory() const noexcept;  //!< Zeros until it is active
	pid_t		   processId() const noexcept;  //!< Less than 0 if there was none
	Solace::uint32 id() const noexcept { return _settings.id; }

private:
	friend class Supervisor;

	using Clock = std::chrono::steady_clock;

	enum class Process : Solace::byte {
		None,  //!< Nobody has asked for one, or it could not be started
		Spawning,  //!< A thread is about to start it
		Exists,
		Reaped,
	};

	class Supervisor& _supervisor;
	Settings const	  _settings;
	Descriptor const  _socket;
	Descriptor		  _workerSocket;  //!< End of the worker. Only the thread that starts it uses this
	Descriptor const  _memory;
	Clock::time_point _madeAt{Clock::now()};

	/// Nobody waits, or makes a system call, while holding it.
	mutable std::mutex _mutex{};
	ContextState	   _state{ContextState::Starting};
	EndReason		   _reason{EndReason::None};
	Process			   _processState{Process::None};
	WorkerProcess	   _process{};  //!< It does not change any more once it exists
	DeviceMemory	   _deviceMemory{};

	std::binary_semaphore _isStarted{0};  //!< The supervisor releases it once: it is active, or has ended

	/// For the thread of the supervisor alone.
	struct Supervised {
		bool			  isWatched{false};  //!< Its descriptors were given to epoll
		bool			  isStartAnswered{false};
		bool			  isFinished{false};  //!< Nobody waits for it any more
		bool			  hasExited{false};  //!< Its process, which was not reaped yet
		bool			  isStuck{false};  //!< It did not end in time, and that was said
		Clock::time_point finishedAt{};
		ShareQuota::Place place;
	} _supervised;

	// With the mutex of the supervisor
	GpuContext* _nextToLookAt{nullptr};
	bool		_isToLookAt{false};
	bool		_isListed{false};
};

}  // End of namespace gpud
#endif  // GPUD_GPUCONTEXT_HPP
