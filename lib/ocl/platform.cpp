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
 * lib9pgpu-ocl: the platform, its devices, and what the loader calls
 *	@file		platform.cpp
 ******************************************************************************/
#include "../../src/deviceFacts.hpp"
#include "api.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <span>
#include <sstream>
#include <tuple>

using namespace ninepgpu;
using namespace ninepgpu::ocl;
using Solace::mv;


namespace {

constexpr auto PlatformName	   = "9p-gpu";
constexpr auto PlatformVendor  = "9p-gpu";
constexpr auto PlatformVersion = "OpenCL 1.2 9p-gpu";
constexpr auto PlatformSuffix  = "9PGPU";

/// Those of devices that only the compiler has to know. Others need functions, or objects that there are not.
constexpr auto KnownExtensions = std::array<std::string_view, 14>{
	"cl_khr_byte_addressable_store",
	"cl_khr_fp16",
	"cl_khr_fp64",
	"cl_khr_global_int32_base_atomics",
	"cl_khr_global_int32_extended_atomics",
	"cl_khr_local_int32_base_atomics",
	"cl_khr_local_int32_extended_atomics",
	"cl_khr_int64_base_atomics",
	"cl_khr_int64_extended_atomics",
	"cl_khr_extended_bit_ops",
	"cl_khr_il_program",
	"cl_khr_expect_assume",
	"cl_nv_pragma_unroll",
	"cl_amd_media_ops",
};

/// It is never destroyed: the program can use OpenCL until its very end.
struct Platform {
	_cl_platform_id								handle{};
	std::vector<std::unique_ptr<_cl_device_id>> devices{};

	static Platform& get() {
		static auto* const one = make();
		return *one;
	}

	static Platform* make() {
		auto*	   result = new Platform{};
		auto const config = readClientConfig();
		if (!config.error.empty()) {
			explain(config.error);
		}
		for (auto const& gpu : config.gpus) {
			auto info = readInfo(gpu.address, gpu.share);
			if (!info) {
				explain("the GPU '" + gpu.share +
						"' can not be used: " + std::string{std::strerror(info.getError().value())} + ", " +
						std::string{info.getError().tag().data(), info.getError().tag().size()});
				continue;
			}
			result->devices.push_back(std::make_unique<_cl_device_id>(gpu, info.moveResult()));
		}
		return result;
	}
};

bool
isPlatform(cl_platform_id platform) {
	return platform == nullptr || platform == &Platform::get().handle;
}

std::string
extensionsOf(cl_device_id device) {
	auto result = std::string{};
	auto words	= std::istringstream{device->text("cl-device-extensions")};
	for (auto word = std::string{}; words >> word;) {
		if (std::ranges::find(KnownExtensions, word) != KnownExtensions.end()) {
			result += (result.empty() ? "" : " ") + word;
		}
	}
	return result;
}

/// A question of a device, for what its server does not decide. @return CL_INVALID_VALUE if it is another one.
cl_int
answerOfClient(cl_device_id device, cl_device_info what, Answer const& answer) {
	switch (what) {
	case CL_DEVICE_IMAGE_SUPPORT:
	case CL_DEVICE_HOST_UNIFIED_MEMORY:
	case CL_DEVICE_LINKER_AVAILABLE: return answer.value<cl_bool>(CL_FALSE);
	case CL_DEVICE_AVAILABLE:
	case CL_DEVICE_COMPILER_AVAILABLE:
	case CL_DEVICE_PREFERRED_INTEROP_USER_SYNC: return answer.value<cl_bool>(CL_TRUE);
	case CL_DEVICE_MAX_READ_IMAGE_ARGS:
	case CL_DEVICE_MAX_WRITE_IMAGE_ARGS:
	case CL_DEVICE_MAX_SAMPLERS:
	case CL_DEVICE_PARTITION_MAX_SUB_DEVICES: return answer.value<cl_uint>(0);
	case CL_DEVICE_REFERENCE_COUNT: return answer.value<cl_uint>(1);
	case CL_DEVICE_MAX_WORK_ITEM_DIMENSIONS: return answer.value<cl_uint>(3);
	case CL_DEVICE_IMAGE2D_MAX_WIDTH:
	case CL_DEVICE_IMAGE2D_MAX_HEIGHT:
	case CL_DEVICE_IMAGE3D_MAX_WIDTH:
	case CL_DEVICE_IMAGE3D_MAX_HEIGHT:
	case CL_DEVICE_IMAGE3D_MAX_DEPTH:
	case CL_DEVICE_IMAGE_MAX_BUFFER_SIZE:
	case CL_DEVICE_IMAGE_MAX_ARRAY_SIZE: return answer.value<size_t>(0);
	case CL_DEVICE_EXECUTION_CAPABILITIES: return answer.value<cl_device_exec_capabilities>(CL_EXEC_KERNEL);
	case CL_DEVICE_QUEUE_PROPERTIES: return answer.value<cl_command_queue_properties>(CL_QUEUE_PROFILING_ENABLE);
	case CL_DEVICE_PLATFORM: return answer.value<cl_platform_id>(&Platform::get().handle);
	case CL_DEVICE_PARENT_DEVICE: return answer.value<cl_device_id>(nullptr);
	case CL_DEVICE_PARTITION_PROPERTIES:
	case CL_DEVICE_PARTITION_TYPE: return answer.value<cl_device_partition_property>(0);
	case CL_DEVICE_PARTITION_AFFINITY_DOMAIN: return answer.value<cl_device_affinity_domain>(0);
	case CL_DEVICE_PROFILE: return answer.text("FULL_PROFILE");
	case CL_DEVICE_BUILT_IN_KERNELS: return answer.text("");
	case CL_DEVICE_VERSION: return answer.text("OpenCL 1.2 9p-gpu");
	case CL_DEVICE_OPENCL_C_VERSION: return answer.text("OpenCL C 1.2 9p-gpu");
	case CL_DEVICE_IL_VERSION: return answer.text(device->has("formats", "spirv") ? "SPIR-V_1.0" : "");
	default: return CL_INVALID_VALUE;
	}
}

/// What to do with a function that there is not: an error, and nothing else.
template <typename F>
struct Missing;

template <typename R, typename... Args>
struct Missing<R CL_API_CALL(Args...)> {
	static R CL_API_CALL call([[maybe_unused]] Args... args) noexcept {
		if constexpr (std::is_same_v<R, cl_int>) {
			return CL_INVALID_OPERATION;
		} else if constexpr (std::is_pointer_v<R>) {
			if constexpr (sizeof...(Args) > 0) {
				auto const last = std::get<sizeof...(Args) - 1>(std::tuple{args...});
				if constexpr (std::is_same_v<decltype(last), cl_int* const>) {
					if (last) {
						*last = CL_INVALID_OPERATION;
					}
				}
			}
			return nullptr;
		}
	}
};

constexpr cl_icd_dispatch
makeDispatch() noexcept {
	auto table = cl_icd_dispatch{};
#define NINEPGPU_OCL_SET(name) table.name = &ninepgpu::ocl::name;
	NINEPGPU_OCL_FUNCTIONS(NINEPGPU_OCL_SET)  // NOLINT(readability/braces)
#undef NINEPGPU_OCL_SET

	auto const miss = []<typename F>(F*& place) noexcept { place = &Missing<F>::call; };
	miss(table.clSetCommandQueueProperty);
	miss(table.clCreateImage2D);
	miss(table.clCreateImage3D);
	miss(table.clGetImageInfo);
	miss(table.clCreateSampler);
	miss(table.clRetainSampler);
	miss(table.clReleaseSampler);
	miss(table.clGetSamplerInfo);
	miss(table.clEnqueueReadImage);
	miss(table.clEnqueueWriteImage);
	miss(table.clEnqueueCopyImage);
	miss(table.clEnqueueCopyImageToBuffer);
	miss(table.clEnqueueCopyBufferToImage);
	miss(table.clEnqueueMapImage);
	miss(table.clEnqueueNativeKernel);
	miss(table.clCreateFromGLBuffer);
	miss(table.clCreateFromGLTexture2D);
	miss(table.clCreateFromGLTexture3D);
	miss(table.clCreateFromGLRenderbuffer);
	miss(table.clGetGLObjectInfo);
	miss(table.clGetGLTextureInfo);
	miss(table.clEnqueueAcquireGLObjects);
	miss(table.clEnqueueReleaseGLObjects);
	miss(table.clGetGLContextInfoKHR);
	miss(table.clCreateSubDevicesEXT);
	miss(table.clRetainDeviceEXT);
	miss(table.clReleaseDeviceEXT);
	miss(table.clCreateEventFromGLsyncKHR);
	miss(table.clCreateSubDevices);
	miss(table.clCreateImage);
	miss(table.clCreateProgramWithBuiltInKernels);
	miss(table.clCompileProgram);
	miss(table.clLinkProgram);
	miss(table.clEnqueueFillImage);
	miss(table.clCreateFromGLTexture);
	miss(table.clCreateFromEGLImageKHR);
	miss(table.clEnqueueAcquireEGLObjectsKHR);
	miss(table.clEnqueueReleaseEGLObjectsKHR);
	miss(table.clCreateEventFromEGLSyncKHR);
	miss(table.clCreatePipe);
	miss(table.clGetPipeInfo);
	miss(table.clSVMAlloc);
	miss(table.clSVMFree);
	miss(table.clEnqueueSVMFree);
	miss(table.clEnqueueSVMMemcpy);
	miss(table.clEnqueueSVMMemFill);
	miss(table.clEnqueueSVMMap);
	miss(table.clEnqueueSVMUnmap);
	miss(table.clCreateSamplerWithProperties);
	miss(table.clSetKernelArgSVMPointer);
	miss(table.clSetKernelExecInfo);
	miss(table.clGetKernelSubGroupInfoKHR);
	miss(table.clCloneKernel);
	miss(table.clEnqueueSVMMigrateMem);
	miss(table.clGetDeviceAndHostTimer);
	miss(table.clGetHostTimer);
	miss(table.clGetKernelSubGroupInfo);
	miss(table.clSetDefaultDeviceCommandQueue);
	miss(table.clSetProgramReleaseCallback);
	miss(table.clSetProgramSpecializationConstant);
	miss(table.clCreateBufferWithProperties);
	miss(table.clCreateImageWithProperties);
	miss(table.clSetContextDestructorCallback);

	return table;
}

}  // namespace


constinit cl_icd_dispatch const ninepgpu::ocl::Dispatch = makeDispatch();


/////////////////////////////////////////////////////////////
/// Platform
/////////////////////////////////////////////////////////////

/// Without any GPU there is no platform: a program that takes the first one would get one that can do nothing.
cl_int CL_API_CALL
ninepgpu::ocl::clGetPlatformIDs(cl_uint count, cl_platform_id* platforms, cl_uint* found) {
	return guarded([&]() -> cl_int {
		if ((platforms == nullptr && found == nullptr) || (platforms != nullptr && count == 0)) {
			return CL_INVALID_VALUE;
		}
		auto&	   platform = Platform::get();
		auto const isThere	= !platform.devices.empty();
		if (found) {
			*found = isThere ? 1 : 0;
		}
		if (!isThere) {
			return CL_PLATFORM_NOT_FOUND_KHR;
		}
		if (platforms) {
			platforms[0] = &platform.handle;
		}
		return CL_SUCCESS;
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetPlatformInfo(cl_platform_id platform, cl_platform_info what, size_t size, void* value,
								 size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isPlatform(platform)) {
			return CL_INVALID_PLATFORM;
		}
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_PLATFORM_PROFILE: return answer.text("FULL_PROFILE");
		case CL_PLATFORM_VERSION: return answer.text(PlatformVersion);
		case CL_PLATFORM_NAME: return answer.text(PlatformName);
		case CL_PLATFORM_VENDOR: return answer.text(PlatformVendor);
		case CL_PLATFORM_EXTENSIONS: return answer.text("cl_khr_icd");
		case CL_PLATFORM_ICD_SUFFIX_KHR: return answer.text(PlatformSuffix);
		default: return CL_INVALID_VALUE;
		}
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clUnloadPlatformCompiler(cl_platform_id platform) {
	return isPlatform(platform) ? CL_SUCCESS : CL_INVALID_PLATFORM;
}


cl_int CL_API_CALL
ninepgpu::ocl::clUnloadCompiler() {
	return CL_SUCCESS;
}


void* CL_API_CALL
ninepgpu::ocl::clGetExtensionFunctionAddressForPlatform(cl_platform_id, char const* name) {
	return ninepgpu::ocl::clGetExtensionFunctionAddress(name);
}


/////////////////////////////////////////////////////////////
/// Devices
/////////////////////////////////////////////////////////////

cl_int CL_API_CALL
ninepgpu::ocl::clGetDeviceIDs(cl_platform_id platform, cl_device_type type, cl_uint count, cl_device_id* devices,
							  cl_uint* found) {
	return guarded([&]() -> cl_int {
		if (!isPlatform(platform)) {
			return CL_INVALID_PLATFORM;
		}
		if ((devices == nullptr && found == nullptr) || (devices != nullptr && count == 0)) {
			return CL_INVALID_VALUE;
		}
		constexpr auto Known = cl_device_type{CL_DEVICE_TYPE_DEFAULT | CL_DEVICE_TYPE_CPU | CL_DEVICE_TYPE_GPU |
											  CL_DEVICE_TYPE_ACCELERATOR | CL_DEVICE_TYPE_CUSTOM};
		if (type == 0 || (type != CL_DEVICE_TYPE_ALL && (type & ~Known) != 0)) {
			return CL_INVALID_DEVICE_TYPE;
		}
		auto number = cl_uint{0};
		for (auto const& device : Platform::get().devices) {
			if ((device->deviceType & type) == 0 && ((type & CL_DEVICE_TYPE_DEFAULT) == 0 || number > 0)) {
				continue;
			}
			if (devices && number < count) {
				devices[number] = device.get();
			}
			++number;
		}
		if (found) {
			*found = number;
		}
		return number == 0 ? CL_DEVICE_NOT_FOUND : CL_SUCCESS;
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetDeviceInfo(cl_device_id device, cl_device_info what, size_t size, void* value, size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(device)) {
			return CL_INVALID_DEVICE;
		}
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_DEVICE_NAME: return answer.text(device->text("name"));
		case CL_DEVICE_VENDOR: return answer.text(device->text("vendor"));
		case CL_DRIVER_VERSION: return answer.text(device->text("driver-version"));
		case CL_DEVICE_EXTENSIONS: return answer.text(extensionsOf(device));
		case CL_DEVICE_MAX_COMPUTE_UNITS:
			return answer.value<cl_uint>(static_cast<cl_uint>(device->number("compute-units", 1)));
		case CL_DEVICE_MAX_WORK_GROUP_SIZE: return answer.value<size_t>(device->largestGroup);
		case CL_DEVICE_MAX_WORK_ITEM_SIZES: return answer.list(std::span<size_t const>{device->largestSides});
		case CL_DEVICE_GLOBAL_MEM_SIZE: return answer.value<cl_ulong>(device->memoryBytes);
		case CL_DEVICE_MAX_MEM_ALLOC_SIZE: return answer.value<cl_ulong>(device->largestBuffer);
		case CL_DEVICE_LOCAL_MEM_SIZE: return answer.value<cl_ulong>(device->localBytes);
		case CL_DEVICE_MEM_BASE_ADDR_ALIGN: return answer.value<cl_uint>(static_cast<cl_uint>(device->alignment * 8));
		default: break;
		}
		auto const fact = std::ranges::find(gpud::DeviceFacts, what, &gpud::DeviceFact::id);
		if (fact != gpud::DeviceFacts.end()) {
			auto const number = device->number(fact->name, fact->usual);
			return answer.bytes(&number, fact->size);  // Little-endian
		}
		return answerOfClient(device, what, answer);
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clRetainDevice(cl_device_id device) {
	return isValid(device) ? CL_SUCCESS : CL_INVALID_DEVICE;
}


cl_int CL_API_CALL
ninepgpu::ocl::clReleaseDevice(cl_device_id device) {
	return isValid(device) ? CL_SUCCESS : CL_INVALID_DEVICE;
}


/////////////////////////////////////////////////////////////
/// The only functions that the library shows
/////////////////////////////////////////////////////////////

extern "C" {

[[gnu::visibility("default")]] cl_int CL_API_CALL
clIcdGetPlatformIDsKHR(cl_uint count, cl_platform_id* platforms, cl_uint* found) {
	return ninepgpu::ocl::clGetPlatformIDs(count, platforms, found);
}

}  // extern "C"


void* CL_API_CALL
ninepgpu::ocl::clGetExtensionFunctionAddress(char const* name) {
	auto const asked = std::string_view{name ? name : ""};
	if (asked == "clIcdGetPlatformIDsKHR") {
		return reinterpret_cast<void*>(&clIcdGetPlatformIDsKHR);
	}
	return asked == "clCreateProgramWithILKHR" ? reinterpret_cast<void*>(&ninepgpu::ocl::clCreateProgramWithIL)
											   : nullptr;
}


extern "C" {

[[gnu::visibility("default")]] void* CL_API_CALL
clGetExtensionFunctionAddress(char const* name) {
	return ninepgpu::ocl::clGetExtensionFunctionAddress(name);
}

[[gnu::visibility("default")]] cl_int CL_API_CALL
clGetPlatformInfo(cl_platform_id platform, cl_platform_info what, size_t size, void* value, size_t* needed) {
	return ninepgpu::ocl::clGetPlatformInfo(platform, what, size, value, needed);
}

}  // extern "C"
