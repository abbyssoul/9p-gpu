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
#include <span>
#include <utility>

#include <sys/socket.h>

using namespace Solace;
using namespace gpud;


StringLiteral
gpud::nameOf(EndReason reason) noexcept {
	switch (reason) {
	case EndReason::None: return "none";
	case EndReason::Closed: return "closed";
	case EndReason::KernelTimeout: return "kernel-timeout";
	case EndReason::WorkerTimeout: return "worker-timeout";
	case EndReason::WorkerExit: return "worker-exit";
	case EndReason::Protocol: return "protocol";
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
	enum class Needs : byte { Nothing, Place };

	/// Wait until there is room for it.
	static auto begin(GpuContext& context, Needs needs) -> gpud::Result<Exchange> {
		auto lock	   = std::unique_lock{context._mutex};
		auto isAllowed = context.checkActive();
		while (isAllowed && (context._freeRequests.empty() || (needs == Needs::Place && context._freePlaces.empty()))) {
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
			if (_place != NoPlace) {
				_context->_freePlaces.push_back(_place);
			}
		}
		_context->_hasRoom.notify_all();  // Those who wait can need different things
	}

	uint64 placeOffset() const noexcept { return _place * worker::PlaceSize; }
	byte*  place() const noexcept { return _context->_memory.data() + placeOffset(); }

	/// Ask, and wait for the answer. @return An error of the worker, or why the context has ended.
	gpud::Result<void> ask(worker::MessageKind kind, std::array<uint64, 5> const& values,
						   Submission* submission = nullptr) {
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
	, _socket{mv(socket)}
	, _workerSocket{mv(workerSocket)}
	, _memory{mv(memory)}
	, _charge{mv(charge)} {
	// Later, nothing is allocated for them
	_buffers.reserve(settings.maxBuffers);
	_freeRequests.reserve(MaxRequests);
	for (auto i = MaxRequests; i > 0; --i) {
		_freeRequests.push_back(i - 1);
	}
	auto const places = _memory.size() / worker::PlaceSize;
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
GpuContext::lastCommand() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _lastCommand;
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


/// Forget the buffers that were freed, if no command uses them any more, and give their bytes back.
void
GpuContext::removeUnused() noexcept {
	std::erase_if(_buffers, [this](Buffer const& buffer) noexcept {
		auto const isUnused = buffer.state == Buffer::State::Freed && buffer.lastUse <= _finishedCommands;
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
		done += count;
	}

	return Ok(wanted);
}


/// Whether all can be used now. Its sizes have to be possible.
bool
GpuContext::hasBuffersOf(KernelRun const& kernel) const noexcept {
	auto const arguments = std::span{kernel.arguments}.first(kernel.argumentCount);

	return std::ranges::all_of(arguments, [this](KernelArgument const& argument) noexcept {
		return argument.kind != KernelArgument::Kind::Buffer || findUsable(argument.value);
	});
}


gpud::Result<uint64>
GpuContext::run(KernelRun const& kernel, uint64 tag) {
	if (!worker::hasPossibleSizes(kernel)) {
		return makeError(GenericError::INVAL, "these sizes are not possible");
	}
	{
		auto const lock = std::lock_guard{_mutex};
		if (auto isAllowed = checkActive(); !isAllowed) {
			return isAllowed.moveError();
		}
		if (kernel.program != 0) {  // Until Phase 2, there are only the kernels of the backend
			return makeError(GenericError::NOENT, "there is no such program");
		}
		if (!hasBuffersOf(kernel)) {
			return makeError(GenericError::NOENT, "there is no such buffer");
		}
		if (_commandCount >= MaxCommands) {
			return makeError(GenericError::BUSY, "too many commands are not done yet");
		}
		++_commandCount;
	}

	auto submission = Submission{kernel, tag};
	auto accepted	= Exchange::begin(*this, Exchange::Needs::Place).then([&](Exchange&& exchange) {
		std::memcpy(exchange.place(), &kernel, sizeof(kernel));
		return exchange.ask(worker::MessageKind::Run, {0, 0, sizeof(kernel), exchange.placeOffset()}, &submission);
	});
	if (accepted) {
		return Ok(uint64{submission.number});
	}

	auto const lock = std::lock_guard{_mutex};
	--_commandCount;
	auto const error = accepted.getError().value();  // Only the worker refuses with one of these
	if (error == ENOENT) {
		auto const wasFreed = !hasBuffersOf(kernel);  // Since it was looked at above
		return makeError(GenericError::NOENT, wasFreed ? StringLiteral{"there is no such buffer"}
													   : StringLiteral{"there is no such kernel"});
	}
	if (error == EINVAL) {
		return makeError(GenericError::INVAL, "the kernel does not take these sizes or arguments");
	}

	return accepted.moveError();
}


/// The worker has accepted a command. This comes before all that it says of its end.
void
GpuContext::accept(uint64 request, Submission& submission) noexcept {
	if (_acceptedCount == 0) {
		_commandSince = Clock::now();
	}
	submission.number										  = ++_lastCommand;
	_commands[(_firstCommand + _acceptedCount) % MaxCommands] = Command{request, submission.number, submission.tag};
	++_acceptedCount;

	for (uint32 i = 0; i < submission.kernel.argumentCount; ++i) {
		auto const& argument = submission.kernel.arguments[i];
		if (argument.kind != KernelArgument::Kind::Buffer) {
			continue;
		}
		if (auto* const buffer = find(argument.value)) {
			buffer->lastUse = submission.number;
		}
	}
}


/// @return False if this is not the command that has to finish next.
bool
GpuContext::finishCommand(uint64 request, CommandResult result) noexcept {
	{
		auto const lock = std::lock_guard{_mutex};
		if (_acceptedCount == 0 || _commands[_firstCommand].request != request) {
			return false;
		}
		result.number = _commands[_firstCommand].number;
		result.tag	  = _commands[_firstCommand].tag;
		_firstCommand = (_firstCommand + 1) % MaxCommands;
		--_acceptedCount;
		--_commandCount;
		++_finishedCommands;
		_commandSince = Clock::now();  // The next one could begin now
		removeUnused();
	}
	if (_settings.observer) {
		_settings.observer->onFinished(*this, result);
	}

	return true;
}


/// The context has ended, and no command finishes any more.
void
GpuContext::failCommands() noexcept {
	while (true) {
		auto result = CommandResult{};
		{
			auto const lock = std::lock_guard{_mutex};
			if (_acceptedCount == 0) {
				return;
			}
			result.tag	  = _commands[_firstCommand].tag;
			result.number = _commands[_firstCommand].number;
			result.status = errorFor(_reason).value();
			_firstCommand = (_firstCommand + 1) % MaxCommands;
			--_acceptedCount;
			--_commandCount;
		}
		if (_settings.observer) {
			_settings.observer->onFinished(*this, result);
		}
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
	if (_acceptedCount > 0) {
		result.commandSince = _commandSince;
	}
	if (_freeRequests.size() == MaxRequests) {
		return result;
	}
	for (auto const& request : _requests) {
		if (request.state == Request::State::Waiting) {
			result.requestSince = std::min(result.requestSince, request.sentAt);
		}
	}

	return result;
}
