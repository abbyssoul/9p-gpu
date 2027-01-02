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
#include "openCl.hpp"

#include <dlfcn.h>

using namespace gpud::worker;


OpenCl const*
OpenCl::load() noexcept {
	static auto loaded = OpenCl{};

	auto* const library = ::dlopen("libOpenCL.so.1", RTLD_NOW | RTLD_LOCAL);
	if (!library) {
		return nullptr;
	}
#define GPUD_LOAD(name)                                                             \
	loaded.name = reinterpret_cast<decltype(loaded.name)>(::dlsym(library, #name)); \
	if (!loaded.name) {                                                             \
		return nullptr;                                                             \
	}
	GPUD_OPENCL_FUNCTIONS(GPUD_LOAD)
#undef GPUD_LOAD
	loaded.clCreateProgramWithIL =
		reinterpret_cast<decltype(loaded.clCreateProgramWithIL)>(::dlsym(library, "clCreateProgramWithIL"));

	return &loaded;
}


std::string
gpud::worker::describeClError(cl_int error) {
	switch (error) {
#define GPUD_NAME(name) \
	case name: return #name;
		GPUD_NAME(CL_DEVICE_NOT_AVAILABLE)
		GPUD_NAME(CL_COMPILER_NOT_AVAILABLE)
		GPUD_NAME(CL_MEM_OBJECT_ALLOCATION_FAILURE)
		GPUD_NAME(CL_OUT_OF_RESOURCES)
		GPUD_NAME(CL_OUT_OF_HOST_MEMORY)
		GPUD_NAME(CL_BUILD_PROGRAM_FAILURE)
		GPUD_NAME(CL_INVALID_VALUE)
		GPUD_NAME(CL_INVALID_BINARY)
		GPUD_NAME(CL_INVALID_BUILD_OPTIONS)
		GPUD_NAME(CL_INVALID_OPERATION)
		GPUD_NAME(CL_INVALID_COMMAND_QUEUE)
#undef GPUD_NAME
	default: return "error " + std::to_string(error) + " of OpenCL";
	}
}
