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
 * lib9pgpu-ocl: a thread for each queue, which gathers commands into batches
 *	@file		queue.cpp
 ******************************************************************************/
#include "api.hpp"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <utility>

using namespace ninepgpu;
using namespace ninepgpu::ocl;
using Solace::mv;


namespace {

/// While so many batches are under way, commands wait for others, as long as the program does not ask for more.
constexpr auto BatchesAtOnce = size_t{2};

/// As many are sent without waiting for more. With times, each command has a record, and the server keeps 1024.
constexpr auto EnoughCommands	   = size_t{1024};
constexpr auto EnoughTimedCommands = size_t{64};
static_assert(EnoughTimedCommands * RemoteQueue::MaxPending < 1024);

constexpr auto HeadSize = size_t{96};  // More than any command has beside its data

size_t
sizeOf(gpud::BatchCommand const& command) noexcept {
	using namespace gpud::command;
	if (auto const* const write = std::get_if<Write>(&command)) {
		return HeadSize + write->data.size();
	}
	if (auto const* const scalar = std::get_if<SetScalar>(&command)) {
		return HeadSize + scalar->value.size();
	}
	auto const* const bind = std::get_if<BindProgram>(&command);
	return HeadSize + (bind ? bind->kernel.size() : 0);
}

}  // namespace


/// A batch that is being made, and whose commands it has.
struct _cl_command_queue::Gathered {
	struct Part {
		Command		   command{};
		Solace::uint32 last{0};  //!< Its last one in the batch
	};

	explicit Gathered(bool isProfiled)
		: flags{isProfiled ? gpud::BatchHeader::Profile : Solace::uint16{0}} {}

	bool isFull(size_t more, size_t moreBytes) const noexcept {
		return bytes + moreBytes > gpud::BatchReader::MaxBytes - sizeof(gpud::BatchHeader) ||
			   count + more > gpud::BatchReader::MaxCommands;
	}

	void add(gpud::BatchCommand const& command) {
		batch.add(command);
		bytes += sizeOf(command);
		++count;
	}

	void clear() {
		batch = BatchBuilder{0, flags};
		count = 0;
		bytes = 0;
		parts.clear();
	}

	Solace::uint16 const flags;
	BatchBuilder		 batch{0, flags};
	size_t				 count{0};
	size_t				 bytes{0};
	std::vector<Part>	 parts{};
};


_cl_command_queue::_cl_command_queue(cl_context ofContext, std::shared_ptr<Lane> ofServer,
									 cl_command_queue_properties asked)
	: Object{Type}
	, context{ofContext}
	, properties{asked}
	, lane{mv(ofServer)}
	, _thread{[this]() { run(); }} {}


/// Nobody refers to it, so there are no commands: their events would.
_cl_command_queue::~_cl_command_queue() {
	{
		auto const lock = std::lock_guard{_mutex};
		_isOver			= true;
		_hasNews.notify_all();
	}
	_thread.join();
	context->giveBack(*lane);
}


void
_cl_command_queue::push(Command&& command) {
	auto const lock = std::lock_guard{_mutex};
	_commands.push_back(mv(command));
	++_unfinished;
	_hasNews.notify_all();
}


void
_cl_command_queue::flush() {
	auto const lock = std::lock_guard{_mutex};
	if (!_commands.empty() || _gathered > 0) {
		_wantsFlush = true;
		_hasNews.notify_all();
	}
}


void
_cl_command_queue::finish() {
	flush();
	auto lock = std::unique_lock{_mutex};
	_hasNews.wait(lock, [this]() noexcept { return _unfinished == 0; });
}


void
_cl_command_queue::run() {
	auto	   gathered = Gathered{isProfiled()};
	auto const enough	= isProfiled() ? EnoughTimedCommands : EnoughCommands;
	while (true) {
		auto command = Command{};
		auto isNone	 = false;
		{
			auto lock = std::unique_lock{_mutex};
			_gathered = gathered.parts.size();
			_hasNews.wait(lock, [&]() noexcept {
				return _isOver || !_commands.empty() || (_gathered > 0 && (_wantsFlush || _sent < BatchesAtOnce));
			});
			if (_commands.empty()) {
				if (_gathered == 0) {
					return;
				}
				isNone		= true;
				_wantsFlush = false;
			} else {
				command = mv(_commands.front());
				_commands.pop_front();
			}
		}
		if (isNone) {
			send(gathered);
			continue;
		}

		auto hasFailed = false;
		for (auto const& other : command.waits) {
			if (other->status > CL_COMPLETE && other->queue.get() != this) {
				send(gathered);  // It can wait for these
				if (!other->queue.isNone()) {
					other->queue->flush();
				}
				other->wait();
			}
			hasFailed = hasFailed || other->status < 0;
		}
		if (hasFailed) {
			command.event->become(CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST);
			auto const lock = std::lock_guard{_mutex};
			--_unfinished;
			_hasNews.notify_all();
		} else if (command.direct) {
			send(gathered);
			doDirectly(command);
		} else {
			add(gathered, mv(command));
			if (gathered.parts.size() >= enough || gathered.count >= enough * 16) {
				send(gathered);
			}
		}
	}
}


/// A kernel and its arguments have to be in one batch. Only copies and writes can be so many that they need more.
void
_cl_command_queue::add(Gathered& gathered, Command&& command) {
	auto bytes = size_t{0};
	for (auto const& one : command.batched) {
		bytes += sizeOf(one);
	}
	if (gathered.isFull(command.batched.size(), bytes)) {
		send(gathered);
	}
	for (auto const& one : command.batched) {
		if (gathered.isFull(1, sizeOf(one))) {
			send(gathered);
		}
		gathered.add(one);
	}
	gathered.parts.push_back({.command = mv(command), .last = static_cast<Solace::uint32>(gathered.count - 1)});
}


void
_cl_command_queue::send(Gathered& gathered) {
	if (gathered.count == 0) {
		return;
	}
	auto const time = nowNs();
	for (auto& part : gathered.parts) {
		part.command.event->submitted = time;
		part.command.event->become(CL_SUBMITTED);
	}
	{
		auto const lock = std::lock_guard{_mutex};
		++_sent;
	}
	auto parts = std::make_shared<std::vector<Gathered::Part>>(mv(gathered.parts));
	lane->submit(gathered.batch, [kept = Ref{this}, parts](int error, std::vector<Event> const& times) {
		auto const ended  = nowNs();
		auto&	   offset = kept->context->clockOffset;
		if (!times.empty() && times.back().endNs != 0) {
			offset = std::min(offset.load(), static_cast<std::int64_t>(ended - times.back().endNs));
		}
		if (error != 0) {
			explain("a batch has failed: " + std::string{std::strerror(error)});
		}
		for (auto& part : *parts) {
			auto&	   event = *part.command.event;
			auto const found = std::ranges::find(times, part.last, &Event::command);
			if (found != times.end() && found->endNs != 0) {
				auto const moved = [&](Solace::uint64 ns) noexcept { return ns + static_cast<cl_ulong>(offset); };
				event.started	 = std::max(moved(found->startNs), event.submitted.load());
				event.ended		 = std::max(event.started + (found->endNs - found->startNs), event.started.load());
			} else {
				event.started = event.submitted.load();
				event.ended	  = ended;
			}
			event.become(error == 0 ? CL_COMPLETE : toClError(error));
		}
		auto const count = parts->size();
		parts->clear();  // Before the queue looks as if all was done
		auto const lock = std::lock_guard{kept->_mutex};
		--kept->_sent;
		kept->_unfinished -= count;
		kept->_hasNews.notify_all();
	});
	gathered.clear();
}


void
_cl_command_queue::doDirectly(Command& command) {
	{
		auto lock = std::unique_lock{_mutex};
		_hasNews.wait(lock, [this]() noexcept { return _sent == 0; });
	}
	auto& event		= *command.event;
	event.submitted = nowNs();
	event.become(CL_SUBMITTED);
	event.started	 = nowNs();
	auto const error = command.direct(*context->remote);
	event.ended		 = nowNs();
	if (error != 0) {
		explain("a transfer has failed: " + std::string{std::strerror(error)});
	}
	event.become(toClError(error));
	command			= Command{};
	auto const lock = std::lock_guard{_mutex};
	--_unfinished;
	_hasNews.notify_all();
}


/////////////////////////////////////////////////////////////
/// For all functions that give a queue something to do
/////////////////////////////////////////////////////////////

cl_int
ninepgpu::ocl::enqueue(cl_command_queue queue, cl_command_type type, Command&& command, cl_uint waitCount,
					   cl_event const* waits, cl_event* event, bool isBlocking) {
	if (!isValid(queue)) {
		return CL_INVALID_COMMAND_QUEUE;
	}
	if ((waitCount == 0) != (waits == nullptr)) {
		return CL_INVALID_EVENT_WAIT_LIST;
	}
	for (auto* const other : std::span{waits, waitCount}) {
		if (!isValid(other)) {
			return CL_INVALID_EVENT_WAIT_LIST;
		}
		if (other->context.get() != queue->context.get()) {
			return CL_INVALID_CONTEXT;
		}
		command.waits.emplace_back(other);
	}

	auto made	  = Ref<_cl_event>::adopt(new _cl_event{queue->context.get(), queue, type});
	command.event = made;
	queue->push(mv(command));
	auto status = cl_int{CL_SUCCESS};
	if (isBlocking) {
		queue->flush();
		status = std::min(made->wait(), CL_SUCCESS);
	}
	if (event) {
		*event = made.release();
	}

	return status;
}


cl_int
ninepgpu::ocl::takeBuffer(cl_command_queue queue, cl_mem handle, size_t offset, size_t size, Command& command) {
	if (!isValid(queue)) {
		return CL_INVALID_COMMAND_QUEUE;
	}
	auto buffer = findBuffer(handle);
	if (buffer.isNone()) {
		return CL_INVALID_MEM_OBJECT;
	}
	if (buffer->context.get() != queue->context.get()) {
		return CL_INVALID_CONTEXT;
	}
	if (size == 0 || offset > buffer->bytes || size > buffer->bytes - offset) {
		return CL_INVALID_VALUE;
	}
	command.buffers.push_back(mv(buffer));

	return CL_SUCCESS;
}
