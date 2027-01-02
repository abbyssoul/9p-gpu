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
 * lib9pgpu-ocl: what OpenCL's handles point to
 *	@file		objects.cpp
 ******************************************************************************/
#include "objects.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <span>
#include <sstream>
#include <unordered_set>

using namespace ninepgpu;
using namespace ninepgpu::ocl;
using Solace::mv;


namespace {

/// Buffers that the program has. It is never destroyed, as threads can still use it when the program ends.
struct Buffers {
	std::mutex				   mutex{};
	std::unordered_set<cl_mem> known{};

	static Buffers& all() {
		static auto* const one = new Buffers{};
		return *one;
	}
};

}  // namespace


/////////////////////////////////////////////////////////////
/// What all use
/////////////////////////////////////////////////////////////

cl_ulong
ninepgpu::ocl::nowNs() noexcept {
	auto const now = std::chrono::steady_clock::now().time_since_epoch();
	return static_cast<cl_ulong>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}


cl_int
ninepgpu::ocl::toClError(int error) noexcept {
	switch (error) {
	case 0: return CL_SUCCESS;
	case ENOMEM:
	case ENOSPC: return CL_MEM_OBJECT_ALLOCATION_FAILURE;
	default: return CL_OUT_OF_RESOURCES;  // Also if the server is gone, as with other drivers that lost their GPU
	}
}


void
ninepgpu::ocl::explain(std::string const& text) noexcept {
	static auto const isWanted = [] {
		auto const* const value = std::getenv("NINEPGPU_DEBUG");
		return value && std::string_view{value} != "0";
	}();
	if (isWanted) {
		std::cerr << "9p-gpu: " + text + '\n';
	}
}


Ref<_cl_mem>
ninepgpu::ocl::findBuffer(cl_mem handle) noexcept {
	auto&	   buffers = Buffers::all();
	auto const lock	   = std::lock_guard{buffers.mutex};
	if (!buffers.known.contains(handle) || handle->users == 0) {
		return {};
	}
	return Ref{handle};  // It has one for the program, so this is not the first
}


/////////////////////////////////////////////////////////////
/// Service
/////////////////////////////////////////////////////////////

std::shared_ptr<Service>
Service::start() {
	auto service	 = std::make_shared<Service>();
	auto thread		 = std::thread{[service]() noexcept { service->run(); }};
	service->_thread = thread.get_id();
	thread.detach();

	return service;
}


void
Service::post(std::function<void()> task) {
	auto const lock = std::lock_guard{_mutex};
	_tasks.push_back(mv(task));
	_hasNews.notify_all();
}


void
Service::drain() {
	auto lock = std::unique_lock{_mutex};
	if (std::this_thread::get_id() == _thread) {
		return;
	}
	_hasNews.wait(lock, [this]() noexcept { return _tasks.empty() && !_isBusy; });
}


void
Service::run() noexcept {
	while (!_hasEnded) {
		auto task = std::function<void()>{};
		{
			auto lock = std::unique_lock{_mutex};
			_isBusy	  = false;
			_hasNews.notify_all();
			_hasNews.wait(lock, [this]() noexcept { return !_tasks.empty(); });
			task = mv(_tasks.front());
			_tasks.pop_front();
			_isBusy = true;
		}
		task();
	}
}


/////////////////////////////////////////////////////////////
/// Devices
/////////////////////////////////////////////////////////////

_cl_device_id::_cl_device_id(RemoteGpu from, Properties said)
	: Object{Type}
	, gpu{mv(from)}
	, info{mv(said)} {
	memoryBytes	  = std::min(number("vram-per-context-bytes", ~cl_ulong{0}), number("vram-limit-bytes", ~cl_ulong{0}));
	memoryBytes	  = std::min(memoryBytes, number("vram-total-bytes", memoryBytes));
	largestBuffer = std::min(number("max-alloc-bytes", memoryBytes / 4), memoryBytes);
	largestGroup  = std::max(number("max-workgroup-size", 1), cl_ulong{1});
	largestSides.fill(largestGroup);
	auto sides = std::istringstream{text("max-workgroup-dims")};
	for (auto& side : largestSides) {
		sides >> side;
		if (!sides) {
			side = largestGroup;
		}
	}
	alignment		  = std::max(number("buffer-offset-alignment", 128), cl_ulong{1});
	localBytes		  = number("max-local-mem-bytes", 32768);
	deviceType		  = number("cl-device-type", CL_DEVICE_TYPE_GPU);
	largestParameters = number("cl-device-max-parameter-size", 1024);
}


cl_ulong
_cl_device_id::number(std::string_view name, cl_ulong otherwise) const {
	auto const found = info.find(name);
	if (found == info.end() || found->second.empty()) {
		return otherwise;
	}
	auto*	   end	 = static_cast<char*>(nullptr);
	auto const value = std::strtoull(found->second.c_str(), &end, 10);

	return *end == '\0' ? value : otherwise;
}


std::string
_cl_device_id::text(std::string_view name) const {
	auto const found = info.find(name);
	return found == info.end() ? std::string{} : found->second;
}


bool
_cl_device_id::has(std::string_view name, std::string_view word) const {
	auto words = std::istringstream{text(name)};
	for (auto one = std::string{}; words >> one;) {
		if (one == word) {
			return true;
		}
	}
	return false;
}


/////////////////////////////////////////////////////////////
/// Contexts
/////////////////////////////////////////////////////////////

_cl_context::_cl_context(cl_device_id ofDevice, std::unique_ptr<RemoteContext> made,
						 std::vector<cl_context_properties> asked)
	: Object{Type}
	, device{ofDevice}
	, remote{mv(made)}
	, properties{mv(asked)}
	, service{Service::start()} {}


ninepgpu::Result<std::shared_ptr<Lane>>
_cl_context::takeLane() {
	auto const lock	 = std::lock_guard{lanesMutex};
	auto const fewer = [](auto const& a, auto const& b) noexcept { return a->users < b->users; };
	auto	   best	 = std::ranges::min_element(lanes, fewer);
	if (best == lanes.end() || (*best)->users > 0) {
		auto made = remote->makeQueue();
		if (made) {
			auto lane	= std::make_shared<Lane>();
			lane->queue = made.moveResult();
			lanes.push_back(lane);
			best = lanes.end() - 1;
		} else if (best == lanes.end()) {
			return made.moveError();
		}
	}
	++(*best)->users;

	return Solace::Ok(*best);
}


void
_cl_context::giveBack(Lane& lane) noexcept {
	auto const lock = std::lock_guard{lanesMutex};
	--lane.users;
}


ninepgpu::Result<cl_ulong>
_cl_context::allocate(cl_ulong bytes) {
	auto made = remote->allocate(bytes);
	if (!made && (made.getError().value() == ENOMEM || made.getError().value() == ENOSPC)) {
		service->drain();
		made = remote->allocate(bytes);
	}
	return made;
}


/// A batch that fails leaves the queue unusable until it is reset, and that works when all others are over.
void
Lane::submit(BatchBuilder& batch, RemoteQueue::Done done) {
	auto const lock = std::lock_guard{mutex};
	if (hasFailed.exchange(false)) {
		queue->finish();
		hasFailed = false;  // Others that were under way have failed too
		if (auto const error = queue->reset(); error != 0) {
			explain("a queue can not be used again after an error: " + std::string{std::strerror(error)});
			hasFailed = true;
		}
	}
	queue->submit(batch, [this, done = mv(done)](int error, std::vector<Event> const& times) {
		if (error != 0) {
			hasFailed = true;
		}
		done(error, times);
	});
}


Built::~Built() {
	if (program != 0) {
		context->service->post([kept = context, number = program]() { kept->remote->freeProgram(number); });
	}
}


/////////////////////////////////////////////////////////////
/// Events
/////////////////////////////////////////////////////////////

_cl_event::_cl_event(cl_context ofContext, cl_command_queue ofQueue, cl_command_type ofCommand)
	: Object{Type}
	, context{ofContext}
	, queue{ofQueue}
	, command{ofCommand}
	, queued{nowNs()}
	, status{ofQueue ? CL_QUEUED : CL_SUBMITTED} {}


void
_cl_event::become(cl_int newStatus) {
	auto ready = std::vector<Waiting>{};
	{
		auto const lock = std::lock_guard{_mutex};
		if (status <= newStatus) {
			return;
		}
		status = newStatus;
		if (newStatus <= CL_COMPLETE) {
			_isDone.notify_all();
		}
		auto const rest = std::ranges::stable_partition(
			_callbacks, [newStatus](auto const& waiting) noexcept { return waiting.which < newStatus; });
		ready.assign(rest.begin(), rest.end());
		_callbacks.erase(rest.begin(), rest.end());
	}
	for (auto const& waiting : ready) {
		call(waiting, newStatus);
	}
}


cl_int
_cl_event::wait() {
	auto lock = std::unique_lock{_mutex};
	_isDone.wait(lock, [this]() noexcept { return status <= CL_COMPLETE; });

	return status;
}


void
_cl_event::onStatus(cl_int which, Callback callback, void* data) {
	auto const waiting = Waiting{which, callback, data};
	auto	   now	   = cl_int{CL_QUEUED};
	{
		auto const lock = std::lock_guard{_mutex};
		now				= status;
		if (now > which) {
			_callbacks.push_back(waiting);
			return;
		}
	}
	call(waiting, now);
}


/// It gets an error, or the status that it has waited for.
void
_cl_event::call(Waiting const& waiting, cl_int newStatus) {
	context->service->post([waiting, kept = Ref{this}, said = newStatus < 0 ? newStatus : waiting.which]() {
		waiting.callback(kept.get(), said, waiting.data);
	});
}


/////////////////////////////////////////////////////////////
/// Buffers, programs and kernels
/////////////////////////////////////////////////////////////

_cl_mem::_cl_mem(cl_context ofContext, cl_mem ofParent, cl_mem_flags withFlags, cl_ulong number, size_t at, size_t size,
				 void* ofHost)
	: Object{Type}
	, context{ofContext}
	, parent{ofParent}
	, flags{withFlags}
	, buffer{number}
	, offset{at}
	, bytes{size}
	, host{ofHost} {
	auto&	   buffers = Buffers::all();
	auto const lock	   = std::lock_guard{buffers.mutex};
	buffers.known.insert(this);
}


_cl_program::_cl_program(cl_context ofContext, std::string ofFormat, std::string text, Is made)
	: Object{Type}
	, context{ofContext}
	, format{mv(ofFormat)}
	, source{mv(text)}
	, is{made} {}


_cl_kernel::_cl_kernel(cl_program ofProgram, std::shared_ptr<Built> from, KernelInfo const& about)
	: Object{Type}
	, program{ofProgram}
	, built{mv(from)}
	, info{about}
	, arguments(about.arguments.size()) {
	++program->kernels;
}


_cl_kernel::~_cl_kernel() { --program->kernels; }


void
ninepgpu::ocl::destroy([[maybe_unused]] _cl_platform_id* object) noexcept {}

void
ninepgpu::ocl::destroy([[maybe_unused]] _cl_device_id* object) noexcept {}

/// Any thread can be the last one to refer to it, also one that belongs to it. So its own one does it.
void
ninepgpu::ocl::destroy(_cl_context* object) noexcept {
	object->service->post([object]() noexcept {
		object->service->end();  // The thread keeps it
		delete object;
	});
}

void
ninepgpu::ocl::destroy(_cl_command_queue* object) noexcept {
	auto const service = object->context->service;
	service->post([object]() noexcept { delete object; });
}

void
ninepgpu::ocl::destroy(_cl_mem* object) noexcept {
	{
		auto&	   buffers = Buffers::all();
		auto const lock	   = std::lock_guard{buffers.mutex};
		buffers.known.erase(object);
	}
	auto const service = object->context->service;
	service->post([object]() {
		if (object->parent.isNone()) {
			object->context->remote->free(object->buffer);
		}
		for (auto i = object->callbacks.rbegin(); i != object->callbacks.rend(); ++i) {
			i->first(object, i->second);
		}
		delete object;
	});
}

void
ninepgpu::ocl::destroy(_cl_program* object) noexcept {
	delete object;
}

void
ninepgpu::ocl::destroy(_cl_kernel* object) noexcept {
	delete object;
}

void
ninepgpu::ocl::destroy(_cl_event* object) noexcept {
	delete object;
}
