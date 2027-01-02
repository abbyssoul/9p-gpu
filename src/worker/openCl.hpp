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
 * 9p-gpu-worker: the library of OpenCL
 *	@file		worker/openCl.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_WORKER_OPENCL_HPP
#define GPUD_WORKER_OPENCL_HPP

#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>

#include <string>


namespace gpud::worker {

/// Functions that are used. All are in OpenCL 1.2.
#define GPUD_OPENCL_FUNCTIONS(X)    \
	X(clBuildProgram)               \
	X(clCreateBuffer)               \
	X(clCreateCommandQueue)         \
	X(clCreateContext)              \
	X(clCreateKernel)               \
	X(clCreateKernelsInProgram)     \
	X(clCreateProgramWithSource)    \
	X(clCreateSubBuffer)            \
	X(clEnqueueBarrierWithWaitList) \
	X(clEnqueueCopyBuffer)          \
	X(clEnqueueFillBuffer)          \
	X(clEnqueueNDRangeKernel)       \
	X(clEnqueueReadBuffer)          \
	X(clEnqueueWriteBuffer)         \
	X(clFinish)                     \
	X(clFlush)                      \
	X(clGetDeviceIDs)               \
	X(clGetDeviceInfo)              \
	X(clGetEventProfilingInfo)      \
	X(clGetKernelArgInfo)           \
	X(clGetKernelInfo)              \
	X(clGetKernelWorkGroupInfo)     \
	X(clGetPlatformIDs)             \
	X(clGetPlatformInfo)            \
	X(clGetProgramBuildInfo)        \
	X(clGetProgramInfo)             \
	X(clReleaseCommandQueue)        \
	X(clReleaseEvent)               \
	X(clReleaseKernel)              \
	X(clReleaseMemObject)           \
	X(clReleaseProgram)             \
	X(clRetainProgram)              \
	X(clSetKernelArg)               \
	X(clWaitForEvents)

/**
 * The library of OpenCL, which finds the drivers of this computer. It is loaded when it is needed, and not linked: so a
 * computer needs no driver for the mock.
 */
struct OpenCl {
#define GPUD_DECLARE(name) decltype(&::name) name{nullptr};
	GPUD_OPENCL_FUNCTIONS(GPUD_DECLARE)  // NOLINT(readability/braces)
#undef GPUD_DECLARE

	/// Of OpenCL 2.1, for SPIR-V. Nullptr if the library is older.
	cl_program(CL_API_CALL* clCreateProgramWithIL)(cl_context, void const*, size_t, cl_int*) = nullptr;

	/// @return Nullptr if there is none, or one that lacks something. It is never unloaded.
	static OpenCl const* load() noexcept;
};

/// Name of an error, such as "CL_OUT_OF_RESOURCES", or its number.
std::string describeClError(cl_int error);

}  // End of namespace gpud::worker
#endif  // GPUD_WORKER_OPENCL_HPP
