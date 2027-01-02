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

#include "batch.hpp"
#include "descriptor.hpp"
#include "nodeId.hpp"
#include "shareQuota.hpp"
#include "shareStats.hpp"
#include "sharedMemory.hpp"
#include "workerProcess.hpp"
#include "workerProtocol.hpp"

#include <solace/memoryView.hpp>
#include <solace/mutableMemoryView.hpp>
#include <solace/optional.hpp>
#include <solace/stringView.hpp>
#include <solace/types.hpp>

#include <array>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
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
	BuildTimeout,
};

/// Name of a reason, as in the file "status".
auto nameOf(EndReason reason) noexcept -> Solace::StringLiteral;

/// The error that operations get in a context that ended for this reason.
auto errorFor(EndReason reason) noexcept -> Solace::Error;


/// Name of the errno of an error, such as "ENOMEM", for programs that read a reply.
auto nameOf(Solace::Error const& error) noexcept -> Solace::StringLiteral;


/// Number of a buffer in its context, from 1. It is not used again.
using BufferId	   = Solace::uint64;
using BufferAccess = worker::BufferAccess;


/// Number of a program in its context, from 1. It is not used again. 0 stands for the kernels of the backend.
using ProgramId	  = Solace::uint64;
using BuildFormat = worker::BuildFormat;

enum class BuildState : Solace::byte { Unbuilt, Building, Ready, Failed };


using KernelRun		 = worker::KernelRun;
using KernelArgument = worker::KernelArgument;

/// Number of a queue in its context. The first one is 0, and is always there. It is not used again.
using QueueId = Solace::uint64;

/// What became of a batch, or of one of its commands.
struct BatchResult {
	QueueId		   queue{0};
	Solace::uint64 number{0};  //!< Of the batch in its queue
	Solace::uint64 tag{0};  //!< That it was given to run or submit with
	Solace::int32  status{0};  //!< 0, or an errno. If the context has ended, that of errorFor its reason
	Solace::uint64 submittedNs{
		0};  //!< By a clock of the device: only differences mean something. Zeros if nobody knows
	Solace::uint64 startNs{0};
	Solace::uint64 endNs{0};
};

/**
 * Learns what becomes of a context and its batches. It is called on the thread of the supervisor, if nothing else is
 * said, and must not wait, as all contexts would.
 *
 * Contexts share it, so it may not have references to them: none would ever be freed. The last context that is freed
 * can destroy it, on any thread.
 */
class ContextObserver {
public:
	virtual ~ContextObserver() = default;

	/// Called once for each context that was made, before all that is said of its batches: it is active, or has ended.
	/// If it has, GpuContext::reason tells why. That can be before Supervisor::begin has returned, or without it.
	virtual void onStarted(class GpuContext& context) noexcept = 0;

	/// Called once for each batch that was accepted. Those of a queue come in the order of their numbers. That can be
	/// before run or submit has returned.
	virtual void onFinished(class GpuContext& context, BatchResult const& result) noexcept = 0;

	/// Called before that for commands of a batch, if it has BatchHeader::Profile.
	virtual void onProfiled(class GpuContext&, BatchResult const&, Solace::uint32 /*command*/) noexcept {}

	/// Called once after the context has ended, when all is said of its batches.
	virtual void onEnded(class GpuContext&) noexcept {}

	/// Called by the thread that makes a queue, before anybody can use it, or that has freed one. This one can throw
	/// std::bad_alloc, and then there is no queue.
	virtual void onQueueMade(QueueId) {}
	virtual void onQueueFreed(QueueId) noexcept {}
};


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
		Solace::uint64 maxBytes{~Solace::uint64{0}};  //!< Of all its buffers, besides the limit of the share
		Solace::uint32 maxBuffers{256};
		Solace::uint32 maxPrograms{64};
		Solace::uint32 maxQueues{4};
		Solace::uint64 sharedBytes{
			worker::PlaceSize};  //!< Size of the shared memory: a multiple of worker::PlaceSize. Builds get one more
		std::shared_ptr<ContextObserver> observer{};  //!< Empty if nobody wants to know
		std::shared_ptr<ShareStats>		 stats{};  //!< The same
		BufferId  lastBuffer{NodeId::MaxItem};  //!< After it, no more can be made, as files have such numbers
		ProgramId lastProgram{NodeId::MaxItem};  //!< The same
		QueueId	  lastQueue{NodeId::MaxItem};
	};

	/// Most bytes of the source of a program, and of all programs together. The worker has them.
	static constexpr auto MaxSource	 = Solace::uint64{16 * 1024 * 1024};
	static constexpr auto MaxSources = 4 * MaxSource;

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
	 * Functions that ask the worker. Tags of their errors are words for the users of "ctl". They wait for it, and so
	 * are not for the thread of the server. If the context ends meanwhile, they return soon, with errorFor its reason.
	 */
	///@{

	/// Make a buffer that contains zeros. Its bytes are charged before the worker is asked.
	auto allocate(Solace::uint64 bytes, BufferAccess access = BufferAccess::ReadWrite) -> Result<BufferId>;

	/**
	 * Nobody can find the buffer from now on. Commands that were accepted before can still use it, and it is charged
	 * until the last of them has finished.
	 */
	auto free(BufferId buffer) -> Result<void>;

	/// Write all of the data, or fail. If it fails, a part can have been written.
	auto write(BufferId buffer, Solace::uint64 offset, Solace::MemoryView data) -> Result<Solace::uint64>;

	/// @return Number of bytes read: less than wanted only at the end of the buffer, and 0 past it.
	auto read(BufferId buffer, Solace::uint64 offset, Solace::MutableMemoryView dest) -> Result<Solace::uint64>;

	/**
	 * Run a kernel, after all batches that the queue has accepted before. This only waits until it is accepted. If it
	 * fails, nothing has changed.
	 * @param tag For the observer, which learns of the end. It learns nothing if this fails.
	 * @return Number of its batch: 1 for the first one in this queue, and one more for each after it.
	 */
	auto run(KernelRun const& kernel, Solace::uint64 tag, QueueId queue = 0) -> Result<Solace::uint64>;

	/**
	 * The same for a batch that has a number already, see BatchNumbers. It waits for those before it.
	 *
	 * If its number can be used, and the batch is refused with INVAL or NOENT, the queue is broken: those after it can
	 * count on its work. It is the same if it fails later. Then others fail with CANCELED until the queue is reset.
	 */
	auto submit(QueueId queue, Solace::MemoryView batch, Solace::uint64 tag) -> Result<Solace::uint64>;

	/// @param isOutOfOrder Whether commands of a batch may overlap. Batches never do.
	auto makeQueue(bool isOutOfOrder) -> Result<QueueId>;

	/// It fails with BUSY if it has batches that are not done, or if it is the queue 0.
	auto freeQueue(QueueId queue) -> Result<void>;

	/// Make a broken queue usable again, and give up what its batches wait for. @return Number of the next one.
	auto resetQueue(QueueId queue) -> Result<Solace::uint64>;

	/// Forget a program. Commands that were accepted before can still use it. It fails with BUSY while it is built.
	auto freeProgram(ProgramId program) -> Result<void>;

	/// The same as for a buffer, but the source grows. Afterwards the program has to be built again. It fails with BUSY
	/// while it is built.
	auto writeSource(ProgramId program, Solace::uint64 offset, Solace::MemoryView data) -> Result<Solace::uint64>;
	auto readSource(ProgramId program, Solace::uint64 offset, Solace::MutableMemoryView dest) -> Result<Solace::uint64>;

	/**
	 * Build a program, and wait for that. Transfers and commands go on meanwhile.
	 * @return INVAL if the compiler has refused the source. Then, and if all went well, there is a log.
	 */
	auto build(ProgramId program, BuildFormat format, Solace::StringView options) -> Result<void>;
	///@}

	/// Make a program without a source. This does not need the worker.
	auto makeProgram() -> Result<ProgramId>;

	/// Make the source empty. This does not wait either: the worker learns of it with the next request.
	auto emptySource(ProgramId program) noexcept -> Result<void>;

	struct ProgramInfo {
		ProgramId	   id{0};
		BuildState	   state{BuildState::Unbuilt};
		Solace::uint64 sourceSize{0};
	};

	auto programInfo(ProgramId program) const noexcept -> Solace::Optional<ProgramInfo>;

	/// The same as nextBuffer.
	auto nextProgram(ProgramId after) const noexcept -> Solace::Optional<ProgramInfo>;

	Solace::uint32 programCount() const noexcept;

	/// Text of the files "build" and "log" of a program. Empty if there is no such one.
	std::string describeBuild(ProgramId program) const;
	std::string buildLog(ProgramId program) const;

	/// Text of the file "kernels", see docs/filesystem-spec.md, 3.7. Empty if it is not built.
	std::string describeKernels(ProgramId program) const;

	/// Nothing can be run in this queue from now on, until it is reset. Only the first error counts.
	void breakQueue(QueueId queue, Solace::int32 error) noexcept;

	struct QueueInfo {
		QueueId		   id{0};
		Solace::uint64 lastAccepted{0};  //!< Number of a batch, or 0. It never gets less, also if the context ends
		Solace::uint64 validFrom{1};  //!< Errors of batches before this one count no more: it was reset since
		Solace::int32  error{0};  //!< Why it is broken, or 0
		bool		   hasGap{false};  //!< A batch before the last one is missing
	};

	auto queueInfo(QueueId queue) const noexcept -> Solace::Optional<QueueInfo>;

	/// @return The first queue with this number or a higher one.
	auto nextQueue(QueueId from) const noexcept -> Solace::Optional<QueueInfo>;

	Solace::uint32 queueCount() const noexcept;

	/// @return Size of a buffer, or none if there is no such one.
	auto bufferSize(BufferId buffer) const noexcept -> Solace::Optional<Solace::uint64>;

	struct BufferInfo {
		BufferId	   id{0};
		Solace::uint64 bytes{0};
	};

	/// @return The first buffer with a higher number that can be used, or none. So they can be listed while others come
	/// and go.
	auto nextBuffer(BufferId after) const noexcept -> Solace::Optional<BufferInfo>;

	/// @return Number of buffers that count for Settings::maxBuffers: also those that are being made, or were freed
	/// while commands still use them.
	Solace::uint32 bufferCount() const noexcept;

	Solace::uint64 chargedBytes() const noexcept;

	ContextState state() const noexcept;
	EndReason	 reason() const noexcept;  //!< None, as long as it was not ended
	DeviceMemory deviceMemory() const noexcept;  //!< Zeros until it is active

	/// What the worker says about its device: lines of a name and a value. To be called before anything else was asked
	/// for, as that overwrites it. @return An error if it is no such text.
	Result<std::string> deviceText() const;
	pid_t				processId() const noexcept;  //!< Less than 0 if there was none
	Solace::uint32		id() const noexcept { return _settings.id; }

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
		enum class State : Solace::byte {
			Usable,
			Freeing,  //!< Nobody can find it any more
			Freed,  //!< The worker has no name for it, but commands can still use it
		};

		BufferId	   id{0};
		Solace::uint64 bytes{0};
		State		   state{State::Usable};
		Solace::uint64 users{0};  //!< A bit for each place in _batches whose batch uses it
	};

	struct Program {
		ProgramId	   id{0};
		BuildState	   state{BuildState::Unbuilt};
		BuildFormat	   format{BuildFormat::OpenClC};  //!< Of the last build
		Solace::uint64 sourceSize{0};
		Solace::uint64 emptied{0};  //!< How often its source was
		std::string	   log{};
		std::string	   kernels{};
		std::string	   details{};  //!< More of them, in lines
	};

	/// A batch that the worker has accepted.
	struct Batch {
		Solace::uint64 request{0};  //!< Number of the request for it, or 0 if this place is free
		QueueId		   queue{0};
		Solace::uint64 number{0};
		Solace::uint64 tag{0};
		Solace::uint32 commandCount{0};
		Solace::uint32 profiled{0};  //!< Commands from this index on can still be reported
	};

	struct Queue {
		QueueId		   id{0};
		BatchNumbers   numbers{};
		Solace::uint64 lastAccepted{0};
		Solace::uint64 validFrom{1};
		Solace::int32  error{0};
		Solace::uint32 pendingCount{0};  //!< Batches that are not done, also those that the worker was only asked for
		bool		   isDispatching{false};  //!< A kernel got the next number, and can still have to give it back
		Clock::time_point since{Clock::time_point::max()};  //!< When the first batch could begin, if it can
	};

	/// What the supervisor needs to know of a batch when the worker accepts it. Nobody else may note it: the batch can
	/// have finished before the thread that has asked for it goes on.
	struct Submission {
		BatchNeeds const& needs;
		QueueId			  queue;
		Solace::uint64	  number;
		Solace::uint64	  tag;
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
		Submission const*	  submission{nullptr};  //!< If it is a batch
		bool				  isBuild{false};  //!< It has a limit of its own
		std::binary_semaphore isOver{0};
	};

	static constexpr size_t MaxRequests = worker::MaxRequests;
	static constexpr size_t MaxBatches	= worker::MaxBatches;
	static constexpr size_t NoPlace		= ~size_t{0};

	class Exchange;

	/// The last place of the shared memory is for builds. They can take long, and others would wait for it.
	size_t buildPlace() const noexcept { return _memory.size() / worker::PlaceSize - 1; }

	// For the supervisor
	bool answer(Solace::uint64 number, Solace::int32 status) noexcept;
	void abandonRequests() noexcept;
	bool finishBatch(Solace::uint64 request, BatchResult result) noexcept;
	bool reportCommand(Solace::uint64 request, BatchResult result, Solace::uint64 command) noexcept;
	void failBatches() noexcept;

	/// Since when the first one waits that has a limit, if there is any.
	struct Waiting {
		static constexpr Clock::time_point Never = Clock::time_point::max();

		Clock::time_point requestSince{Never};
		Clock::time_point batchSince{Never};
		Clock::time_point buildSince{Never};
	};
	Waiting waiting() const noexcept;

	// With the mutex
	auto		find(BufferId buffer) noexcept -> Buffer*;  //!< In any state. Nullptr if there is none
	auto		findUsable(BufferId buffer) const noexcept -> Buffer const*;
	auto		findProgram(ProgramId program) noexcept -> Program*;
	auto		findProgram(ProgramId program) const noexcept -> Program const*;
	auto		findQueue(QueueId queue) noexcept -> Queue*;
	auto		findQueue(QueueId queue) const noexcept -> Queue const*;
	auto		findToUse(QueueId queue) noexcept -> Result<Queue*>;
	auto		firstPending(QueueId queue) noexcept -> Batch*;
	void		accept(Solace::uint64 request, Submission const& submission) noexcept;
	void		forget(Batch& batch) noexcept;
	void		noteTurn(Queue& queue, bool isOneOver) noexcept;
	static auto describe(Queue const& queue) noexcept -> QueueInfo;
	void		removeUnused() noexcept;

	/// Errors that an operation has before it asks the worker. With the mutex.
	auto checkActive() const noexcept -> Result<void>;
	auto check(BatchNeeds const& needs) const noexcept -> Result<void>;
	auto checkProgram(ProgramId program) const noexcept -> Result<void>;

	/// Have the worker take a batch whose number was used. The queue counts it already.
	auto send(Solace::MemoryView batch, Submission const& submission) -> Result<void>;

	/// A batch was refused, and its number was used.
	void skip(QueueId queue, Solace::uint64 number, Solace::Error const& error);

	/// To change a program. With the mutex.
	auto findToChange(ProgramId program) noexcept -> Result<Program*>;

	/// What the worker has said of a build, if it is possible.
	static auto parseReport(Solace::byte const* place) -> Solace::Optional<worker::BuildReport>;
	auto		usableSize(BufferId buffer, Solace::StringLiteral tag) const noexcept -> Result<Solace::uint64>;

	class Supervisor&				  _supervisor;
	Settings const					  _settings;
	std::shared_ptr<ShareStats> const _stats;  //!< Never null
	Descriptor const				  _socket;
	Descriptor						  _workerSocket;  //!< End of the worker. Only the thread that starts it uses this
	SharedMemory const				  _memory;
	Clock::time_point				  _madeAt{Clock::now()};

	/// Nobody waits, or makes a system call, while holding it.
	mutable std::mutex _mutex{};
	ContextState	   _state{ContextState::Starting};
	EndReason		   _reason{EndReason::None};
	Process			   _processState{Process::None};
	WorkerProcess	   _process{};  //!< It does not change any more once it exists
	DeviceMemory	   _deviceMemory{};
	Solace::uint64	   _deviceTextSize{0};
	ShareQuota::Charge _charge;

	std::vector<Buffer> _buffers{};  //!< By number. It has room for all from the start
	Solace::uint32		_bufferCount{0};  //!< Also those that are being made or freed
	BufferId			_lastBuffer{0};

	std::vector<Program> _programs{};  //!< By number
	ProgramId			 _lastProgram{0};
	Solace::uint64		 _sourceBytes{0};  //!< Of all programs
	bool				 _isBuilding{false};  //!< Somebody has the place for that. There is one build at a time

	std::vector<Queue>			  _queues{};  //!< By number
	QueueId						  _lastQueue{0};
	Solace::uint32				  _queueCount{1};  //!< Also those that are being made or freed
	std::array<Batch, MaxBatches> _batches{};  //!< Those that were accepted
	size_t						  _batchCount{0};  //!< Also those that the worker was only asked for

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

	GpuContext*					_nextDropped{nullptr};
	std::shared_ptr<GpuContext> _dropped{};  //!< To itself, until the supervisor's thread drops it
};

}  // End of namespace gpud
#endif  // GPUD_GPUCONTEXT_HPP
