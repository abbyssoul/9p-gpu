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
#include "context.hpp"

#include <solace/posixErrorDomain.hpp>

#include <format>
#include <new>
#include <string_view>

using namespace Solace;
using namespace gpud;


gpud::Result<std::shared_ptr<Context>>
Context::make(Supervisor& supervisor, GpuContext::Settings const& settings, std::shared_ptr<ReadyWaits> ready,
			  ShareQuota::Charge&& place, ShareQuota::Charge&& lease) {
	try {
		auto waits	  = std::make_shared<ContextWaits>(mv(ready));
		auto own	  = settings;
		own.observer  = waits;
		auto maybeGpu = supervisor.makeContext(own, mv(place));
		if (!maybeGpu) {
			return maybeGpu.moveError();
		}

		auto gpu	 = maybeGpu.moveResult();
		auto context = std::shared_ptr<Context>{};
		try {
			context = std::make_shared<Context>(supervisor, gpu, mv(waits), mv(lease));
		} catch (std::bad_alloc const&) {
			gpu->end(EndReason::Closed);
			throw;
		}
		if (auto begun = supervisor.begin(*gpu); !begun) {
			return begun.moveError();
		}

		return Ok(mv(context));
	} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "context"); }
}


Context::Context(Supervisor& supervisor, std::shared_ptr<GpuContext> gpu, std::shared_ptr<ContextWaits> waits,
				 ShareQuota::Charge&& lease) noexcept
	: _supervisor{supervisor}
	, _gpu{mv(gpu)}
	, _waits{mv(waits)}
	, _lease{mv(lease)} {}


Context::~Context() {
	_gpu->end(EndReason::Closed);
	_supervisor.drop(mv(_gpu));
}


bool
Context::destroy() noexcept {
	auto const wasDestroyed = _isDestroyed.exchange(true);
	_gpu->end(EndReason::Closed);

	return !wasDestroyed;
}


void
Context::noteError(Error const& error) noexcept {
	auto const lock = std::lock_guard{_mutex};
	auto const end =
		std::format_to_n(_lastError.data(), _lastError.size() - 1, "{} {}", nameOf(error).data(), error.tag().data())
			.out;
	*end = '\0';
}


std::string
Context::describe() const {
	auto const state  = _gpu->state();  // First: if that says that it has ended, there is a reason
	auto const reason = _gpu->reason();
	auto const name	  = reason != EndReason::None		  ? std::string_view{"lost"}
						: state == ContextState::Starting ? std::string_view{"starting"}
														  : std::string_view{"active"};

	auto lastError = decltype(_lastError){};
	{
		auto const lock = std::lock_guard{_mutex};
		lastError		= _lastError;
	}

	return std::format("context-id: {}\n"
					   "state: {}\n"
					   "lost-reason: {}\n"
					   "vram-allocated-bytes: {}\n"
					   "buffers: {}\n"
					   "programs: {}\n"
					   "queues: {}\n"
					   "last-error: {}\n",
					   number(), name, nameOf(reason).data(), _gpu->chargedBytes(), _gpu->bufferCount(),
					   _gpu->programCount(), _gpu->queueCount(), lastError.data());
}
