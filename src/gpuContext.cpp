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
#include "gpuContext.hpp"

#include "supervisor.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include <sys/socket.h>

using namespace Solace;
using namespace gpud;


namespace {

constexpr StringLiteral TooMany{"too many commands are not done yet"};

}  // anonymous namespace


StringLiteral
gpud::nameOf(EndReason reason) noexcept {
	switch (reason) {
	case EndReason::None: return "none";
	case EndReason::Closed: return "closed";
	case EndReason::KernelTimeout: return "kernel-timeout";
	case EndReason::WorkerTimeout: return "worker-timeout";
	case EndReason::WorkerExit: return "worker-exit";
	case EndReason::Protocol: return "protocol";
	case EndReason::BuildTimeout: return "build-timeout";
	}

	return "unknown";
}


Error
gpud::errorFor(EndReason reason) noexcept {
	return reason == EndReason::Closed ? makeError(SystemErrors::CANCELED, nameOf(reason))
									   : makeError(GenericError::IO, nameOf(reason));
}


StringLiteral
gpud::nameOf(Error const& error) noexcept {
	switch (error.value()) {
	case EAGAIN: return "EAGAIN";
	case EBUSY: return "EBUSY";
	case ECANCELED: return "ECANCELED";
	case EFBIG: return "EFBIG";
	case EINVAL: return "EINVAL";
	case ENOENT: return "ENOENT";
	case ENOMEM: return "ENOMEM";
	case ENOSPC: return "ENOSPC";
	case EOPNOTSUPP: return "EOPNOTSUPP";
	default: return "EIO";  // It is the one for all that a client can not do anything about
	}
}


/**
 * One request to the worker: its entry, and a place in the shared memory if it needs one. Both are given back when this
 * is destroyed.
 */
class GpuContext::Exchange final {
public:
	enum class Needs : byte { Nothing, Place, BuildPlace };

	/// Wait until there is room for it.
	static auto begin(GpuContext& context, Needs needs) -> gpud::Result<Exchange> {
		auto lock	   = std::unique_lock{context._mutex};
		auto isAllowed = context.checkActive();
		while (isAllowed && (context._freeRequests.empty() || (needs == Needs::Place && context._freePlaces.empty()) ||
							 (needs == Needs::BuildPlace && context._isBuilding))) {
			context._hasRoom.wait(lock);
			isAllowed = context.checkActive();
		}
		if (!isAllowed) {
			return isAllowed.moveError();
		}

		auto const index = context._freeRequests.back();
		context._freeRequests.pop_back();
		auto place = NoPlace;
		if (needs == Needs::Place) {
			place = context._freePlaces.back();
			context._freePlaces.pop_back();
		} else if (needs == Needs::BuildPlace) {
			place				= context.buildPlace();
			context._isBuilding = true;
		}
		context._requests[index].state = Request::State::Taken;

		return Ok(Exchange{context, index, place});
	}

	Exchange(Exchange&& other) noexcept
		: _context{std::exchange(other._context, nullptr)}
		, _index{other._index}
		, _place{other._place} {}

	Exchange& operator= (Exchange&&) = delete;

	~Exchange() {
		if (!_context) {
			return;
		}
		{
			auto const lock					  = std::lock_guard{_context->_mutex};
			_context->_requests[_index].state = Request::State::Free;
			_context->_freeRequests.push_back(_index);  // It has room for all
			if (_place == _context->buildPlace()) {
				_context->_isBuilding = false;
			} else if (_place != NoPlace) {
				_context->_freePlaces.push_back(_place);
			}
		}
		_context->_hasRoom.notify_all();  // Those who wait can need different things
	}

	uint64 placeOffset() const noexcept { return _place * worker::PlaceSize; }
	byte*  place() const noexcept { return _context->_memory.data() + placeOffset(); }

	/// Ask, and wait for the answer. @return An error of the worker, or why the context has ended.
	gpud::Result<void> ask(worker::MessageKind kind, std::array<uint64, 5> const& values,
						   Submission const* submission = nullptr) {
		auto& request  = _context->_requests[_index];
		auto  message  = worker::Message{};
		message.kind   = kind;
		message.values = values;
		{
			auto const lock = std::lock_guard{_context->_mutex};
			if (auto isAllowed = _context->checkActive(); !isAllowed) {
				return isAllowed.moveError();
			}
			request.number	   = ++_context->_requestCount * MaxRequests + _index;
			request.status	   = 0;
			request.submission = submission;
			request.isBuild	   = kind == worker::MessageKind::Build;
			request.sentAt	   = Clock::now();
			request.state	   = Request::State::Waiting;
			message.request	   = request.number;
		}

		_context->_supervisor.watchLimits();
		if (::send(_context->_socket.get(), &message, sizeof(message), MSG_DONTWAIT | MSG_NOSIGNAL) !=
			sizeof(message)) {
			// There is room for all that can be under way, so it does not listen any more
			_context->end(EndReason::WorkerExit);
		}
		request.isOver.acquire();  // Always: the supervisor answers it, or abandons it

		auto const lock = std::lock_guard{_context->_mutex};
		if (request.state != Request::State::Done) {
			return errorFor(_context->_reason);
		}
		if (request.status != 0) {
			return makeError(static_cast<GenericError>(request.status), "the device has refused it");
		}

		return Ok();
	}

private:
	Exchange(GpuContext& context, size_t index, size_t place) noexcept
		: _context{&context}
		, _index{index}
		, _place{place} {}

	GpuContext* _context;
	size_t		_index;
	size_t		_place;
};


GpuContext::GpuContext(PassKey, Supervisor& supervisor, Settings const& settings, ShareQuota::Charge&& charge,
					   Descriptor&& socket, Descriptor&& workerSocket, SharedMemory&& memory)
	: _supervisor{supervisor}
	, _settings{settings}
	, _stats{settings.stats ? settings.stats : std::make_shared<ShareStats>()}
	, _socket{mv(socket)}
	, _workerSocket{mv(workerSocket)}
	, _memory{mv(memory)}
	, _charge{mv(charge)} {
	// Later, nothing is allocated for them
	_buffers.reserve(settings.maxBuffers);
	_programs.reserve(settings.maxPrograms);
	_queues.reserve(settings.maxQueues);
	_queues.push_back(Queue{});
	_freeRequests.reserve(MaxRequests);
	for (auto i = MaxRequests; i > 0; --i) {
		_freeRequests.push_back(i - 1);
	}
	auto const places = buildPlace();
	_freePlaces.reserve(places);
	for (auto i = places; i > 0; --i) {  // The first ones are used most, so the others take no memory
		_freePlaces.push_back(i - 1);
	}
}


GpuContext::~GpuContext() = default;


void
GpuContext::end(EndReason reason) noexcept {
	auto hasProcess = false;
	{
		auto const lock = std::lock_guard{_mutex};
		if (_reason != EndReason::None) {
			return;
		}
		_reason	   = reason;
		_state	   = ContextState::Ending;
		hasProcess = _processState == Process::Exists;
	}
	if (reason != EndReason::Closed) {
		ShareStats::add(_stats->lostContexts);
	}
	if (reason == EndReason::KernelTimeout || reason == EndReason::BuildTimeout || reason == EndReason::WorkerTimeout) {
		ShareStats::add(_stats->timeouts);
	}

	// If a thread is about to start one, that looks for a reason afterwards, and kills it
	if (hasProcess) {
		_supervisor._processes.kill(_process);
	}
	_supervisor.lookAt(*this);
}


ContextState
GpuContext::state() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _state;
}


EndReason
GpuContext::reason() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _reason;
}


DeviceMemory
GpuContext::deviceMemory() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _deviceMemory;
}


/// Nobody knows what a driver says, and this goes into a file that clients parse.
gpud::Result<std::string>
GpuContext::deviceText() const {
	auto size = uint64{0};
	{
		auto const lock = std::lock_guard{_mutex};
		size			= _deviceTextSize;
	}
	auto const text	 = std::string{reinterpret_cast<char const*>(_memory.data()), size};
	auto	   lines = std::string_view{text};
	while (!lines.empty()) {
		auto const end	 = lines.find('\n');
		auto const line	 = lines.substr(0, end);
		auto const colon = line.find(": ");
		if (end == std::string_view::npos || colon == 0 || colon == std::string_view::npos ||
			!std::ranges::all_of(
				line.substr(0, colon),
				[](char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; }) ||
			!std::ranges::all_of(line, [](char c) noexcept { return c >= ' ' && c <= '~'; })) {
			return makeError(GenericError::IO, "what the worker says about the device is no text");
		}
		lines.remove_prefix(end + 1);
	}

	return Ok(std::string{text});
}


pid_t
GpuContext::processId() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _process.id;
}


uint32
GpuContext::bufferCount() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _bufferCount;
}


uint64
GpuContext::chargedBytes() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _charge.bytes();
}


Optional<uint64>
GpuContext::bufferSize(BufferId buffer) const noexcept {
	auto const lock	 = std::lock_guard{_mutex};
	auto const found = findUsable(buffer);

	return found ? Optional<uint64>{found->bytes} : none;
}


Optional<GpuContext::BufferInfo>
GpuContext::nextBuffer(BufferId after) const noexcept {
	auto const lock	 = std::lock_guard{_mutex};
	auto const first = std::ranges::upper_bound(_buffers, after, {}, &Buffer::id);
	auto const found = std::find_if(first, _buffers.end(),
									[](auto const& item) noexcept { return item.state == Buffer::State::Usable; });

	return found != _buffers.end() ? Optional<BufferInfo>{BufferInfo{found->id, found->bytes}} : none;
}


GpuContext::Buffer*
GpuContext::find(BufferId buffer) noexcept {
	auto const found = std::ranges::lower_bound(_buffers, buffer, {}, &Buffer::id);

	return found != _buffers.end() && found->id == buffer ? &*found : nullptr;
}


GpuContext::Buffer const*
GpuContext::findUsable(BufferId buffer) const noexcept {
	auto const found = std::ranges::lower_bound(_buffers, buffer, {}, &Buffer::id);

	return found != _buffers.end() && found->id == buffer && found->state == Buffer::State::Usable ? &*found : nullptr;
}


/// Forget the buffers that were freed, if no batch uses them any more, and give their bytes back.
void
GpuContext::removeUnused() noexcept {
	std::erase_if(_buffers, [this](Buffer const& buffer) noexcept {
		auto const isUnused = buffer.state == Buffer::State::Freed && buffer.users == 0;
		if (isUnused) {
			_charge.giveBackBytes(buffer.bytes);
			--_bufferCount;
		}
		return isUnused;
	});
}


gpud::Result<void>
GpuContext::checkActive() const noexcept {
	if (_reason != EndReason::None) {
		return errorFor(_reason);
	}
	if (_state != ContextState::Active) {
		return makeError(GenericError::AGAIN, "the context still starts");
	}

	return Ok();
}


/// Size of a buffer that is about to be used.
gpud::Result<uint64>
GpuContext::usableSize(BufferId buffer, StringLiteral tag) const noexcept {
	auto const lock = std::lock_guard{_mutex};
	if (auto isAllowed = checkActive(); !isAllowed) {
		return isAllowed.moveError();
	}
	auto const* const found = findUsable(buffer);
	if (!found) {
		return makeError(GenericError::NOENT, tag);
	}

	return Ok(uint64{found->bytes});
}


gpud::Result<BufferId>
GpuContext::allocate(uint64 bytes, BufferAccess access) {
	auto id = BufferId{0};
	{
		auto const lock = std::lock_guard{_mutex};
		if (auto isAllowed = checkActive(); !isAllowed) {
			return isAllowed.moveError();
		}
		if (bytes == 0 || bytes > _deviceMemory.largestBuffer) {
			return makeError(GenericError::INVAL, "the size has to be from 1 to max-alloc-bytes");
		}
		if (_bufferCount >= _settings.maxBuffers) {
			return makeError(GenericError::NOSPC, "max-buffers-per-context");
		}
		if (_lastBuffer >= _settings.lastBuffer) {
			return makeError(GenericError::NOSPC, "no number is left for a buffer");
		}
		if (bytes > _settings.maxBytes - _charge.bytes()) {  // It never has more than that
			return makeError(GenericError::NOMEM, "vram-per-context-mib");
		}
		if (!_charge.takeBytes(bytes)) {
			return makeError(GenericError::NOMEM, "vram-mib");
		}
		++_bufferCount;
		id = ++_lastBuffer;
	}

	auto made = Exchange::begin(*this, Exchange::Needs::Nothing).then([&](Exchange&& exchange) {
		return exchange.ask(worker::MessageKind::Allocate, {id, bytes, static_cast<uint64>(access)});
	});

	auto const lock = std::lock_guard{_mutex};
	if (made) {
		// Others can have got theirs before, although they have asked later
		_buffers.insert(std::ranges::upper_bound(_buffers, id, {}, &Buffer::id), Buffer{id, bytes});
		return Ok(id);
	}
	if (_reason == EndReason::None) {  // Otherwise the process can still have it, and all is given back with that
		_charge.giveBackBytes(bytes);
		--_bufferCount;
	}

	return made.moveError();
}


gpud::Result<void>
GpuContext::free(BufferId buffer) {
	{
		auto const lock = std::lock_guard{_mutex};
		if (auto isAllowed = checkActive(); !isAllowed) {
			return isAllowed.moveError();
		}
		auto* const found = find(buffer);
		if (!found || found->state != Buffer::State::Usable) {
			return makeError(GenericError::NOENT, "there is no such buffer");
		}
		found->state = Buffer::State::Freeing;
	}

	auto freed = Exchange::begin(*this, Exchange::Needs::Nothing).then([&](Exchange&& exchange) {
		return exchange.ask(worker::MessageKind::Free, {buffer});
	});
	if (!freed) {
		end(EndReason::Protocol);  // If it has not ended already: nobody knows what the worker still has
		return errorFor(reason());
	}

	auto const lock = std::lock_guard{_mutex};
	if (auto* const found = find(buffer)) {
		found->state = Buffer::State::Freed;
	}
	removeUnused();

	return Ok();
}


gpud::Result<uint64>
GpuContext::write(BufferId buffer, uint64 offset, MemoryView data) {
	auto size = usableSize(buffer, "write");
	if (!size) {
		return size.moveError();
	}
	if (offset >= *size) {
		return makeError(GenericError::INVAL, "write:offset");
	}
	if (data.size() > *size - offset) {
		return makeError(GenericError::FBIG, "write:size");
	}

	for (auto done = uint64{0}; done < data.size();) {
		auto exchange = Exchange::begin(*this, Exchange::Needs::Place);
		if (!exchange) {
			return exchange.moveError();
		}

		auto const count = std::min(data.size() - done, worker::PlaceSize);
		std::memcpy((*exchange).place(), data.begin() + done, count);
		auto written =
			(*exchange).ask(worker::MessageKind::Write, {buffer, offset + done, count, (*exchange).placeOffset()});
		if (!written) {
			return written.moveError();
		}
		ShareStats::add(_stats->bytesToDevice, count);
		done += count;
	}

	return Ok(uint64{data.size()});
}


gpud::Result<uint64>
GpuContext::read(BufferId buffer, uint64 offset, MutableMemoryView dest) {
	auto size = usableSize(buffer, "read");
	if (!size) {
		return size.moveError();
	}

	auto const wanted = offset < *size ? std::min(uint64{dest.size()}, *size - offset) : 0;
	for (auto done = uint64{0}; done < wanted;) {
		auto exchange = Exchange::begin(*this, Exchange::Needs::Place);
		if (!exchange) {
			return exchange.moveError();
		}

		auto const count = std::min(wanted - done, worker::PlaceSize);
		auto	   ready =
			(*exchange).ask(worker::MessageKind::Read, {buffer, offset + done, count, (*exchange).placeOffset()});
		if (!ready) {
			return ready.moveError();
		}
		std::memcpy(static_cast<byte*>(dest.dataAddress()) + done, (*exchange).place(), count);
		ShareStats::add(_stats->bytesFromDevice, count);
		done += count;
	}

	return Ok(wanted);
}


/////////////////////////////////////////////////////////////
/// Queues
/////////////////////////////////////////////////////////////

GpuContext::Queue const*
GpuContext::findQueue(QueueId queue) const noexcept {
	auto const found = std::ranges::lower_bound(_queues, queue, {}, &Queue::id);

	return found != _queues.end() && found->id == queue ? &*found : nullptr;
}


GpuContext::Queue*
GpuContext::findQueue(QueueId queue) noexcept {
	return const_cast<Queue*>(std::as_const(*this).findQueue(queue));
}


/// A queue for another batch.
gpud::Result<GpuContext::Queue*>
GpuContext::findToUse(QueueId queue) noexcept {
	if (auto isAllowed = checkActive(); !isAllowed) {
		return isAllowed.moveError();
	}
	auto* const found = findQueue(queue);
	if (!found) {
		return makeError(GenericError::NOENT, "there is no such queue");
	}
	if (found->error != 0) {
		return makeError(SystemErrors::CANCELED, "the queue is broken, and needs a reset");
	}

	return Ok(static_cast<Queue*>(found));
}


/// The batch that has to finish next.
GpuContext::Batch*
GpuContext::firstPending(QueueId queue) noexcept {
	auto* first = static_cast<Batch*>(nullptr);
	for (auto& batch : _batches) {
		if (batch.request != 0 && batch.queue == queue && (!first || batch.number < first->number)) {
			first = &batch;
		}
	}

	return first;
}


/// Whether all can be used now.
gpud::Result<void>
GpuContext::check(BatchNeeds const& needs) const noexcept {
	for (auto const program : needs.programs) {
		if (auto isReady = checkProgram(program); !isReady) {
			return isReady.moveError();
		}
	}
	for (auto const& part : needs.buffers) {
		auto const* const buffer = findUsable(part.buffer);
		if (!buffer) {
			return makeError(GenericError::NOENT, "there is no such buffer");
		}
		if (part.end > buffer->bytes) {
			return makeError(GenericError::INVAL, "it goes past the end of a buffer");
		}
	}

	return Ok();
}


gpud::Result<void>
GpuContext::send(MemoryView batch, Submission const& submission) {
	auto accepted = Exchange::begin(*this, Exchange::Needs::Place).then([&](Exchange&& exchange) {
		std::memcpy(exchange.place(), batch.dataAddress(), batch.size());
		return exchange.ask(worker::MessageKind::Submit,
							{submission.queue, submission.number, batch.size(), exchange.placeOffset()}, &submission);
	});
	if (accepted) {
		return Ok();
	}

	auto const lock = std::lock_guard{_mutex};
	--_batchCount;
	if (auto* const queue = findQueue(submission.queue)) {
		--queue->pendingCount;
	}
	auto const error = accepted.getError().value();  // Only the worker refuses with one of these
	if (error == ENOENT) {
		if (auto isReady = check(submission.needs); !isReady) {  // Since it was looked at before
			return isReady.moveError();
		}
		return makeError(GenericError::NOENT, "there is no such kernel");
	}
	if (error == EINVAL) {
		return makeError(GenericError::INVAL, "the kernel does not take these sizes or arguments");
	}

	return accepted.moveError();
}


void
GpuContext::skip(QueueId queue, uint64 number, Error const& error) {
	breakQueue(queue, error.value());
	Exchange::begin(*this, Exchange::Needs::Nothing).then([&](Exchange&& exchange) {
		return exchange.ask(worker::MessageKind::SkipBatch, {queue, number});
	});  // It only fails if the context has ended
}


gpud::Result<uint64>
GpuContext::submit(QueueId queue, MemoryView batch, uint64 tag) {
	try {
		auto const number	 = BatchReader::numberOf(batch);
		auto	   needs	 = BatchNeeds::of(batch);
		auto	   isAllowed = gpud::Result<void>{Ok()};
		{
			auto const lock	 = std::lock_guard{_mutex};
			auto	   found = findToUse(queue);
			if (!found) {
				return found.moveError();
			}
			auto& own = **found;
			if (number != 0 && !own.numbers.canUse(number)) {
				return makeError(GenericError::INVAL, "the number of this batch was used, or is too far ahead");
			}
			if (!needs) {
				isAllowed = needs.moveError();
			} else if (auto isPossible = check(*needs); !isPossible) {
				isAllowed = isPossible.moveError();
			} else if (_batchCount >= MaxBatches) {
				return makeError(GenericError::BUSY, TooMany);
			}
			if (number != 0) {
				own.numbers.use(number);
			}
			if (isAllowed) {
				++_batchCount;
				++own.pendingCount;
			}
		}

		if (isAllowed) {
			isAllowed = send(batch, Submission{*needs, queue, number, tag});
		}
		if (isAllowed) {
			return Ok(uint64{number});
		}
		if (number != 0) {
			skip(queue, number, isAllowed.getError());
		}
		return isAllowed.moveError();
	} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "batch"); }
}


gpud::Result<uint64>
GpuContext::run(KernelRun const& kernel, uint64 tag, QueueId queue) {
	if (!worker::hasPossibleSizes(kernel)) {
		return makeError(GenericError::INVAL, "these sizes are not possible");
	}
	try {
		auto batch = BatchBuilder{1};
		batch.add(kernel);
		auto needs = BatchNeeds::of(batch.bytes());
		if (!needs) {
			return needs.moveError();
		}

		auto number = uint64{0};
		{
			auto lock  = std::unique_lock{_mutex};
			auto found = findToUse(queue);
			while (found &&
				   (*found)->isDispatching) {  // It could have to give its number back, which is before this one
				_hasRoom.wait(lock);
				found = findToUse(queue);
			}
			if (!found) {
				return found.moveError();
			}
			auto& own = **found;
			if (auto isPossible = check(*needs); !isPossible) {
				return isPossible.moveError();
			}
			if (own.numbers.hasGap()) {
				return makeError(GenericError::INVAL, "the queue waits for a batch that is missing");
			}
			if (_batchCount >= MaxBatches) {
				return makeError(GenericError::BUSY, TooMany);
			}
			number = own.numbers.next();
			own.numbers.use(number);
			own.isDispatching = true;
			++_batchCount;
			++own.pendingCount;
		}

		batch.setNumber(number);
		auto sent	  = send(batch.bytes(), Submission{*needs, queue, number, tag});
		auto isToSkip = false;
		{
			auto const lock = std::lock_guard{_mutex};
			if (auto* const own = findQueue(queue)) {
				own->isDispatching = false;
				isToSkip		   = !sent && !own->numbers.giveBack(number);
			}
		}
		_hasRoom.notify_all();
		if (sent) {
			return Ok(uint64{number});
		}
		if (isToSkip) {
			skip(queue, number, sent.getError());
		}
		return sent.moveError();
	} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "batch"); }
}


gpud::Result<QueueId>
GpuContext::makeQueue(bool isOutOfOrder) {
	auto id = QueueId{0};
	{
		auto const lock = std::lock_guard{_mutex};
		if (auto isAllowed = checkActive(); !isAllowed) {
			return isAllowed.moveError();
		}
		if (_queueCount >= _settings.maxQueues) {
			return makeError(GenericError::NOSPC, "max-queues-per-context");
		}
		if (_lastQueue >= _settings.lastQueue) {
			return makeError(GenericError::NOSPC, "no number is left for a queue");
		}
		++_queueCount;
		id = ++_lastQueue;
	}

	auto made = gpud::Result<void>{Ok()};
	try {
		if (_settings.observer) {
			_settings.observer->onQueueMade(id);
		}
		made = Exchange::begin(*this, Exchange::Needs::Nothing).then([&](Exchange&& exchange) {
			return exchange.ask(worker::MessageKind::MakeQueue, {id, isOutOfOrder ? uint64{1} : uint64{0}});
		});
	} catch (std::bad_alloc const&) { made = makeError(GenericError::NOMEM, "queue"); }

	{
		auto const lock = std::lock_guard{_mutex};
		if (made) {
			_queues.insert(std::ranges::upper_bound(_queues, id, {}, &Queue::id), Queue{.id = id});
			return Ok(id);
		}
		--_queueCount;
	}
	if (_settings.observer) {
		_settings.observer->onQueueFreed(id);
	}

	return made.moveError();
}


gpud::Result<void>
GpuContext::freeQueue(QueueId queue) {
	{
		auto const lock = std::lock_guard{_mutex};
		if (auto isAllowed = checkActive(); !isAllowed) {
			return isAllowed.moveError();
		}
		auto const* const found = findQueue(queue);
		if (!found) {
			return makeError(GenericError::NOENT, "there is no such queue");
		}
		if (queue == 0) {
			return makeError(GenericError::BUSY, "the queue 0 is always there");
		}
		if (found->pendingCount > 0) {
			return makeError(GenericError::BUSY, "it has batches that are not done");
		}
		_queues.erase(_queues.begin() + (found - _queues.data()));
	}
	if (_settings.observer) {
		_settings.observer->onQueueFreed(queue);
	}

	auto freed = Exchange::begin(*this, Exchange::Needs::Nothing).then([&](Exchange&& exchange) {
		return exchange.ask(worker::MessageKind::FreeQueue, {queue});
	});
	if (!freed) {
		end(EndReason::Protocol);  // It can not refuse that
		return errorFor(reason());
	}

	auto const lock = std::lock_guard{_mutex};
	--_queueCount;

	return Ok();
}


/// Until the worker knows it, the queue stays broken. Otherwise it could take a new batch for one of those before.
gpud::Result<uint64>
GpuContext::resetQueue(QueueId queue) {
	auto next = uint64{0};
	{
		auto  lock	= std::unique_lock{_mutex};
		auto* found = findQueue(queue);
		while (found && found->isDispatching && _reason == EndReason::None) {  // It can give its number back
			_hasRoom.wait(lock);
			found = findQueue(queue);
		}
		if (auto isAllowed = checkActive(); !isAllowed) {
			return isAllowed.moveError();
		}
		if (!found) {
			return makeError(GenericError::NOENT, "there is no such queue");
		}
		next			 = found->numbers.closeGaps();
		found->validFrom = next;
		if (found->error == 0) {
			found->error = ECANCELED;
		}
		noteTurn(*found, false);
	}

	auto reset = Exchange::begin(*this, Exchange::Needs::Nothing).then([&](Exchange&& exchange) {
		return exchange.ask(worker::MessageKind::ResetQueue, {queue, next});
	});
	if (!reset) {
		return reset.moveError();
	}

	auto const lock = std::lock_guard{_mutex};
	if (auto* const found = findQueue(queue)) {
		found->error = 0;
	}

	return Ok(uint64{next});
}


void
GpuContext::breakQueue(QueueId queue, int32 error) noexcept {
	auto const lock = std::lock_guard{_mutex};
	if (auto* const found = findQueue(queue); found && found->error == 0) {
		found->error = error;
	}
}


GpuContext::QueueInfo
GpuContext::describe(Queue const& queue) noexcept {
	return {queue.id, queue.lastAccepted, queue.validFrom, queue.error, queue.numbers.hasGap()};
}


Optional<GpuContext::QueueInfo>
GpuContext::queueInfo(QueueId queue) const noexcept {
	auto const		  lock	= std::lock_guard{_mutex};
	auto const* const found = findQueue(queue);

	return found ? Optional<QueueInfo>{describe(*found)} : none;
}


Optional<GpuContext::QueueInfo>
GpuContext::nextQueue(QueueId from) const noexcept {
	auto const lock	 = std::lock_guard{_mutex};
	auto const found = std::ranges::lower_bound(_queues, from, {}, &Queue::id);

	return found != _queues.end() ? Optional<QueueInfo>{describe(*found)} : none;
}


uint32
GpuContext::queueCount() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _queueCount;
}


/////////////////////////////////////////////////////////////
/// Programs
/////////////////////////////////////////////////////////////

GpuContext::Program const*
GpuContext::findProgram(ProgramId program) const noexcept {
	auto const found = std::ranges::lower_bound(_programs, program, {}, &Program::id);

	return found != _programs.end() && found->id == program ? &*found : nullptr;
}


GpuContext::Program*
GpuContext::findProgram(ProgramId program) noexcept {
	return const_cast<Program*>(std::as_const(*this).findProgram(program));
}


/// Whether it can be used for a command now.
gpud::Result<void>
GpuContext::checkProgram(ProgramId program) const noexcept {
	if (program == 0) {  // Only the worker knows if its backend has kernels
		return Ok();
	}
	auto const* const found = findProgram(program);
	if (!found) {
		return makeError(GenericError::NOENT, "there is no such program");
	}
	if (found->state != BuildState::Ready) {
		return makeError(GenericError::INVAL, "the program is not built");
	}

	return Ok();
}


gpud::Result<GpuContext::Program*>
GpuContext::findToChange(ProgramId program) noexcept {
	if (auto isAllowed = checkActive(); !isAllowed) {
		return isAllowed.moveError();
	}
	auto* const found = findProgram(program);
	if (!found) {
		return makeError(GenericError::NOENT, "there is no such program");
	}
	if (found->state == BuildState::Building) {
		return makeError(GenericError::BUSY, "the program is being built");
	}

	return Ok(static_cast<Program*>(found));
}


gpud::Result<ProgramId>
GpuContext::makeProgram() {
	auto const lock = std::lock_guard{_mutex};
	if (auto isAllowed = checkActive(); !isAllowed) {
		return isAllowed.moveError();
	}
	if (_programs.size() >= _settings.maxPrograms) {
		return makeError(GenericError::NOSPC, "max-programs-per-context");
	}
	if (_lastProgram >= _settings.lastProgram) {
		return makeError(GenericError::NOSPC, "no number is left for a program");
	}
	_programs.push_back(Program{.id = _lastProgram + 1});

	return Ok(ProgramId{++_lastProgram});
}


gpud::Result<void>
GpuContext::freeProgram(ProgramId program) {
	{
		auto const lock	 = std::lock_guard{_mutex};
		auto	   found = findToChange(program);
		if (!found) {
			return found.moveError();
		}
		_sourceBytes -= (*found)->sourceSize;
		_programs.erase(_programs.begin() + (*found - _programs.data()));
	}

	auto freed = Exchange::begin(*this, Exchange::Needs::Nothing).then([&](Exchange&& exchange) {
		return exchange.ask(worker::MessageKind::FreeProgram, {program});
	});
	if (!freed) {
		end(EndReason::Protocol);  // It can not refuse that
		return errorFor(reason());
	}

	return Ok();
}


gpud::Result<void>
GpuContext::emptySource(ProgramId program) noexcept {
	auto const lock	 = std::lock_guard{_mutex};
	auto	   found = findToChange(program);
	if (!found) {
		return found.moveError();
	}
	auto& item = **found;
	_sourceBytes -= item.sourceSize;
	item.sourceSize = 0;
	item.state		= BuildState::Unbuilt;
	++item.emptied;

	return Ok();
}


gpud::Result<uint64>
GpuContext::writeSource(ProgramId program, uint64 offset, MemoryView data) {
	auto emptied = uint64{0};
	{
		auto const lock	 = std::lock_guard{_mutex};
		auto	   found = findToChange(program);
		if (!found) {
			return found.moveError();
		}
		if (offset > MaxSource || data.size() > MaxSource - offset) {
			return makeError(GenericError::FBIG, "a source can have 16 MiB");
		}
		auto&	   item = **found;
		auto const size = std::max(item.sourceSize, offset + data.size());
		if (size - item.sourceSize > MaxSources - _sourceBytes) {
			return makeError(GenericError::NOMEM, "all sources of a context can have 64 MiB");
		}
		_sourceBytes += size - item.sourceSize;
		item.sourceSize = size;
		item.state		= BuildState::Unbuilt;
		emptied			= item.emptied;
	}

	for (auto done = uint64{0}; done < data.size();) {
		auto exchange = Exchange::begin(*this, Exchange::Needs::Place);
		if (!exchange) {
			return exchange.moveError();
		}

		auto const count = std::min(data.size() - done, worker::PlaceSize);
		std::memcpy((*exchange).place(), data.begin() + done, count);
		auto written = (*exchange).ask(worker::MessageKind::WriteSource,
									   {program, offset + done, count, (*exchange).placeOffset(), emptied});
		if (!written) {
			return written.moveError();
		}
		done += count;
	}

	return Ok(uint64{data.size()});
}


gpud::Result<uint64>
GpuContext::readSource(ProgramId program, uint64 offset, MutableMemoryView dest) {
	auto emptied = uint64{0};
	auto wanted	 = uint64{0};
	{
		auto const lock = std::lock_guard{_mutex};
		if (auto isAllowed = checkActive(); !isAllowed) {
			return isAllowed.moveError();
		}
		auto const* const found = findProgram(program);
		if (!found) {
			return makeError(GenericError::NOENT, "there is no such program");
		}
		emptied = found->emptied;
		wanted	= offset < found->sourceSize ? std::min(uint64{dest.size()}, found->sourceSize - offset) : 0;
	}

	for (auto done = uint64{0}; done < wanted;) {
		auto exchange = Exchange::begin(*this, Exchange::Needs::Place);
		if (!exchange) {
			return exchange.moveError();
		}

		auto const count = std::min(wanted - done, worker::PlaceSize);
		auto	   ready = (*exchange).ask(worker::MessageKind::ReadSource,
										   {program, offset + done, count, (*exchange).placeOffset(), emptied});
		if (!ready) {
			return ready.moveError();
		}
		std::memcpy(static_cast<byte*>(dest.dataAddress()) + done, (*exchange).place(), count);
		done += count;
	}

	return Ok(wanted);
}


/// The worker can change what is there at any time, so it is copied first.
Optional<worker::BuildReport>
GpuContext::parseReport(byte const* place) {
	auto report = worker::BuildReport{};
	std::memcpy(&report, place, sizeof(report));
	auto const isPossible = report.isBuilt <= 1 && report.logSize <= worker::BuildReport::MaxLog &&
							report.kernelsSize <= worker::BuildReport::MaxKernels &&
							report.detailsSize <= worker::BuildReport::MaxDetails;

	return isPossible ? Optional<worker::BuildReport>{report} : none;
}


gpud::Result<void>
GpuContext::build(ProgramId program, BuildFormat format, StringView options) {
	auto request = worker::BuildRequest{.format = format, .optionsSize = static_cast<uint32>(options.size())};
	if (options.size() > request.options.size()) {
		return makeError(GenericError::INVAL, "the options are too long");
	}
	std::ranges::copy(options, request.options.begin());

	auto emptied = uint64{0};
	{
		auto const lock	 = std::lock_guard{_mutex};
		auto	   found = findToChange(program);
		if (!found) {
			return found.moveError();
		}
		(*found)->state	 = BuildState::Building;  // From now on nobody else changes or frees it
		(*found)->format = format;
		emptied			 = (*found)->emptied;
	}

	auto exchange = Exchange::begin(*this, Exchange::Needs::BuildPlace);
	if (!exchange) {  // The context has ended
		return exchange.moveError();
	}
	std::memcpy((*exchange).place(), &request, sizeof(request));
	auto log	 = std::string{};
	auto kernels = std::string{};
	auto details = std::string{};
	auto state	 = BuildState::Failed;
	auto done =
		(*exchange).ask(worker::MessageKind::Build, {program, 0, sizeof(request), (*exchange).placeOffset(), emptied});
	if (done) {
		auto const* const place	 = (*exchange).place();
		auto const		  report = parseReport(place);
		if (!report) {
			end(EndReason::Protocol);
			return errorFor(reason());
		}
		auto const* const text = reinterpret_cast<char const*>(place) + sizeof(worker::BuildReport);
		try {
			log.assign(text, (*report).logSize);
			kernels.assign(text + (*report).logSize, (*report).kernelsSize);
			details.assign(text + (*report).logSize + (*report).kernelsSize, (*report).detailsSize);
			std::ranges::replace_if(
				kernels, [](char c) noexcept { return c < ' ' || c == '\x7F'; }, '?');  // It is in a line of a file
			state = (*report).isBuilt ? BuildState::Ready : BuildState::Failed;
		} catch (std::bad_alloc const&) { done = makeError(GenericError::NOMEM, "log"); }
	}

	auto const lock = std::lock_guard{_mutex};
	if (auto* const found = findProgram(program)) {
		found->state   = state;
		found->log	   = mv(log);
		found->kernels = mv(kernels);
		found->details = mv(details);
	}
	if (!done) {
		return done.moveError();
	}
	if (state != BuildState::Ready) {
		return makeError(GenericError::INVAL, "the compiler has refused it, see log");
	}

	return Ok();
}


Optional<GpuContext::ProgramInfo>
GpuContext::programInfo(ProgramId program) const noexcept {
	auto const		  lock	= std::lock_guard{_mutex};
	auto const* const found = findProgram(program);

	return found ? Optional<ProgramInfo>{ProgramInfo{found->id, found->state, found->sourceSize}} : none;
}


Optional<GpuContext::ProgramInfo>
GpuContext::nextProgram(ProgramId after) const noexcept {
	auto const lock	 = std::lock_guard{_mutex};
	auto const found = std::ranges::upper_bound(_programs, after, {}, &Program::id);

	return found != _programs.end() ? Optional<ProgramInfo>{ProgramInfo{found->id, found->state, found->sourceSize}}
									: none;
}


uint32
GpuContext::programCount() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return static_cast<uint32>(_programs.size());
}


std::string
GpuContext::describeBuild(ProgramId program) const {
	auto const		  lock	= std::lock_guard{_mutex};
	auto const* const found = findProgram(program);
	if (!found) {
		return {};
	}
	switch (found->state) {
	case BuildState::Unbuilt: return "state: unbuilt\n";
	case BuildState::Building: return "state: building\n";
	case BuildState::Failed: return "state: failed\n";
	case BuildState::Ready: break;
	}

	return std::string{"state: ready\nformat: "} + (found->format == BuildFormat::SpirV ? "spirv" : "opencl-c") +
		   "\nkernels: " + found->kernels + '\n';
}


std::string
GpuContext::buildLog(ProgramId program) const {
	auto const		  lock	= std::lock_guard{_mutex};
	auto const* const found = findProgram(program);

	return found ? found->log : std::string{};
}


std::string
GpuContext::describeKernels(ProgramId program) const {
	auto const		  lock	= std::lock_guard{_mutex};
	auto const* const found = findProgram(program);

	return found && found->state == BuildState::Ready ? found->details : std::string{};
}


/// The time limit of a batch begins when it could begin itself.
void
GpuContext::noteTurn(Queue& queue, bool isOneOver) noexcept {
	auto const* const first = firstPending(queue.id);
	if (!first || first->number >= queue.numbers.first()) {  // It waits for one that is missing
		queue.since = Waiting::Never;
	} else if (isOneOver || queue.since == Waiting::Never) {
		queue.since = Clock::now();
	}
}


/// The worker has accepted a batch. This comes before all that it says of its end.
void
GpuContext::accept(uint64 request, Submission const& submission) noexcept {
	// There is one, as the batch was counted
	auto const place = std::ranges::find(_batches, uint64{0}, &Batch::request);
	*place			 = {
		.request	  = request,
		.queue		  = submission.queue,
		.number		  = submission.number,
		.tag		  = submission.tag,
		.commandCount = submission.needs.commandCount,
	};
	for (auto const& part : submission.needs.buffers) {
		if (auto* const buffer = find(part.buffer)) {
			buffer->users |= uint64{1} << (place - _batches.begin());
		}
	}
	ShareStats::add(_stats->kernels, submission.needs.dispatchCount);
	ShareStats::add(_stats->bytesToDevice, submission.needs.writtenBytes);
	if (auto* const queue = findQueue(submission.queue)) {
		queue->lastAccepted = std::max(queue->lastAccepted, submission.number);
		noteTurn(*queue, false);
	}
}


/// It is over, and does not use its buffers any more.
void
GpuContext::forget(Batch& batch) noexcept {
	auto const user = uint64{1} << (&batch - _batches.data());
	for (auto& buffer : _buffers) {
		buffer.users &= ~user;
	}
	batch.request = 0;
	--_batchCount;
	if (auto* const queue = findQueue(batch.queue)) {
		--queue->pendingCount;
		noteTurn(*queue, true);
	}
}


/// @return False if this is not the batch that has to finish next in its queue.
bool
GpuContext::finishBatch(uint64 request, BatchResult result) noexcept {
	{
		auto const lock	 = std::lock_guard{_mutex};
		auto const batch = std::ranges::find(_batches, request, &Batch::request);
		if (request == 0 || batch == _batches.end() || firstPending(batch->queue) != &*batch) {
			return false;
		}
		auto* const queue = findQueue(batch->queue);
		if (!queue || batch->number >= queue->numbers.first()) {
			return false;
		}
		if (result.status != 0 && queue->error == 0 && batch->number >= queue->validFrom) {
			queue->error = result.status;
		}
		result.queue  = batch->queue;
		result.number = batch->number;
		result.tag	  = batch->tag;
		forget(*batch);
		removeUnused();
	}
	if (_settings.observer) {
		_settings.observer->onFinished(*this, result);
	}

	return true;
}


/// @return False if this command can not be the next one that is done.
bool
GpuContext::reportCommand(uint64 request, BatchResult result, uint64 command) noexcept {
	{
		auto const lock	 = std::lock_guard{_mutex};
		auto const batch = std::ranges::find(_batches, request, &Batch::request);
		if (request == 0 || batch == _batches.end() || command < batch->profiled || command >= batch->commandCount) {
			return false;
		}
		batch->profiled = static_cast<uint32>(command) + 1;
		result.queue	= batch->queue;
		result.number	= batch->number;
		result.tag		= batch->tag;
	}
	if (_settings.observer) {
		_settings.observer->onProfiled(*this, result, static_cast<uint32>(command));
	}

	return true;
}


/// The context has ended, and no batch finishes any more.
void
GpuContext::failBatches() noexcept {
	while (true) {
		auto result = BatchResult{};
		{
			auto const lock = std::lock_guard{_mutex};
			auto const some =
				std::ranges::find_if(_batches, [](auto const& item) noexcept { return item.request != 0; });
			if (some == _batches.end()) {
				break;
			}
			auto& batch	  = *firstPending(some->queue);
			result.queue  = batch.queue;
			result.number = batch.number;
			result.tag	  = batch.tag;
			result.status = errorFor(_reason).value();
			forget(batch);
		}
		if (_settings.observer) {
			_settings.observer->onFinished(*this, result);
		}
	}
	if (_settings.observer) {
		_settings.observer->onEnded(*this);
	}
}


/// @return False if nobody waits for this answer.
bool
GpuContext::answer(uint64 number, int32 status) noexcept {
	auto& request = _requests[number % MaxRequests];
	{
		auto const lock = std::lock_guard{_mutex};
		if (request.state == Request::State::Abandoned) {
			return true;
		}
		if (request.state != Request::State::Waiting || request.number != number) {
			return false;
		}
		if (request.submission && status == 0) {
			accept(number, *request.submission);
		}
		request.status = status;
		request.state  = Request::State::Done;
	}
	request.isOver.release();

	return true;
}


/// The context has ended, so nothing new begins. Who waits for room is woken by those that give theirs back.
void
GpuContext::abandonRequests() noexcept {
	for (auto& request : _requests) {
		{
			auto const lock = std::lock_guard{_mutex};
			if (request.state != Request::State::Waiting) {
				continue;
			}
			request.state = Request::State::Abandoned;
		}
		request.isOver.release();
	}
}


GpuContext::Waiting
GpuContext::waiting() const noexcept {
	auto	   result = Waiting{};
	auto const lock	  = std::lock_guard{_mutex};
	for (auto const& queue : _queues) {
		result.batchSince = std::min(result.batchSince, queue.since);
	}
	if (_freeRequests.size() == MaxRequests) {
		return result;
	}
	for (auto const& request : _requests) {
		if (request.state == Request::State::Waiting) {
			auto& since = request.isBuild ? result.buildSince : result.requestSince;
			since		= std::min(since, request.sentAt);
		}
	}

	return result;
}
