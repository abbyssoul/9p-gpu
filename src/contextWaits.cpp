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
#include "contextWaits.hpp"

#include "context.hpp"

#include <solace/posixErrorDomain.hpp>

#include <utility>

#include <sys/eventfd.h>

using namespace Solace;
using namespace gpud;


gpud::Result<std::shared_ptr<ReadyWaits>>
ReadyWaits::make() {
	auto event = Descriptor{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
	if (!event.isOpen()) {
		return makeErrno("waits");
	}

	return Ok(std::make_shared<ReadyWaits>(PassKey{}, mv(event)));
}


void
ReadyWaits::signal() noexcept {
	auto const					one = uint64{1};
	[[maybe_unused]] auto const written =
		::write(_event.get(), &one, sizeof(one));  // It only fails if it is set anyway
}


void
ReadyWaits::take() noexcept {
	auto						ignored = uint64{0};
	[[maybe_unused]] auto const size	= ::read(_event.get(), &ignored, sizeof(ignored));  // First, to miss none
	while (auto* const listener = next()) {
		listener->onReady();  // It can destroy any wait
	}
}


/// @return Null if there are no more.
kasofs::FileWait::Listener*
ReadyWaits::next() noexcept {
	auto const lock = std::lock_guard{_mutex};
	if (_ready.empty()) {
		return nullptr;
	}

	auto& wait = *_ready.front();
	wait.leave();

	return std::exchange(wait._listener, nullptr);
}


void
ContextWaits::onStarted(GpuContext&) noexcept {
	{
		auto const lock = std::lock_guard{_ready->_mutex};
		if (_forStart.empty()) {
			return;
		}
		while (!_forStart.empty()) {
			_forStart.front()->moveTo(_ready->_ready);
		}
	}
	_ready->signal();
}


/// Also called for each command that ends with the context. So no wait is left then.
void
ContextWaits::onFinished(GpuContext&, CommandResult const& result) noexcept {
	auto isAnyOver = false;
	{
		auto const lock = std::lock_guard{_ready->_mutex};
		_lastFinished	= result.number;
		if (result.status != 0) {
			if (_queueError == 0) {
				_queueError = result.status;
			}
			for (auto* const wait : _forCommands) {  // All of them wait for this one too
				if (wait->_error == 0) {
					wait->_error = result.status;
				}
			}
		}
		while (!_forCommands.empty() && _forCommands.front()->_command <= _lastFinished) {
			_forCommands.front()->moveTo(_ready->_ready);
			isAnyOver = true;
		}
	}
	if (isAnyOver) {
		_ready->signal();
	}
}


void
ContextWaits::breakQueue(int32 error) noexcept {
	auto const lock = std::lock_guard{_ready->_mutex};
	if (_queueError == 0) {
		_queueError = error;
	}
}


void
ContextWaits::resetQueue() noexcept {
	auto const lock = std::lock_guard{_ready->_mutex};
	_queueError		= 0;
}


bool
ContextWaits::isQueueBroken() const noexcept {
	auto const lock = std::lock_guard{_ready->_mutex};
	return _queueError != 0;
}


ContextWait::ContextWait(std::shared_ptr<Context> context)
	: _context{mv(context)} {}


ContextWait::~ContextWait() {
	auto const lock = std::lock_guard{_context->waits()._ready->_mutex};
	leave();
}


void
ContextWait::start(Listener& listener) noexcept {
	auto& waits	 = _context->waits();
	auto& ready	 = *waits._ready;
	auto  isOver = false;
	{
		auto const	lock = std::lock_guard{ready._mutex};
		auto* const list = begin(waits);
		_listener		 = &listener;
		isOver			 = list == nullptr;
		moveTo(isOver ? ready._ready : *list);
	}
	if (isOver) {
		ready.signal();
	}
}


void
ContextWait::moveTo(List& list) noexcept {
	list.splice(list.end(), *_list, _entry);
	_list = &list;
}


void
ContextWait::leave() noexcept {
	if (_list != &_own) {
		moveTo(_own);
	}
}


ReadyWaits::List*
ContextWait::waitForCommands(ContextWaits& waits, uint64 last) noexcept {
	_command = last;
	_error	 = waits._queueError;

	return _command > waits._lastFinished ? &waits._forCommands : nullptr;
}


ReadyWaits::List*
StartWait::begin(ContextWaits& waits) noexcept {
	return context().gpu().state() == ContextState::Starting ? &waits._forStart : nullptr;
}


/// What came of the start is what a read returns now.
gpud::Result<void>
StartWait::take() {
	return Ok();
}


/// The server starts this once all that came before it is done. So the number is not known earlier.
ReadyWaits::List*
CommandWait::begin(ContextWaits& waits) noexcept {
	return waitForCommands(waits, context().gpu().lastCommand());
}


gpud::Result<void>
CommandWait::take() {
	if (auto const reason = context().gpu().reason(); reason != EndReason::None) {
		return errorFor(reason);
	}
	if (auto const error = errorOfCommands(); error != 0) {
		return makeError(static_cast<GenericError>(error), "queue");
	}

	return Ok();
}
