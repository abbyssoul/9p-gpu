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

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>


namespace gpud::worker {

/// Stands for the GPU. Who comes first gets it first, or commands that follow each other would keep transfers out.
class MockGpu final {
public:
	/// Has the GPU for itself, as long as it exists.
	class Use final {
	public:
		explicit Use(MockGpu& gpu);
		~Use();

		Use(Use const&)				= delete;
		Use& operator= (Use const&) = delete;

	private:
		MockGpu& _gpu;
	};

private:
	std::mutex				_mutex;
	std::condition_variable _isNext;
	std::uint64_t			_lastTicket{0};
	std::uint64_t			_served{0};
};


/// Memory of a buffer. It is there until the last command that uses it was destroyed.
struct MockBuffer {
	struct Releaser {
		void operator() (Solace::byte* address) const noexcept { std::free(address); }
	};

	MockBuffer(Solace::byte* buffer, std::uint64_t size, BufferAccess theAccess,
			   std::atomic<std::uint64_t>& used) noexcept
		: memory{buffer}
		, bytes{size}
		, access{theAccess}
		, usedBytes{used} {
		usedBytes += size;
	}
	~MockBuffer() { usedBytes -= bytes; }

	std::unique_ptr<Solace::byte[], Releaser> memory;
	std::uint64_t							  bytes;
	BufferAccess							  access;  //!< For kernels
	std::atomic<std::uint64_t>&				  usedBytes;
};


/**
 * Does everything in the memory of its process. It is for tests, so that they need no GPU. One thread can run commands
 * while another one does all the rest.
 */
class MockBackend final : public GpuBackend {
public:
	DeviceInfo info() override;

	Result allocate(BufferId buffer, std::uint64_t bytes, BufferAccess access) override;
	Result free(BufferId buffer) override;
	Result write(BufferId buffer, std::uint64_t offset, Solace::MemoryView data) override;
	Result read(BufferId buffer, std::uint64_t offset, Solace::MutableMemoryView dest) override;

	/**
	 * It compiles nothing: it only looks for kernels, and accepts those that it has itself. "#error" fails as usual.
	 * Options are for tests: "-mock-sleep" takes half a second, and "-mock-hang" never ends. "-mock-escape=<file>"
	 * tries to get at what a worker must not reach, and the log says what came of it.
	 */
	Solace::Result<BuildResult, Solace::Error> build(ProgramId program, BuildFormat format, std::string_view source,
													 std::string_view options) override;
	void									   freeProgram(ProgramId program) override;

	Prepared prepare(KernelRun const& kernel) override;
	Prepared prepare(gpud::command::Copy const& copy) override;
	Prepared prepare(gpud::command::Fill const& fill) override;
	Prepared prepare(gpud::command::Write const& write) override;
	Prepared prepareBarrier() override;

	Solace::Result<std::unique_ptr<GpuQueue>, Solace::Error> makeQueue(bool isOutOfOrder) override;

private:
	/// @return Beginning of a part of a buffer, which stays, or an error if it has no such part.
	Solace::Result<std::shared_ptr<Solace::byte>, Solace::Error> find(BufferId buffer, std::uint64_t offset,
																	  std::uint64_t count);

	MockGpu											_gpu;
	std::atomic<std::uint64_t>						_usedBytes{0};
	std::map<BufferId, std::shared_ptr<MockBuffer>> _buffers;

	std::mutex												_programsMutex;
	std::map<ProgramId, std::set<std::string, std::less<>>> _programs;  //!< Names of their kernels
};

}  // End of namespace gpud::worker
#endif  // GPUD_WORKER_MOCKBACKEND_HPP
