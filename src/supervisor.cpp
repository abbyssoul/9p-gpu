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
#include "supervisor.hpp"

#include "signals.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <format>
#include <new>
#include <system_error>

#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

using namespace Solace;
using namespace gpud;


namespace {

/// How often to look at limits while there are any. They are seconds, so this is exact enough.
constexpr std::chrono::milliseconds LimitsPace{50};

/// How often to read at once from one worker. An honest one never has more messages under way, and one error can come.
constexpr int MaxMessages = worker::MaxRequests + worker::MaxBatches + 1;

/// Marks the address of a context in an event that is about its process, and not its socket.
constexpr uint64 OfProcess = 1;
static_assert(alignof(GpuContext) > OfProcess);

constexpr bool
isUnused(uint64 value) noexcept {
	return value == 0;
}

/// Whether a worker can answer this. Other numbers would reach clients, and could mean something else to them.
constexpr bool
isPossibleStatus(int32 status) noexcept {
	return status == 0 || status == EIO || status == ENOENT || status == ENOMEM || status == EINVAL;
}

/// Zeros mean that nobody knows.
constexpr bool
isPossibleTime(BatchResult const& result) noexcept {
	return result.submittedNs <= result.startNs && result.startNs <= result.endNs;
}

}  // anonymous namespace


/// Nothing is allocated for a line.
template <typename... Args>
void
Supervisor::log(apsio::LogLevel level, std::format_string<Args const&...> format, Args const&... args) noexcept {
	if (!_log) {
		return;
	}

	auto	   text = std::array<char, 200>{};
	auto const end	= std::format_to_n(text.data(), text.size(), format, args...).out;
	_log->write(level, StringView{text.data(), static_cast<StringView::size_type>(end - text.data())});
}


gpud::Result<std::unique_ptr<Supervisor>>
Supervisor::make(Descriptor&& program, Limits limits, WorkerProcesses& processes, apsio::LogSink* log) {
	auto poll  = Descriptor{::epoll_create1(EPOLL_CLOEXEC)};
	auto event = Descriptor{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
	if (!poll.isOpen() || !event.isOpen()) {
		return makeErrno("supervisor");
	}

	auto wanted = epoll_event{.events = EPOLLIN, .data = {.u64 = 0}};
	if (::epoll_ctl(poll.get(), EPOLL_CTL_ADD, event.get(), &wanted) != 0) {
		return makeErrno("supervisor");
	}

	auto made = std::make_unique<Supervisor>(PassKey{}, mv(program), limits, processes, log, mv(poll), mv(event));
	try {
		made->_thread = std::thread{[supervisor = made.get()]() noexcept { supervisor->run(); }};
	} catch (std::system_error const& e) {
		return makeError(static_cast<GenericError>(e.code().value()), "supervisor:thread");
	}

	return Ok(mv(made));
}


Supervisor::Supervisor(PassKey, Descriptor&& program, Limits limits, WorkerProcesses& processes, apsio::LogSink* log,
					   Descriptor&& poll, Descriptor&& event) noexcept
	: _program{mv(program)}
	, _limits{limits}
	, _processes{processes}
	, _log{log}
	, _poll{mv(poll)}
	, _event{mv(event)} {}


Supervisor::~Supervisor() {
	if (!_thread.joinable()) {
		return;
	}
	{
		auto const lock = std::lock_guard{_mutex};
		_isStopped		= true;
		_isEnding		= true;
	}
	wake();
	_thread.join();
}


gpud::Result<std::shared_ptr<GpuContext>>
Supervisor::makeContext(GpuContext::Settings const& settings, ShareQuota::Charge&& charge) {
	if (_isShortOfMemory.load(std::memory_order_relaxed)) {
		return makeError(GenericError::NOMEM, "the computer has too little memory");
	}

	int sockets[2];
	if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) != 0) {
		return makeErrno("context:socket");
	}
	auto own	= Descriptor{sockets[0]};
	auto others = Descriptor{sockets[1]};
	if (settings.sharedBytes < worker::PlaceSize || settings.sharedBytes % worker::PlaceSize != 0) {
		return makeError(GenericError::INVAL, "context:sharedBytes");
	}
	auto memory = SharedMemory::make(settings.sharedBytes + worker::PlaceSize);
	if (!memory) {
		return memory.moveError();
	}

	try {
		auto context = std::make_shared<GpuContext>(GpuContext::PassKey{}, *this, settings, mv(charge), mv(own),
													mv(others), memory.moveResult());
		{
			auto const lock = std::lock_guard{_mutex};
			if (_isStopped) {
				return errorFor(EndReason::Closed);
			}
			_contexts.push_back(context);
			context->_isListed = true;
		}
		lookAt(*context);  // It has a time limit from now on

		return Ok(mv(context));
	} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "context"); }
}


gpud::Result<void>
Supervisor::begin(GpuContext& context) {
	{
		auto const lock = std::lock_guard{context._mutex};
		if (context._reason != EndReason::None) {
			return errorFor(context._reason);
		}
		if (context._processState != GpuContext::Process::None) {
			return makeError(SystemErrors::ALREADY, "context:start");
		}
		context._processState = GpuContext::Process::Spawning;
	}

	auto started		  = _processes.start({
		.program = _program.get(),
		.socket	 = context._workerSocket.get(),
		.memory	 = context._memory.descriptor(),
		.backend = context._settings.backend,
		.device	 = context._settings.device,
	});
	context._workerSocket = {};  // So that the socket closes when the worker ends

	auto const hasStarted = started.isOk();
	auto	   reason	  = EndReason::None;
	{
		auto const lock = std::lock_guard{context._mutex};
		if (hasStarted) {
			context._process = started.moveResult();
		}
		context._processState = hasStarted ? GpuContext::Process::Exists : GpuContext::Process::None;
		reason				  = context._reason;
	}
	if (!hasStarted) {
		context.end(EndReason::WorkerExit);
	} else if (reason != EndReason::None) {  // Who did it saw no process to kill
		_processes.kill(context._process);
	}
	lookAt(context);

	if (!hasStarted) {
		return started.moveError();
	}
	if (reason != EndReason::None) {
		return errorFor(reason);
	}

	return Ok();
}


gpud::Result<void>
Supervisor::start(GpuContext& context) {
	if (auto begun = begin(context); !begun) {
		return begun;
	}

	context._isStarted.acquire();
	if (auto const reason = context.reason(); reason != EndReason::None) {
		return errorFor(reason);
	}

	return Ok();
}


void
Supervisor::drop(std::shared_ptr<GpuContext>&& context) noexcept {
	if (!context) {
		return;
	}
	{
		auto const lock = std::lock_guard{_mutex};
		if (context->_dropped) {  // Another reference waits for that already, so this is not the last one
			context.reset();
			return;
		}
		auto& dropped		 = *context;
		dropped._nextDropped = _firstDropped;
		_firstDropped		 = &dropped;
		dropped._dropped	 = mv(context);
	}
	wake();
}


void
Supervisor::stop() noexcept {
	{
		auto const lock = std::lock_guard{_mutex};
		_isStopped		= true;
	}
	wake();
}


void
Supervisor::lookAt(GpuContext& context) noexcept {
	{
		auto const lock = std::lock_guard{_mutex};
		if (!context._isListed || context._isToLookAt) {  // It is gone, or somebody has asked already
			return;
		}
		context._isToLookAt	  = true;
		context._nextToLookAt = _firstToLookAt;
		_firstToLookAt		  = &context;
	}
	wake();
}


void
Supervisor::wake() noexcept {
	auto const					one = uint64{1};
	[[maybe_unused]] auto const written =
		::write(_event.get(), &one, sizeof(one));  // It only fails if it is set anyway
}


/// To be called after something was noted that has a limit. Mostly, its thread looks at limits already.
void
Supervisor::watchLimits() noexcept {
	if (!_hasLimits.exchange(true)) {
		wake();
	}
}


GpuContext*
Supervisor::nextToLookAt() noexcept {
	auto const	lock	= std::lock_guard{_mutex};
	auto* const context = _firstToLookAt;
	if (context) {
		_firstToLookAt		 = std::exchange(context->_nextToLookAt, nullptr);
		context->_isToLookAt = false;
	}

	return context;
}


GpuContext*
Supervisor::contextAt(size_t index) noexcept {
	auto const lock = std::lock_guard{_mutex};
	return index < _contexts.size() ? _contexts[index].get() : nullptr;
}


void
Supervisor::run() noexcept {
	blockAllSignals();

	auto events	   = std::array<epoll_event, 64>{};
	auto nextLook  = Clock::time_point{};
	auto endsUntil = Optional<Clock::time_point>{};
	while (true) {
		auto const pause = _hasLimits ? static_cast<int>(LimitsPace.count()) : -1;
		auto const count = ::epoll_wait(_poll.get(), events.data(), static_cast<int>(events.size()), pause);
		auto const now	 = Clock::now();
		for (auto i = 0; i < count; ++i) {
			auto const source = events[static_cast<size_t>(i)].data.u64;
			if (source != 0) {
				auto& context = *reinterpret_cast<GpuContext*>(source & ~OfProcess);
				context._supervised.hasExited |= (source & OfProcess) != 0;
				service(context, now);
			} else {
				auto						ignored = uint64{0};
				[[maybe_unused]] auto const size	= ::read(_event.get(), &ignored, sizeof(ignored));
			}
		}
		while (auto* const context = nextToLookAt()) {
			service(*context, now);
		}

		auto isStopped = false;
		auto isEnding  = false;
		{
			auto const lock = std::lock_guard{_mutex};
			isStopped		= _isStopped;
			isEnding		= _isEnding;
		}
		if (isStopped) {
			for (size_t i = 0; auto* const context = contextAt(i); ++i) {
				context->end(EndReason::Closed);
			}
		}

		if (_hasLimits && now >= nextLook) {
			lookAtAll(now);
			nextLook = now + LimitsPace;
		}
		removeGone();  // Only now, as another event of this round could have been for the same one
		removeDropped();

		if (isEnding) {
			if (!endsUntil) {
				endsUntil = now + _limits.reap;
			}
			if (!contextAt(0)) {
				return;
			}
			if (now >= *endsUntil) {
				for (size_t i = 0; auto* const context = contextAt(i); ++i) {
					log(apsio::LogLevel::Warning, "Worker {} of context {} is still there: leaving it behind",
						context->processId(), context->id());
				}
				return;
			}
		}
	}
}


/// See what is new of a context. It does no harm to do that too often.
void
Supervisor::service(GpuContext& context, Clock::time_point now) noexcept {
	using Process = GpuContext::Process;

	auto const look = [&]() noexcept {
		auto const lock = std::lock_guard{context._mutex};
		return context._processState;
	};

	auto& own	  = context._supervised;
	auto  process = look();
	if (process == Process::Reaped) {
		return;
	}
	if (process == Process::Exists && !own.isWatched) {
		watch(context);
	}
	if (!own.isFinished) {
		// Before the end of the process is looked at: what it has said before counts
		if (process == Process::Exists) {
			receive(context);
			if (own.hasExited) {  // The socket can still be open, if the process has started others
				context.end(EndReason::WorkerExit);
			}
		}
		if (context.reason() != EndReason::None) {
			finish(context, now);
			process = look();  // From now on, nobody begins to start one. Before, somebody could have
		}
	}

	if (!own.isFinished) {
		if (!own.isStartAnswered) {
			_hasLimits = true;
		}
	} else if (process == Process::Exists) {
		_hasLimits = true;
		reap(context, now);
	} else if (process == Process::None) {
		retire(context);
	}  // Otherwise, the thread that starts it reports what became of that
}


void
Supervisor::watch(GpuContext& context) noexcept {
	context._supervised.isWatched = true;

	auto const address = static_cast<uint64>(reinterpret_cast<uintptr_t>(&context));
	auto	   socket  = epoll_event{.events = EPOLLIN, .data = {.u64 = address}};
	// Once is enough. It stays readable, and if it could not be reaped, this thread would never rest
	auto process = epoll_event{.events = EPOLLIN | EPOLLET, .data = {.u64 = address | OfProcess}};
	// Nobody listens to one that ended before it had a process. Its socket would be watched until somebody closes it,
	// which can be after this thread has forgotten the context
	auto const listens = !context._supervised.isFinished;
	if ((listens && ::epoll_ctl(_poll.get(), EPOLL_CTL_ADD, context._socket.get(), &socket) != 0) ||
		::epoll_ctl(_poll.get(), EPOLL_CTL_ADD, context._process.handle.get(), &process) != 0) {
		log(apsio::LogLevel::Failure, "Can not watch the worker of context {}: errno {}", context.id(), errno);
		context.end(EndReason::WorkerExit);  // It is reaped all the same, as all that were killed are looked at
	}
}


void
Supervisor::receive(GpuContext& context) noexcept {
	for (auto i = 0; i < MaxMessages; ++i) {
		auto	   message = worker::Message{};
		auto const size	   = ::recv(context._socket.get(), &message, sizeof(message), MSG_DONTWAIT | MSG_TRUNC);
		// ECONNRESET: the worker has ended without reading all. Linux says so once, before what the worker has sent
		if (size < 0 && (errno == EINTR || errno == ECONNRESET)) {
			continue;
		}
		if (size < 0 && errno == EAGAIN) {
			return;
		}
		if (size <= 0) {
			context.end(EndReason::WorkerExit);
			return;
		}
		if (size != sizeof(message) || !accept(context, message)) {
			context.end(EndReason::Protocol);
			return;
		}
	}
}


/// @return False if the worker must not say this.
bool
Supervisor::accept(GpuContext& context, worker::Message const& message) noexcept {
	using worker::Message;

	if (message.magic != Message::Magic || message.version != Message::Version || message.reserved != 0) {
		return false;
	}
	if (message.kind == worker::MessageKind::Done) {
		return std::ranges::all_of(message.values, isUnused) && isPossibleStatus(message.status) &&
			   context.answer(message.request, message.status);
	}
	if (message.kind == worker::MessageKind::Finished || message.kind == worker::MessageKind::Profiled) {
		auto const isBatch = message.kind == worker::MessageKind::Finished;
		auto const command = message.values[3];
		auto const result  = BatchResult{
			.status		 = message.status,
			.submittedNs = message.values[0],
			.startNs	 = message.values[1],
			.endNs		 = message.values[2],
		};
		auto const isCanceled = isBatch && message.status == ECANCELED;
		if (!isUnused(message.values[4]) || !isPossibleTime(result) ||
			(!isPossibleStatus(message.status) && !isCanceled)) {
			return false;
		}
		return isBatch ? isUnused(command) && context.finishBatch(message.request, result)
					   : context.reportCommand(message.request, result, command);
	}
	if (message.kind != worker::MessageKind::Ready || context._supervised.isStartAnswered) {
		return false;
	}

	auto const memory	= DeviceMemory{.total = message.values[0], .largestBuffer = message.values[1]};
	auto const textSize = message.values[2];
	if (message.request != 0 || message.status != 0 || memory.largestBuffer == 0 ||
		memory.largestBuffer > memory.total || textSize > worker::MaxDeviceText ||
		!std::all_of(message.values.begin() + 3, message.values.end(), isUnused)) {
		return false;
	}

	{
		auto const lock = std::lock_guard{context._mutex};
		if (context._reason != EndReason::None) {
			return true;  // Too late, but it did nothing wrong
		}
		context._deviceMemory	= memory;
		context._deviceTextSize = textSize;
		context._state			= ContextState::Active;
	}
	answerStart(context);

	return true;
}


void
Supervisor::answerStart(GpuContext& context) noexcept {
	if (std::exchange(context._supervised.isStartAnswered, true)) {
		return;
	}
	if (context._settings.observer) {
		context._settings.observer->onStarted(context);
	}
	context._isStarted.release();
}


/// Nobody waits for a context any more that has ended, even if its process is stuck.
void
Supervisor::finish(GpuContext& context, Clock::time_point now) noexcept {
	auto& own	   = context._supervised;
	own.isFinished = true;
	own.finishedAt = now;
	if (own.isWatched) {  // Its end would be reported for ever
		::epoll_ctl(_poll.get(), EPOLL_CTL_DEL, context._socket.get(), nullptr);
	}
	answerStart(context);
	context.abandonRequests();
	context.failBatches();
}


void
Supervisor::reap(GpuContext& context, Clock::time_point now) noexcept {
	auto&	   own	= context._supervised;
	auto const exit = _processes.reap(context._process);
	if (!exit) {
		if (!own.isStuck && now - own.finishedAt >= _limits.reap) {
			own.isStuck = true;
			_stuckCount.fetch_add(1, std::memory_order_relaxed);
			context._stats->stuckWorkers.fetch_add(1, std::memory_order_relaxed);
			log(apsio::LogLevel::Warning,
				"Worker {} of context {} was killed, and is still there: its place stays taken", context._process.id,
				context.id());
		}
		return;
	}

	if (own.isStuck) {
		_stuckCount.fetch_sub(1, std::memory_order_relaxed);
		context._stats->stuckWorkers.fetch_sub(1, std::memory_order_relaxed);
		log(apsio::LogLevel::Info, "Worker {} of context {} is gone at last", context._process.id, context.id());
	}
	if (auto const reason = context.reason(); reason != EndReason::Closed) {
		log(apsio::LogLevel::Warning, "Context {} was lost ({}): its worker {} ended with {} {}{}{}", context.id(),
			std::string_view{nameOf(reason).data()}, context._process.id,
			std::string_view{(*exit).wasKilled ? "signal" : "code"}, (*exit).status,
			std::string_view{(*exit).wasKilled ? "" : ", "},
			std::string_view{(*exit).wasKilled ? "" : worker::describeExit((*exit).status)});
	}
	::epoll_ctl(_poll.get(), EPOLL_CTL_DEL, context._process.handle.get(), nullptr);
	retire(context);
}


/// There is no process, and there will be none.
void
Supervisor::retire(GpuContext& context) noexcept {
	{
		auto const lock		  = std::lock_guard{context._mutex};
		context._processState = GpuContext::Process::Reaped;
		context._state		  = ContextState::Gone;
		context._charge.giveBack();
	}
	_hasGone = true;
}


void
Supervisor::lookAtAll(Clock::time_point now) noexcept {
	_hasLimits = false;  // First: whoever begins to wait from now on sets it again
	for (size_t i = 0; auto* const context = contextAt(i); ++i) {
		if (!context->_supervised.isStartAnswered && now - context->_madeAt >= _limits.start) {
			context->end(EndReason::WorkerTimeout);
		}
		using Waiting	   = GpuContext::Waiting;
		auto const waiting = context->waiting();
		if (waiting.batchSince != Waiting::Never) {  // First: a kernel that hangs also holds up requests
			_hasLimits = true;
			if (now - waiting.batchSince >= _limits.command) {
				context->end(EndReason::KernelTimeout);
			}
		}
		if (waiting.buildSince != Waiting::Never) {
			_hasLimits = true;
			if (now - waiting.buildSince >= _limits.build) {
				context->end(EndReason::BuildTimeout);
			}
		}
		if (waiting.requestSince != Waiting::Never) {
			_hasLimits = true;
			if (now - waiting.requestSince >= _limits.request) {
				context->end(EndReason::WorkerTimeout);
			}
		}
		service(*context, now);
	}
}


/// Each is destroyed here if nobody else has it, without the mutex.
void
Supervisor::removeDropped() noexcept {
	while (true) {
		auto last = std::shared_ptr<GpuContext>{};
		{
			auto const lock = std::lock_guard{_mutex};
			if (!_firstDropped) {
				return;
			}
			last		  = mv(_firstDropped->_dropped);
			_firstDropped = std::exchange(last->_nextDropped, nullptr);
		}
	}
}


void
Supervisor::removeGone() noexcept {
	if (!std::exchange(_hasGone, false)) {
		return;
	}

	for (size_t i = 0; auto* const context = contextAt(i);) {
		if (context->state() != ContextState::Gone) {
			++i;
			continue;
		}

		auto last = std::shared_ptr<GpuContext>{};  // Destroyed without the mutex, as that closes files
		{
			auto const lock = std::lock_guard{_mutex};
			if (context->_isToLookAt) {
				auto** link = &_firstToLookAt;
				while (*link != context) {
					link = &(*link)->_nextToLookAt;
				}
				*link				 = context->_nextToLookAt;
				context->_isToLookAt = false;
			}
			context->_isListed = false;
			std::swap(_contexts[i], _contexts.back());
			last = mv(_contexts.back());
			_contexts.pop_back();
		}
	}
}
