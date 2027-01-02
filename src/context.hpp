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
 * 9p-gpud: a context, as clients see it
 *	@file		context.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_CONTEXT_HPP
#define GPUD_CONTEXT_HPP

#include "contextWaits.hpp"
#include "gpuContext.hpp"
#include "shareQuota.hpp"
#include "supervisor.hpp"

#include <solace/types.hpp>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include <time.h>


namespace gpud {

/**
 * A context with its number, and who has it open. What is going on in it is only known by its GpuContext.
 *
 * All that uses a context has a reference to this, and not to the GpuContext: when this is destroyed, it ends the
 * process if nobody has done that, and has the supervisor free the rest. That takes no time, on any thread.
 */
class Context final {
public:
	/// Make one, and begin to start its process. This is not for the thread of the server.
	/// @param lease Counts it for as long as it exists: if it was lost, it still has memory.
	/// @param supervisor Has to outlive it.
	static auto make(Supervisor& supervisor, GpuContext::Settings const& settings, std::shared_ptr<ReadyWaits> ready,
					 ShareQuota::Charge&& place, ShareQuota::Charge&& lease) -> Result<std::shared_ptr<Context>>;

	/// For make.
	Context(Supervisor& supervisor, std::shared_ptr<GpuContext> gpu, std::shared_ptr<ContextWaits> waits,
			ShareQuota::Charge&& lease) noexcept;

	~Context();

	Context(Context const&)				= delete;
	Context& operator= (Context const&) = delete;

	Solace::uint32 number() const noexcept { return _gpu->id(); }
	GpuContext&	   gpu() const noexcept { return *_gpu; }
	ContextWaits&  waits() const noexcept { return *_waits; }
	time_t		   madeAt() const noexcept { return _madeAt; }

	/// End it, and hide it from now on: for its clients it is gone, although some have it open. Any thread can do that.
	/// @return False if that was done already.
	bool destroy() noexcept;
	bool isDestroyed() const noexcept { return _isDestroyed; }

	/// Keep an error of a command for "status", until the next one.
	void noteError(Solace::Error const& error) noexcept;

	/// Content of "status", now.
	std::string describe() const;

	/// How many open files keep it alive. Only for the thread of the server.
	Solace::uint32 leases{0};

private:
	Supervisor&							_supervisor;
	std::shared_ptr<GpuContext>			_gpu;
	std::shared_ptr<ContextWaits> const _waits;
	ShareQuota::Charge const			_lease;
	time_t const						_madeAt{::time(nullptr)};
	std::atomic<bool>					_isDestroyed{false};

	mutable std::mutex	  _mutex{};  //!< Nobody waits while holding it
	std::array<char, 200> _lastError{"none"};  //!< It ends with a zero
};

}  // End of namespace gpud
#endif  // GPUD_CONTEXT_HPP
