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
 * 9p-gpu-worker: a backend without a GPU
 *	@file		worker/mockBackend.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_WORKER_MOCKBACKEND_HPP
#define GPUD_WORKER_MOCKBACKEND_HPP

#include "gpuBackend.hpp"


namespace gpud::worker {

/// Does everything in the memory of its process. It is for tests, so that they need no GPU.
class MockBackend final : public GpuBackend {
public:
	DeviceInfo info() override;
};

}  // End of namespace gpud::worker
#endif  // GPUD_WORKER_MOCKBACKEND_HPP
