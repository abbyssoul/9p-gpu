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

#include <list>
#include <memory>
#include <mutex>


namespace gpud {

class Context;
class ContextWait;

/**
 * The waits of a share that are over, until the thread of the server takes them. Its descriptor is readable while there
 * are some. The supervisor's thread adds them, so this can outlive the share.
 */
class ReadyWaits final {
	struct PassKey {
		explicit PassKey() = default;
	};

public:
	using List = std::list<ContextWait*>;

	static auto make() -> Result<std::shared_ptr<ReadyWaits>>;

	ReadyWaits(PassKey, Descriptor&& event) noexcept
		: _event{Solace::mv(event)} {}

	ReadyWaits(ReadyWaits const&)			  = delete;
	ReadyWaits& operator= (ReadyWaits const&) = delete;

	int descriptor() const noexcept { return _event.get(); }

	/// Call the listener of each, once. For the thread of the server.
	void take() noexcept;

private:
	friend class ContextWaits;
	friend class ContextWait;

	void signal() noexcept;
	auto next() noexcept -> kasofs::FileWait::Listener*;

	Descriptor const _event;

	/// Also for the waits of all contexts of the share. Nobody waits, or makes a system call, while holding it. That of
	/// a GpuContext can be taken with it, but not the other way round.
	std::mutex _mutex{};
	List	   _ready{};
};


/**
 * The waits of one context, and the state of its queue that they need. This is the observer of the context, and so has
 * no reference to it.
 */
class ContextWaits final : public ContextObserver {
public:
	explicit ContextWaits(std::shared_ptr<ReadyWaits> ready) noexcept
		: _ready{Solace::mv(ready)} {}

	void onStarted(GpuContext& context) noexcept override;
	void onFinished(GpuContext& context, CommandResult const& result) noexcept override;

	/// Nothing can be dispatched from now on, until it is reset. Only the first error counts. Any thread can do this.
	void breakQueue(Solace::int32 error) noexcept;
	void resetQueue() noexcept;
	bool isQueueBroken() const noexcept;

private:
	friend class ContextWait;
	friend class StartWait;

	std::shared_ptr<ReadyWaits> const _ready;

	// With the mutex of _ready
	ReadyWaits::List _forStart{};
	ReadyWaits::List _forCommands{};  //!< In the order of the numbers that they wait for
	Solace::uint64	 _lastFinished{0};  //!< Number of the last command that has finished, or ended with the context
	Solace::int32	 _queueError{0};  //!< Why the queue is broken, or 0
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

	/// For begin: wait for all commands up to this one.
	ReadyWaits::List* waitForCommands(ContextWaits& waits, Solace::uint64 last) noexcept;

	/// Once it is over, as nobody changes it any more.
	Solace::int32 errorOfCommands() const noexcept { return _error; }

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

	// Only for those that wait for commands. They are here, as a wait is in a list until ~ContextWait, and the
	// supervisor can find it there when what is derived from this is gone already.
	Solace::uint64 _command{0};  //!< Number of the last one that it waits for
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
 * A request that waits for all commands that were accepted before it was started. It fails if one of them has, if the
 * queue was broken by then, or if the context has ended, as their results are gone.
 */
class CommandWait final : public ContextWait {
public:
	explicit CommandWait(std::shared_ptr<Context> context)
		: ContextWait{Solace::mv(context)} {}

	auto take() -> Result<void> override;

private:
	ReadyWaits::List* begin(ContextWaits& waits) noexcept override;
};

}  // End of namespace gpud
#endif  // GPUD_CONTEXTWAITS_HPP
