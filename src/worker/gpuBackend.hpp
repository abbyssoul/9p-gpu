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
 * 9p-gpu-worker: what a backend has to do
 *	@file		worker/gpuBackend.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_WORKER_GPUBACKEND_HPP
#define GPUD_WORKER_GPUBACKEND_HPP

#include <cstdint>


namespace gpud::worker {

struct DeviceInfo {
	std::uint64_t memoryBytes{0};
	std::uint64_t largestBuffer{0};
};


/// A GPU, for one context. It can block, and need not be able to cancel anything: the process is killed instead.
class GpuBackend {
public:
	virtual ~GpuBackend() = default;

	virtual DeviceInfo info() = 0;
};

}  // End of namespace gpud::worker
#endif  // GPUD_WORKER_GPUBACKEND_HPP
