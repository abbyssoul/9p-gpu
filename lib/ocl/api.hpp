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
 * lib9pgpu-ocl: the functions of OpenCL, and what they have in common
 *	@file		api.hpp
 ******************************************************************************/
#pragma once
#ifndef NINEPGPU_OCL_API_HPP
#define NINEPGPU_OCL_API_HPP

#include "objects.hpp"

#include <cstring>
#include <new>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>


namespace ninepgpu::ocl {

/// A new object, or why there is none.
template <typename T>
struct Made {
	Made(T* made) noexcept
		: object{made} {}
	Made(cl_int why) noexcept
		: error{why} {}

	T*	   object{nullptr};
	cl_int error{CL_SUCCESS};
};

/// Programs in C can not take exceptions. They only come from the standard library here.
template <typename F>
cl_int
guarded(F&& work) noexcept {
	try {
		return work();
	} catch (std::bad_alloc const&) {
		return CL_OUT_OF_HOST_MEMORY;
	} catch (std::exception const& e) {  // Such as no more threads
		explain(e.what());
		return CL_OUT_OF_RESOURCES;
	}
}

template <typename T, typename F>
T*
make(cl_int* error, F&& work) noexcept {
	auto	   result = Made<T>{nullptr};
	auto const failed = guarded([&]() {
		result = work();
		return result.error;
	});
	if (error) {
		*error = failed;
	}
	return result.object;
}

/// The answer to a question with "Info" in its name.
class Answer final {
public:
	Answer(size_t size, void* value, size_t* needed) noexcept
		: _size{size}
		, _value{value}
		, _needed{needed} {}

	cl_int bytes(void const* data, size_t size) const noexcept {
		if (_needed) {
			*_needed = size;
		}
		if (_value) {
			if (_size < size) {
				return CL_INVALID_VALUE;
			}
			if (size > 0) {
				std::memcpy(_value, data, size);
			}
		}
		return CL_SUCCESS;
	}

	/// The type is part of the answer: `value<cl_uint>(5)`.
	template <typename T>
	cl_int value(std::type_identity_t<T> const& value) const noexcept {
		static_assert(std::is_trivially_copyable_v<T>);
		return bytes(&value, sizeof(T));
	}

	template <typename T>
	cl_int list(std::span<T const> values) const noexcept {
		return bytes(values.data(), values.size_bytes());
	}

	cl_int text(std::string const& value) const noexcept { return bytes(value.c_str(), value.size() + 1); }

	void* dest() const noexcept { return _value; }

private:
	size_t const  _size;
	void* const	  _value;
	size_t* const _needed;
};

/**
 * Give a command to a queue. The caller has checked everything but the queue and the events.
 * @param isBlocking Wait until it is done.
 */
cl_int enqueue(cl_command_queue queue, cl_command_type type, Command&& command, cl_uint waitCount,
			   cl_event const* waits, cl_event* event, bool isBlocking = false);

/// Whether a queue can use a buffer, or a part of it. @return An error.
cl_int takeBuffer(cl_command_queue queue, cl_mem handle, size_t offset, size_t size, Command& command);

// Which are in the table. See the specification of OpenCL.
#define NINEPGPU_OCL_FUNCTIONS(X)               \
	X(clGetPlatformIDs)                         \
	X(clGetPlatformInfo)                        \
	X(clGetDeviceIDs)                           \
	X(clGetDeviceInfo)                          \
	X(clCreateContext)                          \
	X(clCreateContextFromType)                  \
	X(clRetainContext)                          \
	X(clReleaseContext)                         \
	X(clGetContextInfo)                         \
	X(clCreateCommandQueue)                     \
	X(clRetainCommandQueue)                     \
	X(clReleaseCommandQueue)                    \
	X(clGetCommandQueueInfo)                    \
	X(clCreateBuffer)                           \
	X(clRetainMemObject)                        \
	X(clReleaseMemObject)                       \
	X(clGetSupportedImageFormats)               \
	X(clGetMemObjectInfo)                       \
	X(clCreateProgramWithSource)                \
	X(clCreateProgramWithBinary)                \
	X(clRetainProgram)                          \
	X(clReleaseProgram)                         \
	X(clBuildProgram)                           \
	X(clCompileProgram)                         \
	X(clLinkProgram)                            \
	X(clUnloadCompiler)                         \
	X(clGetProgramInfo)                         \
	X(clGetProgramBuildInfo)                    \
	X(clCreateKernel)                           \
	X(clCreateKernelsInProgram)                 \
	X(clRetainKernel)                           \
	X(clReleaseKernel)                          \
	X(clSetKernelArg)                           \
	X(clGetKernelInfo)                          \
	X(clGetKernelWorkGroupInfo)                 \
	X(clWaitForEvents)                          \
	X(clGetEventInfo)                           \
	X(clRetainEvent)                            \
	X(clReleaseEvent)                           \
	X(clGetEventProfilingInfo)                  \
	X(clFlush)                                  \
	X(clFinish)                                 \
	X(clEnqueueReadBuffer)                      \
	X(clEnqueueWriteBuffer)                     \
	X(clEnqueueCopyBuffer)                      \
	X(clEnqueueMapBuffer)                       \
	X(clEnqueueUnmapMemObject)                  \
	X(clEnqueueNDRangeKernel)                   \
	X(clEnqueueTask)                            \
	X(clEnqueueMarker)                          \
	X(clEnqueueWaitForEvents)                   \
	X(clEnqueueBarrier)                         \
	X(clGetExtensionFunctionAddress)            \
	X(clSetEventCallback)                       \
	X(clCreateSubBuffer)                        \
	X(clSetMemObjectDestructorCallback)         \
	X(clCreateUserEvent)                        \
	X(clSetUserEventStatus)                     \
	X(clEnqueueReadBufferRect)                  \
	X(clEnqueueWriteBufferRect)                 \
	X(clEnqueueCopyBufferRect)                  \
	X(clRetainDevice)                           \
	X(clReleaseDevice)                          \
	X(clUnloadPlatformCompiler)                 \
	X(clGetKernelArgInfo)                       \
	X(clEnqueueFillBuffer)                      \
	X(clEnqueueMigrateMemObjects)               \
	X(clEnqueueMarkerWithWaitList)              \
	X(clEnqueueBarrierWithWaitList)             \
	X(clGetExtensionFunctionAddressForPlatform) \
	X(clCreateCommandQueueWithProperties)       \
	X(clCreateProgramWithIL)

#define NINEPGPU_OCL_DECLARE(name) decltype(::name) name;  // NOLINT(readability/braces)
NINEPGPU_OCL_FUNCTIONS(NINEPGPU_OCL_DECLARE)
#undef NINEPGPU_OCL_DECLARE

}  // End of namespace ninepgpu::ocl
#endif  // NINEPGPU_OCL_API_HPP
