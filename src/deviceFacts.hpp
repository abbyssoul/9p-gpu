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
 * 9p-gpu-worker and lib9pgpu-ocl: what OpenCL says about a device, as lines of "info"
 *	@file		deviceFacts.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_DEVICEFACTS_HPP
#define GPUD_DEVICEFACTS_HPP

#ifndef CL_TARGET_OPENCL_VERSION
#define CL_TARGET_OPENCL_VERSION 120
#endif
#include <CL/cl.h>
#include <CL/cl_ext.h>

#include <array>
#include <cstddef>


namespace gpud {

/// A number of clGetDeviceInfo, and the line that has it. Flags are numbers too.
struct DeviceFact {
	cl_device_info	   id;
	char const*		   name;
	std::size_t		   size;  //!< Of its type
	unsigned long long usual{0};  //!< For a server that does not say it. NOLINT(runtime/int)
};

/// What is the same for a program, wherever the GPU is. The rest, such as images, the client has to answer.
constexpr auto DeviceFacts = std::array{
	DeviceFact{CL_DEVICE_TYPE, "cl-device-type", 8, CL_DEVICE_TYPE_GPU},
	DeviceFact{CL_DEVICE_VENDOR_ID, "cl-device-vendor-id", 4},
	DeviceFact{CL_DEVICE_ADDRESS_BITS, "cl-device-address-bits", 4, 64},
	DeviceFact{CL_DEVICE_MAX_CLOCK_FREQUENCY, "cl-device-max-clock-frequency", 4},
	DeviceFact{CL_DEVICE_PREFERRED_VECTOR_WIDTH_CHAR, "cl-device-preferred-vector-width-char", 4, 1},
	DeviceFact{CL_DEVICE_PREFERRED_VECTOR_WIDTH_SHORT, "cl-device-preferred-vector-width-short", 4, 1},
	DeviceFact{CL_DEVICE_PREFERRED_VECTOR_WIDTH_INT, "cl-device-preferred-vector-width-int", 4, 1},
	DeviceFact{CL_DEVICE_PREFERRED_VECTOR_WIDTH_LONG, "cl-device-preferred-vector-width-long", 4, 1},
	DeviceFact{CL_DEVICE_PREFERRED_VECTOR_WIDTH_FLOAT, "cl-device-preferred-vector-width-float", 4, 1},
	DeviceFact{CL_DEVICE_PREFERRED_VECTOR_WIDTH_DOUBLE, "cl-device-preferred-vector-width-double", 4},
	DeviceFact{CL_DEVICE_PREFERRED_VECTOR_WIDTH_HALF, "cl-device-preferred-vector-width-half", 4},
	DeviceFact{CL_DEVICE_NATIVE_VECTOR_WIDTH_CHAR, "cl-device-native-vector-width-char", 4, 1},
	DeviceFact{CL_DEVICE_NATIVE_VECTOR_WIDTH_SHORT, "cl-device-native-vector-width-short", 4, 1},
	DeviceFact{CL_DEVICE_NATIVE_VECTOR_WIDTH_INT, "cl-device-native-vector-width-int", 4, 1},
	DeviceFact{CL_DEVICE_NATIVE_VECTOR_WIDTH_LONG, "cl-device-native-vector-width-long", 4, 1},
	DeviceFact{CL_DEVICE_NATIVE_VECTOR_WIDTH_FLOAT, "cl-device-native-vector-width-float", 4, 1},
	DeviceFact{CL_DEVICE_NATIVE_VECTOR_WIDTH_DOUBLE, "cl-device-native-vector-width-double", 4},
	DeviceFact{CL_DEVICE_NATIVE_VECTOR_WIDTH_HALF, "cl-device-native-vector-width-half", 4},
	DeviceFact{CL_DEVICE_MAX_PARAMETER_SIZE, "cl-device-max-parameter-size", 8, 1024},
	DeviceFact{CL_DEVICE_MEM_BASE_ADDR_ALIGN, "cl-device-mem-base-addr-align", 4, 1024},
	DeviceFact{CL_DEVICE_MIN_DATA_TYPE_ALIGN_SIZE, "cl-device-min-data-type-align-size", 4, 128},
	DeviceFact{CL_DEVICE_SINGLE_FP_CONFIG, "cl-device-single-fp-config", 8, CL_FP_ROUND_TO_NEAREST | CL_FP_INF_NAN},
	DeviceFact{CL_DEVICE_DOUBLE_FP_CONFIG, "cl-device-double-fp-config", 8},
	DeviceFact{CL_DEVICE_HALF_FP_CONFIG, "cl-device-half-fp-config", 8},
	DeviceFact{CL_DEVICE_GLOBAL_MEM_CACHE_TYPE, "cl-device-global-mem-cache-type", 4},
	DeviceFact{CL_DEVICE_GLOBAL_MEM_CACHELINE_SIZE, "cl-device-global-mem-cacheline-size", 4},
	DeviceFact{CL_DEVICE_GLOBAL_MEM_CACHE_SIZE, "cl-device-global-mem-cache-size", 8},
	DeviceFact{CL_DEVICE_MAX_CONSTANT_BUFFER_SIZE, "cl-device-max-constant-buffer-size", 8, 65536},
	DeviceFact{CL_DEVICE_MAX_CONSTANT_ARGS, "cl-device-max-constant-args", 4, 8},
	DeviceFact{CL_DEVICE_LOCAL_MEM_TYPE, "cl-device-local-mem-type", 4, CL_LOCAL},
	DeviceFact{CL_DEVICE_ERROR_CORRECTION_SUPPORT, "cl-device-error-correction-support", 4},
	DeviceFact{CL_DEVICE_PROFILING_TIMER_RESOLUTION, "cl-device-profiling-timer-resolution", 8, 1},
	DeviceFact{CL_DEVICE_ENDIAN_LITTLE, "cl-device-endian-little", 4, 1},
	DeviceFact{CL_DEVICE_PRINTF_BUFFER_SIZE, "cl-device-printf-buffer-size", 8, 65536},
};

}  // End of namespace gpud
#endif  // GPUD_DEVICEFACTS_HPP
