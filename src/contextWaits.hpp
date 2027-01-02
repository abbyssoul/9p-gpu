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
 * 9p-gpud: requests that wait for a context, without a thread
 *	@file		contextWaits.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_CONTEXTWAITS_HPP
#define GPUD_CONTEXTWAITS_HPP

#include "descriptor.hpp"
#include "gpuContext.hpp"

#include <kasofs/fs.hpp>
#include <kasofs/functionRef.hpp>

#include <solace/mutableMemoryView.hpp>
#include <solace/optional.hpp>
#include <solace/types.hpp>

#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>


namespace gpud {

class Context;
class ContextWait;

/**
 * Waits that are over, of all contexts of a share. The supervisor puts them here, and the thread of the server takes
 * them. That one is told by a descriptor, so this is the part of a driver that kasofs::Filesystem::takeReady needs.
 */
class ReadyWaits final {
	struct PassKey {
		explicit PassKey() = default;
	};

public:
	using List = std::list<ContextWait*>;

	static auto make() -> Result<std::shared_ptr<ReadyWaits>>;

	ReadyWaits(PassKey, Descriptor&& event, Descriptor&& news) noexcept
		: _event{Solace::mv(event)}
		, _news{Solace::mv(news)} {}

	/// It is readable while there is something to take.
	int descriptor() const noexcept { return _event.get(); }

	/// Call the listener of each wait that is over, once. For the thread of the server.
	void take() noexcept;

	/// The same for changes of files "fence" that are watched, see kasofs::TreeFilesystem::watch.
	int newsDescriptor() const noexcept { return _news.get(); }

	/// Report the files that have changed since the last call, by INode::fileId. For the thread of the server.
	void takeNews(kasofs::FunctionRef<void(Solace::uint64)> const& visitor);

	/// Forget a file that is watched. For the thread of the server. It does not allocate.
	void unwatch(Solace::uint64 fileId) noexcept;

private:
	friend class ContextWaits;
	friend class ContextWait;
	friend class EventReader;

	void signal() noexcept;
	void signalNews() noexcept;
	auto next() noexcept -> kasofs::FileWait::Listener*;

	struct Watched {
		Solace::uint64					  fileId;
		std::shared_ptr<class QueueWaits> queue;
	};

	Descriptor const	 _event;
	Descriptor const	 _news;
	std::vector<Watched> _watched{};  //!< Only for the thread of the server

	/// Also for the waits of all contexts of the share. Nobody waits, or makes a system call, while holding it. That of
	/// a GpuContext can be taken with it, but not the other way round.
	std::mutex _mutex{};
	List	   _ready{};
};


/// A record of "events", as clients read it.
struct QueueEvent {
	static constexpr Solace::uint32 WholeBatch = ~Solace::uint32{0};

	Solace::uint64 batch{0};
	Solace::uint32 command{WholeBatch};  //!< Its index in the batch
	Solace::uint32 status{0};
	Solace::uint64 submittedNs{0};
	Solace::uint64 startNs{0};
	Solace::uint64 endNs{0};
};
static_assert(sizeof(QueueEvent) == 40);


/// What the waits of a queue need to know. All of it with the mutex of ReadyWaits.
class QueueWaits final {
public:
	/// A reader of events that is further behind has missed some.
	static constexpr size_t KeptEvents = 1024;

private:
	friend class ReadyWaits;
	friend class ContextWaits;
	friend class ContextWait;
	friend class EventReader;
	friend class EventWait;

	void add(QueueEvent const& event) noexcept;

	/// Its fence has changed. @return Whether somebody has to be told who was not told yet.
	bool noteNews() noexcept { return _isWatched && !std::exchange(_hasNews, true); }

	ReadyWaits::List		_forBatches{};  //!< In the order of the numbers that they wait for
	ReadyWaits::List		_forEvents{};
	Solace::uint64			_lastFinished{0};  //!< Number of the last batch that is done, or ended with the context
	bool					_isOver{false};  //!< It was freed, or the context has ended
	bool					_isWatched{false};  //!< It is in ReadyWaits::_watched
	bool					_hasNews{false};
	std::vector<QueueEvent> _events{};  //!< A ring. Empty until somebody wants to read them
	Solace::uint64			_eventCount{0};  //!< So far, since there is a ring
};


/**
 * The waits of one context, and the state of its queues that they need. This is the observer of the context, and so has
 * no reference to it.
 */
class ContextWaits final : public ContextObserver {
public:
	explicit ContextWaits(std::shared_ptr<ReadyWaits> ready);

	void onStarted(GpuContext& context) noexcept override;
	void onFinished(GpuContext& context, BatchResult const& result) noexcept override;
	void onProfiled(GpuContext& context, BatchResult const& result, Solace::uint32 command) noexcept override;
	void onEnded(GpuContext& context) noexcept override;
	void onQueueMade(QueueId queue) override;
	void onQueueFreed(QueueId queue) noexcept override;

	/// @return Number of the last batch of a queue that is done, whatever came of it.
	Solace::uint64 lastFinished(QueueId queue) const noexcept;

	/// End all that waits for a queue, with CANCELED. Its batches go on. Any thread can do this.
	void cancel(QueueId queue) noexcept;

	/// Begin to read events of a queue, those that come from now on. @throws std::bad_alloc
	/// @return Nullptr if there is no such queue.
	std::shared_ptr<class EventReader> openEvents(QueueId queue);

	/// From now on, ReadyWaits::takeNews reports each change of the fence of this queue. For the thread of the server.
	/// @return False if there is no such queue. @throws std::bad_alloc
	bool watchFence(QueueId queue, Solace::uint64 fileId);

private:
	friend class ContextWait;
	friend class StartWait;

	// With the mutex of _ready
	auto find(QueueId queue) const noexcept -> QueueWaits*;
	bool endAll(QueueWaits& queue) noexcept;  //!< @return The same as QueueWaits::noteNews

	std::shared_ptr<ReadyWaits> const _ready;

	// With the mutex of _ready
	ReadyWaits::List							   _forStart{};
	std::map<QueueId, std::shared_ptr<QueueWaits>> _queues{};
};


/**
 * An open file of events. Each has its own position, whatever the offset of a read. It belongs to the thread of the
 * server.
 */
class EventReader final {
public:
	EventReader(std::shared_ptr<ReadyWaits> ready, std::shared_ptr<QueueWaits> queue, Solace::uint64 position) noexcept
		: _ready{Solace::mv(ready)}
		, _queue{Solace::mv(queue)}
		, _position{position} {}

	/**
	 * Take the next ones, as many as there is room for. After an answer with less than that, the next read where it
	 * ended gets nothing, once: see kasofs::Filesystem::wait.
	 * @return Number of bytes, 0 once the queue is gone, or none if there are no events yet.
	 */
	auto read(Solace::uint64 offset, Solace::MutableMemoryView dest) -> Result<Solace::Optional<Solace::uint64>>;

	bool isWaiting() const noexcept { return _isWaiting; }

private:
	friend class EventWait;

	std::shared_ptr<ReadyWaits> const _ready;
	std::shared_ptr<QueueWaits> const _queue;
	Solace::uint64					  _position;  //!< Number of events that were read or missed
	Solace::Optional<Solace::uint64>  _endsAt{};  //!< Offset where a short answer ended
	bool							  _isWaiting{false};
};


/// A request that waits for a context.
class ContextWait : public kasofs::FileWait {
public:
	~ContextWait() override;

	ContextWait(ContextWait const&)				= delete;
	ContextWait& operator= (ContextWait const&) = delete;

	void start(Listener& listener) noexcept final;

protected:
	explicit ContextWait(std::shared_ptr<Context> context);

	Context& context() const noexcept { return *_context; }

	/**
	 * Find out what to wait for, with the mutex of the lists. The supervisor changes the state first, and then takes
	 * this mutex to look for waits. Here it is the other way round, so one of both sees the other.
	 * @return The list to wait in, or null if it is over already.
	 */
	virtual ReadyWaits::List* begin(ContextWaits& waits) noexcept = 0;

	/// For begin: wait for all batches of a queue that it has accepted.
	ReadyWaits::List* waitForBatches(ContextWaits& waits, QueueId queue) noexcept;

	/// Once it is over, as nobody changes it any more: what came of the batches, or that it was cancelled.
	Solace::int32 error() const noexcept { return _error; }

private:
	friend class ReadyWaits;
	friend class ContextWaits;

	using List = ReadyWaits::List;

	// With the mutex of the list
	void moveTo(List& list) noexcept;
	void leave() noexcept;

	std::shared_ptr<Context> const _context;
	Listener*					   _listener{nullptr};
	List				 _own{this};  //!< Its entry while it is in no other list, so that none is allocated later
	List::iterator const _entry{_own.begin()};
	List*				 _list{&_own};  //!< The one that has the entry

	// Only for those that wait for batches. They are here, as a wait is in a list until ~ContextWait, and the
	// supervisor can find it there when what is derived from this is gone already.
	Solace::uint64 _firstBatch{0};  //!< Errors of batches before this one do not count
	Solace::uint64 _lastBatch{0};
	Solace::int32  _error{0};
};


/// A request that waits until the start of a context is over, whatever came of it.
class StartWait final : public ContextWait {
public:
	explicit StartWait(std::shared_ptr<Context> context)
		: ContextWait{Solace::mv(context)} {}

	auto take() -> Result<void> override;

private:
	ReadyWaits::List* begin(ContextWaits& waits) noexcept override;
};


/**
 * A request that waits for all batches that a queue has accepted before it was started. It fails if one of them has, if
 * the queue was broken by then, or if the context has ended, as their results are gone.
 */
class BatchWait final : public ContextWait {
public:
	BatchWait(std::shared_ptr<Context> context, QueueId queue)
		: ContextWait{Solace::mv(context)}
		, _queue{queue} {}

	auto take() -> Result<void> override;

private:
	ReadyWaits::List* begin(ContextWaits& waits) noexcept override;

	QueueId const _queue;
};


/// A read of events that waits until there are some. There can be one for each open file.
class EventWait final : public ContextWait {
public:
	EventWait(std::shared_ptr<Context> context, std::shared_ptr<EventReader> reader)
		: ContextWait{Solace::mv(context)}
		, _reader{Solace::mv(reader)} {
		_reader->_isWaiting = true;
	}

	~EventWait() override { _reader->_isWaiting = false; }

	auto take() -> Result<void> override;

private:
	ReadyWaits::List* begin(ContextWaits& waits) noexcept override;

	std::shared_ptr<EventReader> const _reader;
};

}  // End of namespace gpud
#endif  // GPUD_CONTEXTWAITS_HPP
