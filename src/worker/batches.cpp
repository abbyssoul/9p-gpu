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
#include "batches.hpp"

#include "../batch.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <bitset>
#include <cerrno>
#include <cstring>
#include <utility>

using namespace Solace;
using namespace gpud::worker;
namespace command = gpud::command;


namespace {

using Prepared = Solace::Result<std::unique_ptr<GpuCommand>, Error>;

/// Makes commands for the GPU from those of a batch. The bound program and its arguments hold until others are set.
class Preparer final {
public:
	explicit Preparer(GpuBackend& backend) noexcept
		: _backend{backend} {}

	Prepared operator() (command::BindProgram const& bind) {
		_kernel			 = KernelRun{};
		_kernel.program	 = bind.program;
		_kernel.nameSize = bind.kernel.size();
		std::ranges::copy(bind.kernel, _kernel.name.begin());
		_isSet.reset();
		return nothing();
	}

	Prepared operator() (command::SetBuffer const& buffer) {
		return set(buffer.index,
				   {.kind = KernelArgument::Kind::Buffer, .value = buffer.buffer, .offset = buffer.offset});
	}

	Prepared operator() (command::SetScalar const& scalar) {
		auto const size		= scalar.value.size();
		auto	   argument = KernelArgument{.kind = KernelArgument::Kind::Value, .size = static_cast<uint32>(size)};
		std::memcpy(&argument.value, scalar.value.dataAddress(), std::min(size, size_t{sizeof(argument.value)}));
		argument.data = scalar.value.dataAddress();
		return set(scalar.index, argument);
	}

	Prepared operator() (command::SetLocal const& local) {
		return set(local.index, {.kind = KernelArgument::Kind::Local, .value = local.bytes});
	}

	Prepared operator() (command::Dispatch const& dispatch) {
		auto const count = _isSet.count();
		if (count < _isSet.size() && (_isSet >> count).any()) {
			return makeError(GenericError::INVAL, "an argument is missing");
		}
		_kernel.argumentCount = static_cast<uint32>(count);
		_kernel.dimensions	  = dispatch.dimensions;
		_kernel.hasLocal	  = dispatch.hasLocal ? 1 : 0;
		_kernel.offset		  = dispatch.offset;
		_kernel.global		  = dispatch.global;
		_kernel.local		  = dispatch.local;
		return _backend.prepare(_kernel);
	}

	Prepared operator() (command::Barrier const&) { return _backend.prepareBarrier(); }
	Prepared operator() (command::Copy const& copy) { return _backend.prepare(copy); }
	Prepared operator() (command::Fill const& fill) { return _backend.prepare(fill); }
	Prepared operator() (command::Write const& write) { return _backend.prepare(write); }

private:
	static Prepared nothing() { return Ok(std::unique_ptr<GpuCommand>{}); }

	Prepared set(uint32 index, KernelArgument const& argument) {
		_kernel.arguments[index] = argument;
		_isSet.set(index);
		return nothing();
	}

	GpuBackend&							 _backend;
	KernelRun							 _kernel{};
	std::bitset<KernelRun::MaxArguments> _isSet{};
};

int32
statusOf(Error const& error) noexcept {
	return error.value();
}

/// From when the first one began to when the last one ended. Zeros mean that nobody knows.
void
extend(GpuTimes& all, GpuTimes const& one) noexcept {
	if (one.ended == 0) {
		return;
	}
	if (all.ended == 0) {
		all = one;
		return;
	}
	all.submitted = std::min(all.submitted, one.submitted);
	all.started	  = std::min(all.started, one.started);
	all.ended	  = std::max(all.ended, one.ended);
}

}  // anonymous namespace


Solace::Result<PreparedBatch, Error>
PreparedBatch::make(GpuBackend& backend, MemoryView bytes) {
	auto batch = PreparedBatch{};
	batch._bytes.assign(bytes.begin(), bytes.end());
	auto reader = gpud::BatchReader::open(wrapMemory(std::as_const(batch._bytes).data(), batch._bytes.size()));
	if (!reader) {
		return reader.moveError();
	}
	batch._isProfiled = ((*reader).header().flags & gpud::BatchHeader::Profile) != 0;

	auto preparer = Preparer{backend};
	for (uint32 index = 0;; ++index) {
		auto next = (*reader).next();
		if (!next) {
			return next.moveError();
		}
		if (!*next) {
			break;
		}
		auto const& what	= **next;
		auto		command = std::visit(preparer, what);
		if (!command) {
			return command.moveError();
		}
		if (*command) {
			batch._steps.push_back({index, !std::holds_alternative<command::Barrier>(what), command.moveResult()});
		}
	}

	return Ok(mv(batch));
}


PreparedBatch::Outcome
PreparedBatch::run(GpuQueue& queue, Message report, void (*send)(Message const&)) const {
	auto failed	 = int32{0};
	auto started = size_t{0};
	for (; started < _steps.size(); ++started) {
		if (auto done = _steps[started].command->start(queue); !done) {
			failed = statusOf(done.getError());
			break;
		}
	}
	queue.flush();

	auto outcome = Outcome{};
	for (size_t i = 0; i < started; ++i) {
		auto const& step  = _steps[i];
		auto const	done  = step.command->finish();
		auto const	times = done ? *done : GpuTimes{};
		report.status	  = done ? 0 : statusOf(done.getError());
		if (outcome.status == 0) {
			outcome.status = report.status;
		}
		extend(outcome.times, times);
		if (_isProfiled && step.isWork) {
			report.kind	  = MessageKind::Profiled;
			report.values = {times.submitted, times.started, times.ended, step.index, 0};
			send(report);
		}
	}
	if (outcome.status == 0) {  // What failed while it was started comes after all that had been
		outcome.status = failed;
	}

	return outcome;
}


BatchQueue::BatchQueue(std::unique_ptr<GpuQueue> queue, Send send)
	: _queue{mv(queue)}
	, _send{send}
	, _thread{[this]() noexcept { run(); }} {}


BatchQueue::~BatchQueue() {
	{
		auto const lock = std::lock_guard{_mutex};
		_isStopped		= true;
	}
	_hasNews.notify_one();
	_thread.join();
}


bool
BatchQueue::add(std::uint64_t number, Entry&& entry) {
	{
		auto const lock = std::lock_guard{_mutex};
		if (!_waiting.try_emplace(number, mv(entry)).second) {
			return false;
		}
	}
	_hasNews.notify_one();

	return true;
}


bool
BatchQueue::push(std::uint64_t number, std::uint64_t request, PreparedBatch&& batch) {
	return add(number, {request, std::make_unique<PreparedBatch>(mv(batch))});
}


bool
BatchQueue::skip(std::uint64_t number) {
	return add(number, {});
}


void
BatchQueue::reset(std::uint64_t next) noexcept {
	{
		auto const lock = std::lock_guard{_mutex};
		_resetTo		= next;
	}
	_hasNews.notify_one();
}


bool
BatchQueue::isTurnOfFirst() const noexcept {
	if (_waiting.empty()) {
		return false;
	}
	auto const first = _waiting.begin()->first;

	return _resetTo != 0 ? first < _resetTo : first == _expected;  // What comes after a reset has to wait for that
}


void
BatchQueue::run() noexcept {
	while (true) {
		auto entry = Entry{};
		{
			auto lock = std::unique_lock{_mutex};
			_hasNews.wait(lock, [this]() noexcept { return _isStopped || isTurnOfFirst() || _resetTo != 0; });
			if (_isStopped) {
				return;
			}
			if (!isTurnOfFirst()) {
				_expected = std::exchange(_resetTo, 0);
				_isBroken = false;
				continue;
			}
			auto const first = _waiting.begin();
			_isBroken |= first->first != _expected;  // The one before it will not come
			_expected = first->first + 1;
			entry	  = mv(first->second);
			_waiting.erase(first);
		}
		if (entry.request == 0) {
			_isBroken = true;
			continue;
		}

		auto message	= Message{};
		message.request = entry.request;
		if (_isBroken) {
			message.status = ECANCELED;
		} else {
			auto const outcome = entry.batch->run(*_queue, message, _send);
			message.status	   = outcome.status;
			message.values	   = {outcome.times.submitted, outcome.times.started, outcome.times.ended, 0, 0};
			_isBroken		   = outcome.status != 0;
		}
		entry.batch.reset();  // First, as the daemon then counts its buffers as free
		message.kind = MessageKind::Finished;
		_send(message);
	}
}
