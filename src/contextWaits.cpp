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
		if (_waiting.empty()) {
			return;
		}
		while (!_waiting.empty()) {
			_waiting.front()->moveTo(_ready->_ready);
		}
	}
	_ready->signal();
}


ContextWait::ContextWait(std::shared_ptr<Context> context)
	: _context{mv(context)} {}


ContextWait::~ContextWait() {
	auto const lock = std::lock_guard{_context->waits()._ready->_mutex};
	leave();
}


/// The supervisor changes the state first, and then takes the mutex to look for waits. Here it is the other way round,
/// so one of both sees the other.
void
ContextWait::start(Listener& listener) noexcept {
	auto& waits	  = _context->waits();
	auto  hasOver = false;
	{
		auto const lock = std::lock_guard{waits._ready->_mutex};
		_listener		= &listener;
		hasOver			= _context->gpu().state() != ContextState::Starting;
		moveTo(hasOver ? waits._ready->_ready : waits._waiting);
	}
	if (hasOver) {
		waits._ready->signal();
	}
}


/// What came of the start is what a read returns now.
gpud::Result<void>
ContextWait::take() {
	return Ok();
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
