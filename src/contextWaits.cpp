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

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

#include <sys/eventfd.h>

using namespace Solace;
using namespace gpud;


gpud::Result<std::shared_ptr<ReadyWaits>>
ReadyWaits::make() {
	auto event = Descriptor{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
	auto news  = Descriptor{::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
	if (!event.isOpen() || !news.isOpen()) {
		return makeErrno("waits");
	}

	return Ok(std::make_shared<ReadyWaits>(PassKey{}, mv(event), mv(news)));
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
ReadyWaits::signalNews() noexcept {
	auto const					one		= uint64{1};
	[[maybe_unused]] auto const written = ::write(_news.get(), &one, sizeof(one));
}


void
ReadyWaits::takeNews(kasofs::FunctionRef<void(uint64)> const& visitor) {
	auto						ignored = uint64{0};
	[[maybe_unused]] auto const size	= ::read(_news.get(), &ignored, sizeof(ignored));  // First, to miss none
	for (auto const& watched : _watched) {
		auto hasNews = false;
		{
			auto const lock = std::lock_guard{_mutex};
			hasNews			= std::exchange(watched.queue->_hasNews, false);
		}
		if (hasNews) {
			visitor(watched.fileId);
		}
	}
}


void
ReadyWaits::unwatch(uint64 fileId) noexcept {
	auto const found = std::ranges::find(_watched, fileId, &Watched::fileId);
	if (found == _watched.end()) {
		return;
	}

	{
		auto const lock			 = std::lock_guard{_mutex};
		found->queue->_isWatched = false;
		found->queue->_hasNews	 = false;
	}
	std::swap(*found, _watched.back());
	_watched.pop_back();
}


/////////////////////////////////////////////////////////////
/// What the supervisor tells
/////////////////////////////////////////////////////////////

void
QueueWaits::add(QueueEvent const& event) noexcept {
	if (!_events.empty()) {
		_events[_eventCount % _events.size()] = event;
		++_eventCount;
	}
}


ContextWaits::ContextWaits(std::shared_ptr<ReadyWaits> ready)
	: _ready{mv(ready)} {
	_queues.emplace(0, std::make_shared<QueueWaits>());
}


QueueWaits*
ContextWaits::find(QueueId queue) const noexcept {
	auto const found = _queues.find(queue);
	return found != _queues.end() ? found->second.get() : nullptr;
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


namespace {

QueueEvent
makeEvent(BatchResult const& result, uint32 command) noexcept {
	return {result.number,
			static_cast<uint32>(command),
			static_cast<uint32>(result.status),
			result.submittedNs,
			result.startNs,
			result.endNs};
}

}  // anonymous namespace


/// Also called for each batch that ends with the context. So no wait for batches is left then.
void
ContextWaits::onFinished(GpuContext&, BatchResult const& result) noexcept {
	auto isAnyOver = false;
	auto isNews	   = false;
	{
		auto const	lock  = std::lock_guard{_ready->_mutex};
		auto* const queue = find(result.queue);
		if (!queue) {
			return;
		}
		queue->_lastFinished = result.number;
		isNews				 = queue->noteNews();
		queue->add(makeEvent(result, QueueEvent::WholeBatch));
		if (result.status != 0) {
			for (auto* const wait : queue->_forBatches) {  // All of them wait for this one too
				if (wait->_error == 0 && result.number >= wait->_firstBatch) {
					wait->_error = result.status;
				}
			}
		}
		auto& waits = queue->_forBatches;
		while (!waits.empty() && waits.front()->_lastBatch <= result.number) {
			waits.front()->moveTo(_ready->_ready);
			isAnyOver = true;
		}
		while (!queue->_forEvents.empty()) {
			queue->_forEvents.front()->moveTo(_ready->_ready);
			isAnyOver = true;
		}
	}
	if (isAnyOver) {
		_ready->signal();
	}
	if (isNews) {
		_ready->signalNews();
	}
}


/// Readers learn of it with the batch: to wake them for each of thousands would take longer than the commands.
void
ContextWaits::onProfiled(GpuContext&, BatchResult const& result, uint32 command) noexcept {
	auto const lock = std::lock_guard{_ready->_mutex};
	if (auto* const queue = find(result.queue)) {
		queue->add(makeEvent(result, command));
	}
}


bool
ContextWaits::endAll(QueueWaits& queue) noexcept {
	queue._isOver = true;
	for (auto* const list : {&queue._forBatches, &queue._forEvents}) {
		while (!list->empty()) {
			list->front()->moveTo(_ready->_ready);
		}
	}

	return queue.noteNews();
}


void
ContextWaits::onEnded(GpuContext&) noexcept {
	auto isNews = false;
	{
		auto const lock = std::lock_guard{_ready->_mutex};
		for (auto const& [id, queue] : _queues) {
			isNews = endAll(*queue) || isNews;
		}
	}
	_ready->signal();
	if (isNews) {
		_ready->signalNews();
	}
}


void
ContextWaits::onQueueMade(QueueId queue) {
	auto made = std::make_shared<QueueWaits>();

	auto const lock = std::lock_guard{_ready->_mutex};
	_queues.emplace(queue, mv(made));
}


void
ContextWaits::onQueueFreed(QueueId queue) noexcept {
	auto last	= std::shared_ptr<QueueWaits>{};  // Destroyed without the mutex
	auto isNews = false;
	{
		auto const lock	 = std::lock_guard{_ready->_mutex};
		auto const found = _queues.find(queue);
		if (found == _queues.end()) {
			return;
		}
		isNews = endAll(*found->second);  // Its lists are empty now, and so nobody is left who has to find them
		last   = mv(found->second);
		_queues.erase(found);
	}
	_ready->signal();
	if (isNews) {
		_ready->signalNews();
	}
}


bool
ContextWaits::watchFence(QueueId queue, uint64 fileId) {
	auto& watched = _ready->_watched;
	watched.push_back({fileId, nullptr});  // Without the mutex, as it can allocate
	{
		auto const lock	 = std::lock_guard{_ready->_mutex};
		auto const found = _queues.find(queue);
		if (found != _queues.end()) {
			found->second->_isWatched = true;
			watched.back().queue	  = found->second;
			return true;
		}
	}
	watched.pop_back();

	return false;
}


uint64
ContextWaits::lastFinished(QueueId queue) const noexcept {
	auto const		  lock	= std::lock_guard{_ready->_mutex};
	auto const* const found = find(queue);

	return found ? found->_lastFinished : 0;
}


void
ContextWaits::cancel(QueueId queue) noexcept {
	{
		auto const	lock  = std::lock_guard{_ready->_mutex};
		auto* const found = find(queue);
		if (!found) {
			return;
		}
		for (auto* const list : {&found->_forBatches, &found->_forEvents}) {
			while (!list->empty()) {
				auto& wait	= *list->front();
				wait._error = ECANCELED;
				wait.moveTo(_ready->_ready);
			}
		}
	}
	_ready->signal();
}


/////////////////////////////////////////////////////////////
/// Events
/////////////////////////////////////////////////////////////

std::shared_ptr<EventReader>
ContextWaits::openEvents(QueueId queue) {
	auto ring = std::vector<QueueEvent>(QueueWaits::KeptEvents);  // Without the mutex. Mostly, somebody reads them

	auto const lock	 = std::lock_guard{_ready->_mutex};
	auto const found = _queues.find(queue);
	if (found == _queues.end()) {
		return nullptr;
	}
	auto& own	 = *found->second;
	auto  reader = std::make_shared<EventReader>(_ready, found->second, own._eventCount);
	if (own._events.empty()) {
		own._events.swap(ring);
	}

	return reader;
}


gpud::Result<Optional<uint64>>
EventReader::read(uint64 offset, MutableMemoryView dest) {
	auto const room = dest.size() / sizeof(QueueEvent);
	if (room == 0) {
		return makeError(GenericError::INVAL, "events:count");
	}
	auto const wasShort = _endsAt && *_endsAt == offset;
	_endsAt				= none;
	if (wasShort) {
		return Ok(Optional<uint64>{uint64{0}});
	}

	auto* to	= static_cast<byte*>(dest.dataAddress());
	auto  count = uint64{0};
	{
		auto const	lock   = std::lock_guard{_ready->_mutex};
		auto const& events = _queue->_events;
		if (_queue->_eventCount - _position > events.size()) {
			auto const missed = QueueEvent{.batch = _queue->_lastFinished, .status = EOVERFLOW};
			std::memcpy(to, &missed, sizeof(missed));
			_position = _queue->_eventCount;
			count	  = 1;
		} else {
			for (; count < room && _position < _queue->_eventCount; ++count, ++_position) {
				std::memcpy(to + count * sizeof(QueueEvent), &events[_position % events.size()], sizeof(QueueEvent));
			}
		}
		if (count == 0) {
			return Ok(_queue->_isOver ? Optional<uint64>{uint64{0}} : Optional<uint64>{});
		}
	}

	auto const bytes = count * sizeof(QueueEvent);
	if (bytes < dest.size()) {
		_endsAt = offset + bytes;
	}

	return Ok(Optional<uint64>{bytes});
}


/////////////////////////////////////////////////////////////
/// Waits
/////////////////////////////////////////////////////////////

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
ContextWait::waitForBatches(ContextWaits& waits, QueueId queue) noexcept {
	auto const	info  = _context->gpu().queueInfo(queue);
	auto* const found = waits.find(queue);
	if (!info || !found) {
		_error = ENOENT;
		return nullptr;
	}

	_firstBatch = (*info).validFrom;
	_lastBatch	= (*info).lastAccepted;
	_error		= (*info).error;
	if ((*info).hasGap) {  // That one may never come
		_error = _error != 0 ? _error : EINVAL;
		return nullptr;
	}

	return _lastBatch > found->_lastFinished && !found->_isOver ? &found->_forBatches : nullptr;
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
BatchWait::begin(ContextWaits& waits) noexcept {
	return waitForBatches(waits, _queue);
}


gpud::Result<void>
BatchWait::take() {
	if (auto const reason = context().gpu().reason(); reason != EndReason::None) {
		return errorFor(reason);
	}
	if (error() != 0) {
		return makeError(static_cast<GenericError>(error()), "queue");
	}

	return Ok();
}


ReadyWaits::List*
EventWait::begin(ContextWaits&) noexcept {
	auto& queue = *_reader->_queue;
	return queue._isOver || queue._eventCount > _reader->_position ? nullptr : &queue._forEvents;
}


/// If the context has ended, the reader finds the end of the file.
gpud::Result<void>
EventWait::take() {
	if (error() != 0) {
		return makeError(static_cast<GenericError>(error()), "events");
	}

	return Ok();
}
