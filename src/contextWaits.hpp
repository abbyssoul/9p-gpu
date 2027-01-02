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

	using List = std::list<ContextWait*>;

	void signal() noexcept;
	auto next() noexcept -> kasofs::FileWait::Listener*;

	Descriptor const _event;

	/// Also for the waits of all contexts of the share. Nobody waits, or makes a system call, while holding it. That of
	/// a GpuContext can be taken with it, but not the other way round.
	std::mutex _mutex{};
	List	   _ready{};
};


/// The waits of one context. This is its observer, and so has no reference to it.
class ContextWaits final : public ContextObserver {
public:
	explicit ContextWaits(std::shared_ptr<ReadyWaits> ready) noexcept
		: _ready{Solace::mv(ready)} {}

	void onStarted(GpuContext& context) noexcept override;
	void onFinished(GpuContext&, CommandResult const&) noexcept override {}

private:
	friend class ContextWait;

	std::shared_ptr<ReadyWaits> const _ready;
	ReadyWaits::List				  _waiting{};  //!< With the mutex of _ready
};


/// A request that waits until the start of a context is over, whatever came of it.
class ContextWait final : public kasofs::FileWait {
public:
	explicit ContextWait(std::shared_ptr<Context> context);

	~ContextWait() override;

	ContextWait(ContextWait const&)				= delete;
	ContextWait& operator= (ContextWait const&) = delete;

	void start(Listener& listener) noexcept override;
	auto take() -> Result<void> override;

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
};

}  // End of namespace gpud
#endif  // GPUD_CONTEXTWAITS_HPP
