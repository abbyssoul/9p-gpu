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

#include "../workerProtocol.hpp"

#include <solace/error.hpp>
#include <solace/memoryView.hpp>
#include <solace/mutableMemoryView.hpp>
#include <solace/result.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>


namespace gpud::worker {

struct DeviceInfo {
	std::uint64_t memoryBytes{0};
	std::uint64_t largestBuffer{0};
	std::string	  text{};  //!< More about it, for the file "info": lines of a name, ": " and a value
};

/// A command that was accepted: a kernel with its arguments.
class GpuCommand {
public:
	virtual ~GpuCommand() = default;

	/// Run it, and return when it is done. That can take for ever.
	virtual Solace::Result<void, Solace::Error> run() = 0;
};

/// What came of a build.
struct BuildResult {
	bool		isBuilt{false};
	std::string log{};  //!< For people, also if it went well
	std::string kernels{};  //!< Their names, with spaces between them
};

/// A GPU, for one context. It can block, and need not be able to cancel anything: the process is killed instead.
class GpuBackend {
public:
	virtual ~GpuBackend() = default;

	using BufferId = std::uint64_t;
	using Result   = Solace::Result<void, Solace::Error>;

	virtual DeviceInfo info() = 0;

	// Errors of these are errno values. The daemon only accepts EIO, ENOENT, ENOMEM and EINVAL.

	/// Allocate and clear. The memory must be there when this returns, and not only when it is used first.
	virtual Result allocate(BufferId buffer, std::uint64_t bytes, BufferAccess access)		   = 0;
	virtual Result free(BufferId buffer)													   = 0;
	virtual Result write(BufferId buffer, std::uint64_t offset, Solace::MemoryView data)	   = 0;
	virtual Result read(BufferId buffer, std::uint64_t offset, Solace::MutableMemoryView dest) = 0;

	using ProgramId = std::uint64_t;

	/**
	 * Build a program, in place of what it was before. This is called on a thread of its own, one after the other,
	 * while others call the rest: programs need a lock. @return An error only if the compiler could not do its work.
	 */
	virtual Solace::Result<BuildResult, Solace::Error> build(ProgramId program, BuildFormat format,
															 std::string_view source, std::string_view options) = 0;

	/// It need not have been built. It is not being built.
	virtual void freeProgram(ProgramId program) = 0;

	/// Check a command, and keep what it needs: buffers and programs of it stay until it is destroyed, even if they are
	/// freed.
	virtual Solace::Result<std::unique_ptr<GpuCommand>, Solace::Error> prepare(KernelRun const& kernel) = 0;
};

}  // End of namespace gpud::worker
#endif  // GPUD_WORKER_GPUBACKEND_HPP
