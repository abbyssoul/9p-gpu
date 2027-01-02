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
 * lib9pgpu-ocl: contexts, queues and events
 *	@file		context.cpp
 ******************************************************************************/
#include "api.hpp"

#include <algorithm>
#include <cerrno>
#include <span>

using namespace ninepgpu;
using namespace ninepgpu::ocl;
using Solace::mv;


namespace {

using NewsOfContext = void(CL_CALLBACK*)(char const*, void const*, size_t, void*);  // NOLINT(readability/casting)

/// Pairs that end with 0. @return CL_INVALID_PROPERTY if one is not known here.
cl_int
readProperties(cl_context_properties const* properties, std::vector<cl_context_properties>& result) {
	if (!properties) {
		return CL_SUCCESS;
	}
	for (auto const* pair = properties; *pair != 0; pair += 2) {
		if (pair[0] == CL_CONTEXT_PLATFORM) {
			auto* const platform = reinterpret_cast<cl_platform_id>(pair[1]);
			if (!isValid(platform)) {
				return CL_INVALID_PLATFORM;
			}
		} else if (pair[0] != CL_CONTEXT_INTEROP_USER_SYNC) {
			return CL_INVALID_PROPERTY;
		}
		result.insert(result.end(), pair, pair + 2);
	}
	result.push_back(0);

	return CL_SUCCESS;
}

Made<_cl_command_queue>
makeQueue(cl_context context, cl_device_id device, cl_command_queue_properties properties) {
	if (!isValid(context)) {
		return CL_INVALID_CONTEXT;
	}
	if (device != context->device) {
		return CL_INVALID_DEVICE;
	}
	if ((properties &
		 ~cl_command_queue_properties{CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE | CL_QUEUE_PROFILING_ENABLE}) != 0) {
		return CL_INVALID_VALUE;
	}
	if ((properties & CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE) != 0) {
		return CL_INVALID_QUEUE_PROPERTIES;
	}
	auto lane = context->takeLane();
	if (!lane) {
		return toClError(lane.getError().value());
	}
	return new _cl_command_queue{context, lane.moveResult(), properties};
}

}  // namespace


/////////////////////////////////////////////////////////////
/// Contexts
/////////////////////////////////////////////////////////////

/// For one device only: data would have to be moved between servers otherwise.
cl_context CL_API_CALL
ninepgpu::ocl::clCreateContext(cl_context_properties const* properties, cl_uint count, cl_device_id const* devices,
							   NewsOfContext, void*, cl_int*											   error) {
	return make<_cl_context>(error, [&]() -> Made<_cl_context> {
		if (count == 0 || !devices) {
			return CL_INVALID_VALUE;
		}
		auto known = std::vector<cl_context_properties>{};
		if (auto const wrong = readProperties(properties, known); wrong != CL_SUCCESS) {
			return wrong;
		}
		for (auto* const device : std::span{devices, count}) {
			if (!isValid(device)) {
				return CL_INVALID_DEVICE;
			}
			if (device != devices[0]) {
				explain("a context can only have one device");
				return CL_INVALID_DEVICE;
			}
		}
		auto remote = RemoteContext::make(devices[0]->gpu.address, devices[0]->gpu.share);
		if (!remote) {
			explain("no context: " + std::string{std::strerror(remote.getError().value())});
			return remote.getError().value() == ENOSPC ? CL_OUT_OF_RESOURCES : CL_DEVICE_NOT_AVAILABLE;
		}
		return new _cl_context{devices[0], remote.moveResult(), mv(known)};
	});
}


/// With the first of the devices. Most programs that do not name any expect one.
cl_context CL_API_CALL
ninepgpu::ocl::clCreateContextFromType(cl_context_properties const* properties, cl_device_type					   type,
									   void(CL_CALLBACK* callback)(char const*, void const*, size_t, void*), void* data,
									   cl_int* error) {
	auto*	   device = cl_device_id{nullptr};
	auto const failed = ninepgpu::ocl::clGetDeviceIDs(nullptr, type, 1, &device, nullptr);
	if (failed != CL_SUCCESS) {
		if (error) {
			*error = failed;
		}
		return nullptr;
	}
	return ninepgpu::ocl::clCreateContext(properties, 1, &device, callback, data, error);
}


cl_int CL_API_CALL
ninepgpu::ocl::clRetainContext(cl_context context) {
	return retain(context, CL_INVALID_CONTEXT);
}


cl_int CL_API_CALL
ninepgpu::ocl::clReleaseContext(cl_context context) {
	return release(context, CL_INVALID_CONTEXT);
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetContextInfo(cl_context context, cl_context_info what, size_t size, void* value, size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(context)) {
			return CL_INVALID_CONTEXT;
		}
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_CONTEXT_REFERENCE_COUNT: return answer.value<cl_uint>(context->users);
		case CL_CONTEXT_NUM_DEVICES: return answer.value<cl_uint>(1);
		case CL_CONTEXT_DEVICES: return answer.value<cl_device_id>(context->device);
		case CL_CONTEXT_PROPERTIES: return answer.list(std::span{context->properties});
		default: return CL_INVALID_VALUE;
		}
	});
}


/////////////////////////////////////////////////////////////
/// Queues
/////////////////////////////////////////////////////////////

cl_command_queue CL_API_CALL
ninepgpu::ocl::clCreateCommandQueue(cl_context context, cl_device_id device, cl_command_queue_properties properties,
									cl_int* error) {
	return make<_cl_command_queue>(error, [&]() { return makeQueue(context, device, properties); });
}


cl_command_queue CL_API_CALL
ninepgpu::ocl::clCreateCommandQueueWithProperties(cl_context context, cl_device_id device,
												  cl_queue_properties const* properties, cl_int* error) {
	return make<_cl_command_queue>(error, [&]() -> Made<_cl_command_queue> {
		auto asked = cl_command_queue_properties{0};
		for (auto const* pair = properties; pair && *pair != 0; pair += 2) {
			if (pair[0] != CL_QUEUE_PROPERTIES) {
				return CL_INVALID_QUEUE_PROPERTIES;
			}
			asked = pair[1];
		}
		return makeQueue(context, device, asked);
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clRetainCommandQueue(cl_command_queue queue) {
	return retain(queue, CL_INVALID_COMMAND_QUEUE);
}


/// What was given to it is still done.
cl_int CL_API_CALL
ninepgpu::ocl::clReleaseCommandQueue(cl_command_queue queue) {
	if (isValid(queue)) {
		queue->flush();
	}
	return release(queue, CL_INVALID_COMMAND_QUEUE);
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetCommandQueueInfo(cl_command_queue queue, cl_command_queue_info what, size_t size, void* value,
									 size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(queue)) {
			return CL_INVALID_COMMAND_QUEUE;
		}
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_QUEUE_CONTEXT: return answer.value<cl_context>(queue->context.get());
		case CL_QUEUE_DEVICE: return answer.value<cl_device_id>(queue->context->device);
		case CL_QUEUE_REFERENCE_COUNT: return answer.value<cl_uint>(queue->users);
		case CL_QUEUE_PROPERTIES: return answer.value<cl_command_queue_properties>(queue->properties);
		default: return CL_INVALID_VALUE;
		}
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clFlush(cl_command_queue queue) {
	if (!isValid(queue)) {
		return CL_INVALID_COMMAND_QUEUE;
	}
	queue->flush();
	return CL_SUCCESS;
}


cl_int CL_API_CALL
ninepgpu::ocl::clFinish(cl_command_queue queue) {
	if (!isValid(queue)) {
		return CL_INVALID_COMMAND_QUEUE;
	}
	queue->finish();
	return CL_SUCCESS;
}


/////////////////////////////////////////////////////////////
/// Events
/////////////////////////////////////////////////////////////

cl_int CL_API_CALL
ninepgpu::ocl::clWaitForEvents(cl_uint count, cl_event const* events) {
	return guarded([&]() -> cl_int {
		if (count == 0 || !events) {
			return CL_INVALID_VALUE;
		}
		auto const all = std::span{events, count};
		for (auto* const event : all) {
			if (!isValid(event)) {
				return CL_INVALID_EVENT;
			}
			if (event->context.get() != events[0]->context.get()) {
				return CL_INVALID_CONTEXT;
			}
		}
		for (auto* const event : all) {
			if (event->status > CL_COMPLETE && !event->queue.isNone()) {
				event->queue->flush();
			}
		}
		auto hasFailed = false;
		for (auto* const event : all) {
			hasFailed = event->wait() < 0 || hasFailed;
		}
		return hasFailed ? CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST : CL_SUCCESS;
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetEventInfo(cl_event event, cl_event_info what, size_t size, void* value, size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(event)) {
			return CL_INVALID_EVENT;
		}
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_EVENT_COMMAND_QUEUE: return answer.value<cl_command_queue>(event->queue.get());
		case CL_EVENT_CONTEXT: return answer.value<cl_context>(event->context.get());
		case CL_EVENT_COMMAND_TYPE: return answer.value<cl_command_type>(event->command);
		case CL_EVENT_COMMAND_EXECUTION_STATUS: return answer.value<cl_int>(event->status);
		case CL_EVENT_REFERENCE_COUNT: return answer.value<cl_uint>(event->users);
		default: return CL_INVALID_VALUE;
		}
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clRetainEvent(cl_event event) {
	return retain(event, CL_INVALID_EVENT);
}


cl_int CL_API_CALL
ninepgpu::ocl::clReleaseEvent(cl_event event) {
	return release(event, CL_INVALID_EVENT);
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetEventProfilingInfo(cl_event event, cl_profiling_info what, size_t size, void* value,
									   size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(event)) {
			return CL_INVALID_EVENT;
		}
		if (event->queue.isNone() || !event->queue->isProfiled() || event->status != CL_COMPLETE) {
			return CL_PROFILING_INFO_NOT_AVAILABLE;
		}
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_PROFILING_COMMAND_QUEUED: return answer.value<cl_ulong>(event->queued);
		case CL_PROFILING_COMMAND_SUBMIT: return answer.value<cl_ulong>(event->submitted);
		case CL_PROFILING_COMMAND_START: return answer.value<cl_ulong>(event->started);
		case CL_PROFILING_COMMAND_END: return answer.value<cl_ulong>(event->ended);
		default: return CL_INVALID_VALUE;
		}
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clSetEventCallback(cl_event event, cl_int which, void(CL_CALLBACK* callback)(cl_event, cl_int, void*),
								  void* data) {
	return guarded([&]() -> cl_int {
		if (!isValid(event)) {
			return CL_INVALID_EVENT;
		}
		if (!callback || which < CL_COMPLETE || which > CL_SUBMITTED) {
			return CL_INVALID_VALUE;
		}
		event->onStatus(which, callback, data);
		return CL_SUCCESS;
	});
}


cl_event CL_API_CALL
ninepgpu::ocl::clCreateUserEvent(cl_context context, cl_int* error) {
	return make<_cl_event>(error, [&]() -> Made<_cl_event> {
		if (!isValid(context)) {
			return CL_INVALID_CONTEXT;
		}
		return new _cl_event{context, nullptr, CL_COMMAND_USER};
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clSetUserEventStatus(cl_event event, cl_int status) {
	return guarded([&]() -> cl_int {
		if (!isValid(event) || event->command != CL_COMMAND_USER) {
			return CL_INVALID_EVENT;
		}
		if (status > CL_COMPLETE) {
			return CL_INVALID_VALUE;
		}
		if (event->status <= CL_COMPLETE) {
			return CL_INVALID_OPERATION;
		}
		event->become(status);
		return CL_SUCCESS;
	});
}


/////////////////////////////////////////////////////////////
/// Commands that do nothing but wait
/////////////////////////////////////////////////////////////

namespace {

/// A barrier costs nothing in a queue that keeps the order, and tells when all before it is done.
cl_int
enqueueMarker(cl_command_queue queue, cl_command_type type, cl_uint count, cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		auto command = Command{};
		command.batched.emplace_back(gpud::command::Barrier{});
		return enqueue(queue, type, mv(command), count, waits, event);
	});
}

}  // namespace


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueMarkerWithWaitList(cl_command_queue queue, cl_uint count, cl_event const* waits,
										   cl_event* event) {
	return enqueueMarker(queue, CL_COMMAND_MARKER, count, waits, event);
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueBarrierWithWaitList(cl_command_queue queue, cl_uint count, cl_event const* waits,
											cl_event* event) {
	return enqueueMarker(queue, CL_COMMAND_BARRIER, count, waits, event);
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueMarker(cl_command_queue queue, cl_event* event) {
	return event ? enqueueMarker(queue, CL_COMMAND_MARKER, 0, nullptr, event) : CL_INVALID_VALUE;
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueBarrier(cl_command_queue queue) {
	return enqueueMarker(queue, CL_COMMAND_BARRIER, 0, nullptr, nullptr);
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueWaitForEvents(cl_command_queue queue, cl_uint count, cl_event const* events) {
	return count == 0 || !events ? CL_INVALID_VALUE : enqueueMarker(queue, CL_COMMAND_BARRIER, count, events, nullptr);
}
