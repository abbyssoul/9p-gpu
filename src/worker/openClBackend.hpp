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
 * 9p-gpu-worker: a backend for all GPUs that have a driver for OpenCL
 *	@file		worker/openClBackend.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_WORKER_OPENCLBACKEND_HPP
#define GPUD_WORKER_OPENCLBACKEND_HPP

#include "gpuBackend.hpp"
#include "openCl.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>


namespace gpud::worker {

/// Releases an object of OpenCL.
struct ClReleaser {
	OpenCl const* cl{nullptr};

	void operator() (cl_mem object) const noexcept { cl->clReleaseMemObject(object); }
	void operator() (cl_kernel object) const noexcept { cl->clReleaseKernel(object); }
	void operator() (cl_program object) const noexcept { cl->clReleaseProgram(object); }
};

using ClMemory	= std::unique_ptr<std::remove_pointer_t<cl_mem>, ClReleaser>;
using ClKernel	= std::unique_ptr<std::remove_pointer_t<cl_kernel>, ClReleaser>;
using ClProgram = std::unique_ptr<std::remove_pointer_t<cl_program>, ClReleaser>;

/// Memory of the GPU. It is there until the last command that uses it was destroyed, as kernels keep no reference.
struct ClBuffer {
	ClMemory	  memory;
	std::uint64_t bytes{0};
};


/**
 * A GPU, or another device of OpenCL. Transfers have a queue of their own, so they do not wait for commands, if the GPU
 * can do both.
 *
 * Errors come late with OpenCL. So whatever is asked for is waited for, and after an error this tries whether the
 * device still does anything. If not, the process ends: the client has to begin again with another context.
 */
class OpenClBackend final : public GpuBackend {
public:
	/// @param device Number of the device: first all GPUs, in the order of their drivers, and then all others.
	/// @return Nullptr if there is no such device, or it can not be used.
	static std::unique_ptr<GpuBackend> make(OpenCl const& cl, unsigned device);

	OpenClBackend(OpenCl const& cl, cl_device_id device) noexcept
		: _cl{cl}
		, _device{device} {}

	DeviceInfo info() override;

	Result allocate(BufferId buffer, std::uint64_t bytes, BufferAccess access) override;
	Result free(BufferId buffer) override;
	Result write(BufferId buffer, std::uint64_t offset, Solace::MemoryView data) override;
	Result read(BufferId buffer, std::uint64_t offset, Solace::MutableMemoryView dest) override;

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
	friend class ClWork;

	bool		prepareDevice() noexcept;
	std::string deviceText(cl_device_info what) const;
	template <typename T>
	T deviceValue(cl_device_info what) const noexcept;

	std::string describeKernels(cl_program program) const;

	/// What an error comes to. It does not return if the device is lost.
	Solace::Error fail(cl_int error) noexcept;

	/// Wait for a command, and release its event.
	cl_int waitFor(cl_event event) const noexcept;

	Solace::Result<std::shared_ptr<ClBuffer>, Solace::Error> find(BufferId buffer, std::uint64_t offset,
																  std::uint64_t count) const noexcept;
	Solace::Result<void, Solace::Error>						 setArgument(class ClCommand& command, cl_uint index,
																		 KernelArgument const& argument);

	// They are never released: that could wait for a GPU that hangs, and the process is killed anyway
	OpenCl const&	 _cl;
	cl_device_id	 _device;
	cl_context		 _context{nullptr};
	cl_command_queue _transfers{nullptr};
	cl_command_queue _probes{nullptr};  //!< Apart from others, as a kernel that runs would hold it up
	cl_mem			 _probe{nullptr};  //!< To see if the device still works

	std::map<BufferId, std::shared_ptr<ClBuffer>> _buffers;

	std::mutex					   _programsMutex;
	std::map<ProgramId, ClProgram> _programs;  //!< Those that were built
};

}  // End of namespace gpud::worker
#endif  // GPUD_WORKER_OPENCLBACKEND_HPP
