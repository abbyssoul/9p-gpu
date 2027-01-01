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
#include "gpuContext.hpp"

#include "supervisor.hpp"

#include <solace/posixErrorDomain.hpp>

using namespace Solace;
using namespace gpud;


StringLiteral
gpud::nameOf(EndReason reason) noexcept {
	switch (reason) {
	case EndReason::None: return "none";
	case EndReason::Closed: return "closed";
	case EndReason::KernelTimeout: return "kernel-timeout";
	case EndReason::WorkerTimeout: return "worker-timeout";
	case EndReason::WorkerExit: return "worker-exit";
	case EndReason::Protocol: return "protocol";
	}

	return "unknown";
}


Error
gpud::errorFor(EndReason reason) noexcept {
	return reason == EndReason::Closed ? makeError(SystemErrors::CANCELED, nameOf(reason))
									   : makeError(GenericError::IO, nameOf(reason));
}


GpuContext::GpuContext(PassKey, Supervisor& supervisor, Settings const& settings, ShareQuota::Place&& place,
					   Descriptor&& socket, Descriptor&& workerSocket, Descriptor&& memory) noexcept
	: _supervisor{supervisor}
	, _settings{settings}
	, _socket{mv(socket)}
	, _workerSocket{mv(workerSocket)}
	, _memory{mv(memory)}
	, _supervised{.place = mv(place)} {}


void
GpuContext::end(EndReason reason) noexcept {
	auto hasProcess = false;
	{
		auto const lock = std::lock_guard{_mutex};
		if (_reason != EndReason::None) {
			return;
		}
		_reason	   = reason;
		_state	   = ContextState::Ending;
		hasProcess = _processState == Process::Exists;
	}

	// If a thread is about to start one, that looks for a reason afterwards, and kills it
	if (hasProcess) {
		_supervisor._processes.kill(_process);
	}
	_supervisor.lookAt(*this);
}


ContextState
GpuContext::state() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _state;
}


EndReason
GpuContext::reason() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _reason;
}


DeviceMemory
GpuContext::deviceMemory() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _deviceMemory;
}


pid_t
GpuContext::processId() const noexcept {
	auto const lock = std::lock_guard{_mutex};
	return _process.id;
}
