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

#include <cstdlib>
#include <map>
#include <memory>


namespace gpud::worker {

/// Does everything in the memory of its process. It is for tests, so that they need no GPU.
class MockBackend final : public GpuBackend {
public:
	DeviceInfo info() override;

	Result allocate(BufferId buffer, std::uint64_t bytes, BufferAccess access) override;
	Result free(BufferId buffer) override;
	Result write(BufferId buffer, std::uint64_t offset, Solace::MemoryView data) override;
	Result read(BufferId buffer, std::uint64_t offset, Solace::MutableMemoryView dest) override;

private:
	struct Releaser {
		void operator() (Solace::byte* memory) const noexcept { std::free(memory); }
	};

	struct Buffer {
		std::unique_ptr<Solace::byte[], Releaser> memory;
		std::uint64_t							  bytes{0};
	};

	/// @return Beginning of a part of a buffer, or an error if it has no such part.
	Solace::Result<Solace::byte*, Solace::Error> find(BufferId buffer, std::uint64_t offset, std::uint64_t count);

	std::map<BufferId, Buffer> _buffers;
	std::uint64_t			   _usedBytes{0};
};

}  // End of namespace gpud::worker
#endif  // GPUD_WORKER_MOCKBACKEND_HPP
