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
#include "sharedMemory.hpp"
#include "workerProcess.hpp"
#include "workerProtocol.hpp"

#include <solace/memoryView.hpp>
#include <solace/mutableMemoryView.hpp>
#include <solace/optional.hpp>
#include <solace/types.hpp>

#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <semaphore>
#include <vector>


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


/// Number of a buffer in its context, from 1. It is not used again.
using BufferId	   = Solace::uint64;
using BufferAccess = worker::BufferAccess;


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
		Solace::uint32 maxBuffers{256};
		Solace::uint64 sharedBytes{worker::PlaceSize};  //!< Size of the shared memory: a multiple of worker::PlaceSize
	};

	GpuContext(PassKey, class Supervisor& supervisor, Settings const& settings, ShareQuota::Charge&& charge,
			   Descriptor&& socket, Descriptor&& workerSocket, SharedMemory&& memory);

	~GpuContext();

	GpuContext(GpuContext const&)			  = delete;
	GpuContext& operator= (GpuContext const&) = delete;

	/**
	 * End it: kill the process, and have the supervisor do the rest. This does not wait or allocate. Any thread can
	 * call it at any time, and again.
	 */
	void end(EndReason reason) noexcept;

	/**
	 * Functions that ask the worker. They wait for it, and so are not for the thread of the server. If the context ends
	 * meanwhile, they return soon, with errorFor its reason.
	 */
	///@{

	/// Make a buffer that contains zeros. Its bytes are charged before the worker is asked.
	auto allocate(Solace::uint64 bytes, BufferAccess access = BufferAccess::ReadWrite) -> Result<BufferId>;

	/// Nobody can find the buffer from now on. Its bytes are given back once the worker has freed it.
	auto free(BufferId buffer) -> Result<void>;

	/// Write all of the data, or fail. If it fails, a part can have been written.
	auto write(BufferId buffer, Solace::uint64 offset, Solace::MemoryView data) -> Result<Solace::uint64>;

	/// @return Number of bytes read: less than wanted only at the end of the buffer, and 0 past it.
	auto read(BufferId buffer, Solace::uint64 offset, Solace::MutableMemoryView dest) -> Result<Solace::uint64>;
	///@}

	/// @return Size of a buffer, or none if there is no such one.
	auto bufferSize(BufferId buffer) const noexcept -> Solace::Optional<Solace::uint64>;

	Solace::uint64 chargedBytes() const noexcept;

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

	struct Buffer {
		BufferId	   id{0};
		Solace::uint64 bytes{0};
	};

	/// A request to the worker. The thread that has taken it waits until the supervisor has answered or abandoned it.
	struct Request {
		enum class State : Solace::byte {
			Free,
			Taken,  //!< Not sent yet
			Waiting,
			Done,
			Abandoned,  //!< The context has ended
		};

		State				  state{State::Free};
		Solace::int32		  status{0};
		Solace::uint64		  number{0};
		Clock::time_point	  sentAt{};
		std::binary_semaphore isOver{0};
	};

	static constexpr size_t MaxRequests = worker::MaxRequests;
	static constexpr size_t NoPlace		= ~size_t{0};

	class Exchange;

	// For the supervisor
	bool answer(Solace::uint64 number, Solace::int32 status) noexcept;
	void abandonRequests() noexcept;

	/// How many requests wait, and since when the first of them does.
	struct Waiting {
		size_t			  count{0};
		Clock::time_point since{Clock::time_point::max()};
	};
	Waiting waiting() const noexcept;

	auto find(BufferId buffer) const noexcept -> std::vector<Buffer>::const_iterator;

	/// Errors that an operation has before it asks the worker. With the mutex.
	auto checkActive() const noexcept -> Result<void>;
	auto usableSize(BufferId buffer, Solace::StringLiteral tag) const noexcept -> Result<Solace::uint64>;

	class Supervisor&  _supervisor;
	Settings const	   _settings;
	Descriptor const   _socket;
	Descriptor		   _workerSocket;  //!< End of the worker. Only the thread that starts it uses this
	SharedMemory const _memory;
	Clock::time_point  _madeAt{Clock::now()};

	/// Nobody waits, or makes a system call, while holding it.
	mutable std::mutex _mutex{};
	ContextState	   _state{ContextState::Starting};
	EndReason		   _reason{EndReason::None};
	Process			   _processState{Process::None};
	WorkerProcess	   _process{};  //!< It does not change any more once it exists
	DeviceMemory	   _deviceMemory{};
	ShareQuota::Charge _charge;

	std::vector<Buffer> _buffers{};  //!< By number. It has room for all from the start
	Solace::uint32		_bufferCount{0};  //!< Also those that are being made or freed
	BufferId			_lastBuffer{0};

	std::array<Request, MaxRequests> _requests{};
	Solace::uint64					 _requestCount{0};  //!< So far, for their numbers
	std::vector<size_t>				 _freeRequests{};
	std::vector<size_t>				 _freePlaces{};
	std::condition_variable			 _hasRoom{};  //!< For another request, or the context has ended

	std::binary_semaphore _isStarted{0};  //!< The supervisor releases it once: it is active, or has ended

	/// For the thread of the supervisor alone.
	struct Supervised {
		bool			  isWatched{false};  //!< Its descriptors were given to epoll
		bool			  isStartAnswered{false};
		bool			  isFinished{false};  //!< Nobody waits for it any more
		bool			  hasExited{false};  //!< Its process, which was not reaped yet
		bool			  isStuck{false};  //!< It did not end in time, and that was said
		Clock::time_point finishedAt{};
	} _supervised{};

	// With the mutex of the supervisor
	GpuContext* _nextToLookAt{nullptr};
	bool		_isToLookAt{false};
	bool		_isListed{false};
};

}  // End of namespace gpud
#endif  // GPUD_GPUCONTEXT_HPP
