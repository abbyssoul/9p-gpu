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
#include "openClBackend.hpp"
#include "../deviceFacts.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <limits>
#include <vector>

#include <unistd.h>

using namespace Solace;
using namespace gpud::worker;


namespace {

/// Of OpenCL 2.1: which languages a driver takes instead of source, such as "SPIR-V_1.2". Empty if none.
constexpr cl_device_info DeviceIlVersion = 0x105B;

/// The same text without the zeros at its end, and what is no ASCII replaced: it goes into a line of a file.
std::string
toLine(std::string text) {
	text.resize(std::min(text.find('\0'), text.size()));
	std::ranges::replace_if(text, [](char c) noexcept { return c < ' ' || c > '~'; }, '?');
	auto const first = text.find_first_not_of(' ');

	return first == std::string::npos ? std::string{} : text.substr(first, text.find_last_not_of(' ') - first + 1);
}

bool
hasWord(std::string_view words, std::string_view word) noexcept {
	while (!words.empty()) {
		auto const end = std::min(words.find(' '), words.size());
		if (words.substr(0, end) == word) {
			return true;
		}
		words.remove_prefix(std::min(end + 1, words.size()));
	}
	return false;
}

/// Whether it begins as a module does, in either byte order. Drivers can crash with other data, which ends the context.
/// Not all mistakes are found here.
bool
isSpirV(std::string_view source) noexcept {
	constexpr auto HeaderSize = size_t{20};
	auto		   magic	  = uint32{0};
	if (source.size() < HeaderSize || source.size() % sizeof(magic) != 0) {
		return false;
	}
	std::memcpy(&magic, source.data(), sizeof(magic));

	return magic == 0x07230203 || magic == 0x03022307;
}

std::vector<cl_device_id>
devicesOf(OpenCl const& cl, cl_platform_id platform) {
	auto count = cl_uint{0};
	if (cl.clGetDeviceIDs(platform, CL_DEVICE_TYPE_ALL, 0, nullptr, &count) != CL_SUCCESS) {
		return {};
	}
	auto devices = std::vector<cl_device_id>(count);
	if (cl.clGetDeviceIDs(platform, CL_DEVICE_TYPE_ALL, count, devices.data(), &count) != CL_SUCCESS) {
		return {};
	}
	devices.resize(std::min(devices.size(), static_cast<size_t>(count)));

	return devices;
}

}  // anonymous namespace


namespace gpud::worker {

/// Where commands of a batch go.
class ClQueue final : public GpuQueue {
public:
	ClQueue(OpenCl const& cl, cl_command_queue queue) noexcept
		: _cl{cl}
		, _queue{queue} {}

	~ClQueue() override { _cl.clReleaseCommandQueue(_queue); }

	ClQueue(ClQueue const&)				= delete;
	ClQueue& operator= (ClQueue const&) = delete;

	void flush() noexcept override { _cl.clFlush(_queue); }

	cl_command_queue get() const noexcept { return _queue; }

private:
	OpenCl const&		   _cl;
	cl_command_queue const _queue;
};


/// What all commands have in common: an event tells when they are done.
class ClWork : public GpuCommand {
public:
	explicit ClWork(OpenClBackend& backend) noexcept
		: _backend{backend} {}

	~ClWork() override {
		if (_event) {
			_backend._cl.clReleaseEvent(_event);
		}
	}

	ClWork(ClWork const&)			  = delete;
	ClWork& operator= (ClWork const&) = delete;

	Solace::Result<void, Error> start(GpuQueue& queue) override {
		if (auto const error = enqueue(static_cast<ClQueue&>(queue).get(), &_event); error != CL_SUCCESS) {
			_event = nullptr;
			return _backend.fail(error);
		}
		return Ok();
	}

	Solace::Result<GpuTimes, Error> finish() override {
		if (auto const error = _backend._cl.clWaitForEvents(1, &_event); error != CL_SUCCESS) {
			return _backend.fail(error);
		}
		auto const time = [this](cl_profiling_info what) noexcept {
			auto value = cl_ulong{0};
			return _backend._cl.clGetEventProfilingInfo(_event, what, sizeof(value), &value, nullptr) == CL_SUCCESS
					   ? uint64{value}
					   : 0;
		};
		auto const started = time(CL_PROFILING_COMMAND_START);
		auto const ended   = time(CL_PROFILING_COMMAND_END);
		if (started == 0 || ended < started) {  // Some drivers do not know it
			return Ok(GpuTimes{});
		}
		return Ok(GpuTimes{std::min(time(CL_PROFILING_COMMAND_SUBMIT), started), started, ended});
	}

	std::vector<std::shared_ptr<ClBuffer>> buffers;  //!< That it uses

protected:
	virtual cl_int enqueue(cl_command_queue queue, cl_event* event) noexcept = 0;

	OpenCl const& cl() const noexcept { return _backend._cl; }

private:
	OpenClBackend& _backend;
	cl_event	   _event{nullptr};
};


/// A kernel of its own for each command, as arguments belong to the kernel.
class ClCommand final : public ClWork {
public:
	ClCommand(OpenClBackend& backend, ClKernel&& kernel) noexcept
		: ClWork{backend}
		, _kernel{mv(kernel)} {}

	cl_kernel kernel() const noexcept { return _kernel.get(); }

	cl_uint				  dimensions{1};
	std::array<size_t, 3> offset{};
	std::array<size_t, 3> global{};
	std::array<size_t, 3> local{};
	bool				  hasLocal{false};
	std::vector<ClMemory> parts;  //!< Sub-buffers. They go before their buffers

private:
	cl_int enqueue(cl_command_queue queue, cl_event* event) noexcept override {
		return cl().clEnqueueNDRangeKernel(queue, _kernel.get(), dimensions, offset.data(), global.data(),
										   hasLocal ? local.data() : nullptr, 0, nullptr, event);
	}

	ClKernel _kernel;
};


/// Any other command, which is one call.
template <typename Enqueue>
class ClCall final : public ClWork {
public:
	ClCall(OpenClBackend& backend, Enqueue const& function) noexcept
		: ClWork{backend}
		, _enqueue{function} {}

private:
	cl_int enqueue(cl_command_queue queue, cl_event* event) noexcept override { return _enqueue(cl(), queue, event); }

	Enqueue const _enqueue;
};


namespace {

template <typename Enqueue>
GpuBackend::Prepared
makeCall(OpenClBackend& backend, std::vector<std::shared_ptr<ClBuffer>> buffers, Enqueue const& enqueue) {
	auto made	  = std::make_unique<ClCall<Enqueue>>(backend, enqueue);
	made->buffers = mv(buffers);

	return Ok(std::unique_ptr<GpuCommand>{mv(made)});
}

}  // anonymous namespace

}  // namespace gpud::worker


std::unique_ptr<GpuBackend>
OpenClBackend::make(OpenCl const& cl, unsigned device) {
	auto count = cl_uint{0};
	if (cl.clGetPlatformIDs(0, nullptr, &count) != CL_SUCCESS) {
		return nullptr;
	}
	auto platforms = std::vector<cl_platform_id>(count);
	if (cl.clGetPlatformIDs(count, platforms.data(), &count) != CL_SUCCESS) {
		return nullptr;
	}

	auto number = device;
	for (auto const wantsGpus : {true, false}) {
		for (auto* const platform : platforms) {
			for (auto* const candidate : devicesOf(cl, platform)) {
				auto type = cl_device_type{0};
				cl.clGetDeviceInfo(candidate, CL_DEVICE_TYPE, sizeof(type), &type, nullptr);
				if (((type & CL_DEVICE_TYPE_GPU) != 0) != wantsGpus || number-- != 0) {
					continue;
				}
				auto backend = std::make_unique<OpenClBackend>(cl, candidate);
				return backend->prepareDevice() ? mv(backend) : nullptr;
			}
		}
	}

	return nullptr;
}


bool
OpenClBackend::prepareDevice() noexcept {
	auto error = cl_int{CL_SUCCESS};
	_context   = _cl.clCreateContext(nullptr, 1, &_device, nullptr, nullptr, &error);
	if (error != CL_SUCCESS) {
		return false;
	}
	for (auto* const queue : {&_transfers, &_probes}) {
		*queue = _cl.clCreateCommandQueue(_context, _device, 0, &error);
		if (error != CL_SUCCESS) {
			return false;
		}
	}
	_probe = _cl.clCreateBuffer(_context, CL_MEM_READ_WRITE, sizeof(cl_uint), nullptr, &error);

	return error == CL_SUCCESS;
}


template <typename T>
T
OpenClBackend::deviceValue(cl_device_info what) const noexcept {
	auto value = T{};
	_cl.clGetDeviceInfo(_device, what, sizeof(value), &value, nullptr);

	return value;
}


std::string
OpenClBackend::deviceText(cl_device_info what) const {
	auto size = size_t{0};
	if (_cl.clGetDeviceInfo(_device, what, 0, nullptr, &size) != CL_SUCCESS) {
		return {};
	}
	auto text = std::string(size, '\0');
	if (_cl.clGetDeviceInfo(_device, what, size, text.data(), nullptr) != CL_SUCCESS) {
		return {};
	}

	return toLine(mv(text));
}


DeviceInfo
OpenClBackend::info() {
	auto result			 = DeviceInfo{.memoryBytes	 = deviceValue<cl_ulong>(CL_DEVICE_GLOBAL_MEM_SIZE),
									  .largestBuffer = deviceValue<cl_ulong>(CL_DEVICE_MAX_MEM_ALLOC_SIZE)};
	result.largestBuffer = std::min(result.largestBuffer, result.memoryBytes);

	auto const add = [&](std::string_view name, std::string const& value) {
		if (!value.empty() && value != "0") {
			result.text += std::string{name} + ": " + value + '\n';
		}
	};
	auto const number = [&](std::string_view name, uint64 value) { add(name, std::to_string(value)); };
	add("vendor", deviceText(CL_DEVICE_VENDOR));
	add("name", deviceText(CL_DEVICE_NAME));
	add("driver-version", deviceText(CL_DRIVER_VERSION));
	number("compute-units", deviceValue<cl_uint>(CL_DEVICE_MAX_COMPUTE_UNITS));
	number("max-workgroup-size", deviceValue<size_t>(CL_DEVICE_MAX_WORK_GROUP_SIZE));
	auto sizes = std::array<size_t, 8>{};
	if (deviceValue<cl_uint>(CL_DEVICE_MAX_WORK_ITEM_DIMENSIONS) >= 3 &&
		_cl.clGetDeviceInfo(_device, CL_DEVICE_MAX_WORK_ITEM_SIZES, sizeof(sizes), sizes.data(), nullptr) ==
			CL_SUCCESS) {
		add("max-workgroup-dims",
			std::to_string(sizes[0]) + ' ' + std::to_string(sizes[1]) + ' ' + std::to_string(sizes[2]));
	}
	number("max-local-mem-bytes", deviceValue<cl_ulong>(CL_DEVICE_LOCAL_MEM_SIZE));
	auto const takesSpirV =
		_cl.clCreateProgramWithIL && deviceText(DeviceIlVersion).find("SPIR-V") != std::string::npos;
	add("formats", takesSpirV ? "opencl-c spirv" : "opencl-c");

	struct Extension {
		std::string_view name;
		std::string_view ofOpenCl;
	};
	constexpr auto Extensions = std::array{
		Extension{"fp16", "cl_khr_fp16"},
		Extension{"fp64", "cl_khr_fp64"},
		Extension{"atomics64", "cl_khr_int64_base_atomics"},
		Extension{"subgroups", "cl_khr_subgroups"},
	};
	auto const all		= deviceText(CL_DEVICE_EXTENSIONS);
	auto	   selected = std::string{"int64"};  // The full profile has it always
	for (auto const& extension : Extensions) {
		if (hasWord(all, extension.ofOpenCl)) {
			selected += ' ' + std::string{extension.name};
		}
	}
	add("extensions", selected);
	number("buffer-offset-alignment", deviceValue<cl_uint>(CL_DEVICE_MEM_BASE_ADDR_ALIGN) / 8);  // It is in bits
	add("cl-device-version", deviceText(CL_DEVICE_VERSION));
	add("cl-device-opencl-c-version", deviceText(CL_DEVICE_OPENCL_C_VERSION));
	add("cl-device-extensions", all);
	for (auto const& fact : DeviceFacts) {
		auto value = uint64{0};  // All are little-endian here, so smaller ones fit too
		if (_cl.clGetDeviceInfo(_device, fact.id, fact.size, &value, nullptr) == CL_SUCCESS) {
			result.text += std::string{fact.name} + ": " + std::to_string(value) + '\n';  // 0 says something too
		}
	}

	return result;
}


Error
OpenClBackend::fail(cl_int error) noexcept {
	// A driver reports a fault of a kernel in one way or another. What matters is whether anything still works
	constexpr cl_uint Zero	= 0;
	auto			  event = cl_event{nullptr};
	auto const		  isQueued =
		_cl.clEnqueueFillBuffer(_probes, _probe, &Zero, sizeof(Zero), 0, sizeof(Zero), 0, nullptr, &event);
	if (isQueued != CL_SUCCESS || waitFor(event) != CL_SUCCESS) {
		::_exit(DeviceLost);
	}

	switch (error) {
	case CL_MEM_OBJECT_ALLOCATION_FAILURE:
	case CL_OUT_OF_RESOURCES:
	case CL_OUT_OF_HOST_MEMORY:
	case CL_INVALID_BUFFER_SIZE: return makeError(GenericError::NOMEM, "opencl");
	case CL_INVALID_VALUE:
	case CL_INVALID_ARG_INDEX:
	case CL_INVALID_ARG_VALUE:
	case CL_INVALID_ARG_SIZE:
	case CL_INVALID_KERNEL_ARGS:
	case CL_INVALID_WORK_DIMENSION:
	case CL_INVALID_WORK_GROUP_SIZE:
	case CL_INVALID_WORK_ITEM_SIZE:
	case CL_INVALID_GLOBAL_OFFSET:
	case CL_INVALID_GLOBAL_WORK_SIZE:
	case CL_MISALIGNED_SUB_BUFFER_OFFSET: return makeError(GenericError::INVAL, "opencl");
	case CL_INVALID_KERNEL_NAME: return makeError(GenericError::NOENT, "opencl");
	default: return makeError(GenericError::IO, "opencl");
	}
}


cl_int
OpenClBackend::waitFor(cl_event event) const noexcept {
	auto const error = _cl.clWaitForEvents(1, &event);
	_cl.clReleaseEvent(event);

	return error;
}


OpenClBackend::Result
OpenClBackend::allocate(BufferId buffer, uint64 bytes, BufferAccess access) {
	auto const flags = access == BufferAccess::ReadOnly	   ? CL_MEM_READ_ONLY
					   : access == BufferAccess::WriteOnly ? CL_MEM_WRITE_ONLY
														   : CL_MEM_READ_WRITE;
	auto	   error = cl_int{CL_SUCCESS};
	auto	   made	 = ClMemory{_cl.clCreateBuffer(_context, static_cast<cl_mem_flags>(flags), bytes, nullptr, &error),
								ClReleaser{&_cl}};
	if (error != CL_SUCCESS) {
		return fail(error);
	}

	// It clears what others left there. It is waited for, as only then some drivers notice that there is no memory
	constexpr cl_uint Zero	= 0;
	auto const		  size	= bytes % sizeof(Zero) == 0 ? sizeof(Zero) : 1;
	auto			  event = cl_event{nullptr};
	error = _cl.clEnqueueFillBuffer(_transfers, made.get(), &Zero, size, 0, bytes, 0, nullptr, &event);
	if (error == CL_SUCCESS) {
		error = waitFor(event);
	}
	if (error != CL_SUCCESS) {
		made.reset();
		return fail(error);
	}
	if (!_buffers.try_emplace(buffer, std::make_shared<ClBuffer>(ClBuffer{mv(made), bytes})).second) {
		return makeError(GenericError::INVAL, "opencl:allocate");
	}

	return Ok();
}


OpenClBackend::Result
OpenClBackend::free(BufferId buffer) {
	if (_buffers.erase(buffer) == 0) {
		return makeError(GenericError::NOENT, "opencl:free");
	}

	return Ok();
}


Solace::Result<std::shared_ptr<ClBuffer>, Error>
OpenClBackend::find(BufferId buffer, uint64 offset, uint64 count) const noexcept {
	auto const found = _buffers.find(buffer);
	if (found == _buffers.end()) {
		return makeError(GenericError::NOENT, "opencl:buffer");
	}
	if (offset > found->second->bytes || count > found->second->bytes - offset) {
		return makeError(GenericError::INVAL, "opencl:buffer");
	}

	return Ok(std::shared_ptr<ClBuffer>{found->second});
}


OpenClBackend::Result
OpenClBackend::write(BufferId buffer, uint64 offset, MemoryView data) {
	auto const found = find(buffer, offset, data.size());
	if (!found) {
		return Error{found.getError()};
	}
	if (data.size() == 0) {
		return Ok();
	}
	auto const error = _cl.clEnqueueWriteBuffer(_transfers, (*found)->memory.get(), CL_TRUE, offset, data.size(),
												data.dataAddress(), 0, nullptr, nullptr);
	if (error != CL_SUCCESS) {
		return fail(error);
	}

	return Ok();
}


OpenClBackend::Result
OpenClBackend::read(BufferId buffer, uint64 offset, MutableMemoryView dest) {
	auto const found = find(buffer, offset, dest.size());
	if (!found) {
		return Error{found.getError()};
	}
	if (dest.size() == 0) {
		return Ok();
	}
	auto const error = _cl.clEnqueueReadBuffer(_transfers, (*found)->memory.get(), CL_TRUE, offset, dest.size(),
											   dest.dataAddress(), 0, nullptr, nullptr);
	if (error != CL_SUCCESS) {
		return fail(error);
	}

	return Ok();
}


Solace::Result<BuildResult, Error>
OpenClBackend::build(ProgramId program, BuildFormat format, std::string_view source, std::string_view options) {
	auto result = BuildResult{};
	freeProgram(program);
	if (source.empty()) {
		result.log = "error: the source is empty\n";
		return Ok(mv(result));
	}

	auto		error = cl_int{CL_SUCCESS};
	auto const* text  = source.data();
	auto const	size  = source.size();
	auto		made  = ClProgram{nullptr, ClReleaser{&_cl}};
	if (format == BuildFormat::OpenClC) {
		made.reset(_cl.clCreateProgramWithSource(_context, 1, &text, &size, &error));
	} else if (!isSpirV(source)) {
		result.log = "error: this is no module of SPIR-V\n";
		return Ok(mv(result));
	} else if (_cl.clCreateProgramWithIL && !deviceText(DeviceIlVersion).empty()) {
		made.reset(_cl.clCreateProgramWithIL(_context, text, size, &error));
	} else {
		result.log = "error: this device does not take SPIR-V\n";
		return Ok(mv(result));
	}
	if (error == CL_SUCCESS) {
		// Kernels that know the kind of each argument can be protected from the wrong one
		auto const all = std::string{options} + (format == BuildFormat::OpenClC ? " -cl-kernel-arg-info" : "");
		error		   = _cl.clBuildProgram(made.get(), 1, &_device, all.c_str(), nullptr, nullptr);

		auto logSize = size_t{0};
		_cl.clGetProgramBuildInfo(made.get(), _device, CL_PROGRAM_BUILD_LOG, 0, nullptr, &logSize);
		result.log.resize(logSize);
		_cl.clGetProgramBuildInfo(made.get(), _device, CL_PROGRAM_BUILD_LOG, logSize, result.log.data(), nullptr);
		result.log.resize(std::min(result.log.find('\0'), result.log.size()));
		if (!result.log.empty() && result.log.back() != '\n') {
			result.log += '\n';
		}
	}
	if (error == CL_OUT_OF_HOST_MEMORY) {
		return makeError(GenericError::NOMEM, "opencl:build");
	}
	if (error != CL_SUCCESS) {
		if (error != CL_BUILD_PROGRAM_FAILURE || result.log.empty()) {
			result.log += "error: " + describeClError(error) + '\n';
		}
		return Ok(mv(result));
	}

	auto namesSize = size_t{0};
	_cl.clGetProgramInfo(made.get(), CL_PROGRAM_KERNEL_NAMES, 0, nullptr, &namesSize);
	result.kernels.resize(namesSize);
	_cl.clGetProgramInfo(made.get(), CL_PROGRAM_KERNEL_NAMES, namesSize, result.kernels.data(), nullptr);
	result.kernels = toLine(mv(result.kernels));
	std::ranges::replace(result.kernels, ';', ' ');
	result.details = describeKernels(made.get());
	result.isBuilt = true;

	auto const lock = std::lock_guard{_programsMutex};
	_programs.insert_or_assign(program, mv(made));

	return Ok(mv(result));
}


/// What clients can not know without the compiler. Drivers need not know all of it, and then it is "none" or 0.
std::string
OpenClBackend::describeKernels(cl_program program) const {
	auto count = cl_uint{0};
	_cl.clCreateKernelsInProgram(program, 0, nullptr, &count);
	auto kernels = std::vector<cl_kernel>(count, nullptr);
	if (count == 0 || _cl.clCreateKernelsInProgram(program, count, kernels.data(), nullptr) != CL_SUCCESS) {
		return {};
	}

	auto text = std::string{};
	for (auto* const handle : kernels) {
		auto const kernel  = ClKernel{handle, ClReleaser{&_cl}};
		auto const ofGroup = [&](cl_kernel_work_group_info what, auto value) {
			return _cl.clGetKernelWorkGroupInfo(handle, _device, what, sizeof(value), &value, nullptr) == CL_SUCCESS
					   ? value
					   : decltype(value){};
		};
		auto const ofArgument = [&](cl_uint index, cl_kernel_arg_info what) {
			auto size = size_t{0};
			if (_cl.clGetKernelArgInfo(handle, index, what, 0, nullptr, &size) != CL_SUCCESS) {
				return std::string{};
			}
			auto value = std::string(size, '\0');
			_cl.clGetKernelArgInfo(handle, index, what, size, value.data(), nullptr);
			return toLine(mv(value));
		};

		auto nameSize = size_t{0};
		_cl.clGetKernelInfo(handle, CL_KERNEL_FUNCTION_NAME, 0, nullptr, &nameSize);
		auto name = std::string(nameSize, '\0');
		_cl.clGetKernelInfo(handle, CL_KERNEL_FUNCTION_NAME, nameSize, name.data(), nullptr);
		auto argumentCount = cl_uint{0};
		_cl.clGetKernelInfo(handle, CL_KERNEL_NUM_ARGS, sizeof(argumentCount), &argumentCount, nullptr);
		auto const required = ofGroup(CL_KERNEL_COMPILE_WORK_GROUP_SIZE, std::array<size_t, 3>{});
		text += std::format("kernel: {} {} {} {} {} {} {} {}\n", toLine(mv(name)),
							ofGroup(CL_KERNEL_WORK_GROUP_SIZE, size_t{0}),
							ofGroup(CL_KERNEL_PREFERRED_WORK_GROUP_SIZE_MULTIPLE, size_t{0}),
							ofGroup(CL_KERNEL_LOCAL_MEM_SIZE, cl_ulong{0}),
							ofGroup(CL_KERNEL_PRIVATE_MEM_SIZE, cl_ulong{0}), required[0], required[1], required[2]);

		for (auto i = cl_uint{0}; i < argumentCount; ++i) {
			auto	   space   = cl_kernel_arg_address_qualifier{0};
			auto const isKnown = _cl.clGetKernelArgInfo(handle, i, CL_KERNEL_ARG_ADDRESS_QUALIFIER, sizeof(space),
														&space, nullptr) == CL_SUCCESS;
			auto	   access  = cl_kernel_arg_access_qualifier{CL_KERNEL_ARG_ACCESS_NONE};
			_cl.clGetKernelArgInfo(handle, i, CL_KERNEL_ARG_ACCESS_QUALIFIER, sizeof(access), &access, nullptr);
			auto qualifiers = cl_kernel_arg_type_qualifier{CL_KERNEL_ARG_TYPE_NONE};
			_cl.clGetKernelArgInfo(handle, i, CL_KERNEL_ARG_TYPE_QUALIFIER, sizeof(qualifiers), &qualifiers, nullptr);
			auto words = std::string{};
			for (auto const& [bit, word] : std::initializer_list<std::pair<cl_kernel_arg_type_qualifier, char const*>>{
					 {CL_KERNEL_ARG_TYPE_CONST, "const"},
					 {CL_KERNEL_ARG_TYPE_RESTRICT, "restrict"},
					 {CL_KERNEL_ARG_TYPE_VOLATILE, "volatile"},
				 }) {
				if ((qualifiers & bit) != 0) {
					words += (words.empty() ? "" : ",") + std::string{word};
				}
			}
			auto const argument = ofArgument(i, CL_KERNEL_ARG_NAME);
			auto const type		= ofArgument(i, CL_KERNEL_ARG_TYPE_NAME);
			text += std::format("argument: {} {} {} {} {}\n",
								!isKnown								  ? "none"
								: space == CL_KERNEL_ARG_ADDRESS_GLOBAL	  ? "global"
								: space == CL_KERNEL_ARG_ADDRESS_CONSTANT ? "constant"
								: space == CL_KERNEL_ARG_ADDRESS_LOCAL	  ? "local"
																		  : "private",
								access == CL_KERNEL_ARG_ACCESS_READ_ONLY	? "read_only"
								: access == CL_KERNEL_ARG_ACCESS_WRITE_ONLY ? "write_only"
								: access == CL_KERNEL_ARG_ACCESS_READ_WRITE ? "read_write"
																			: "none",
								words.empty() ? "none" : words, argument.empty() ? "none" : argument,
								type.empty() ? "none" : type);
		}
	}

	return text;
}


void
OpenClBackend::freeProgram(ProgramId program) {
	auto const lock = std::lock_guard{_programsMutex};
	_programs.erase(program);  // Its kernels keep what they need
}


OpenClBackend::Result
OpenClBackend::setArgument(ClCommand& command, cl_uint index, KernelArgument const& argument) {
	// A driver takes a number for a pointer if it is told to. That would only harm this process, but help nobody
	auto	   space   = cl_kernel_arg_address_qualifier{0};
	auto const isKnown = _cl.clGetKernelArgInfo(command.kernel(), index, CL_KERNEL_ARG_ADDRESS_QUALIFIER, sizeof(space),
												&space, nullptr) == CL_SUCCESS;
	auto const fits	   = [&]() noexcept {
		switch (argument.kind) {
		case KernelArgument::Kind::Buffer:
			return space == CL_KERNEL_ARG_ADDRESS_GLOBAL || space == CL_KERNEL_ARG_ADDRESS_CONSTANT;
		case KernelArgument::Kind::Local: return space == CL_KERNEL_ARG_ADDRESS_LOCAL;
		case KernelArgument::Kind::Value: return space == CL_KERNEL_ARG_ADDRESS_PRIVATE;
		}
		return false;
	};
	if (isKnown && !fits()) {
		return makeError(GenericError::INVAL, "opencl:argument");
	}

	auto error = cl_int{CL_SUCCESS};
	switch (argument.kind) {
	case KernelArgument::Kind::Value:
		if (argument.size == 0 || (!argument.data && argument.size > sizeof(argument.value))) {
			return makeError(GenericError::INVAL, "opencl:argument");
		}
		error =
			_cl.clSetKernelArg(command.kernel(), index, argument.size, argument.data ? argument.data : &argument.value);
		break;
	case KernelArgument::Kind::Local:
		if (argument.value == 0) {
			return makeError(GenericError::INVAL, "opencl:argument");
		}
		error = _cl.clSetKernelArg(command.kernel(), index, argument.value, nullptr);
		break;
	case KernelArgument::Kind::Buffer: {
		auto const found = _buffers.find(argument.value);
		if (found == _buffers.end()) {
			return makeError(GenericError::NOENT, "opencl:argument");
		}
		auto const& buffer = found->second;
		auto*		memory = buffer->memory.get();
		if (argument.offset >= buffer->bytes) {
			return makeError(GenericError::INVAL, "opencl:argument");
		}
		command.buffers.push_back(buffer);
		if (argument.offset > 0) {
			auto const region = cl_buffer_region{argument.offset, buffer->bytes - argument.offset};
			memory			  = _cl.clCreateSubBuffer(memory, 0, CL_BUFFER_CREATE_TYPE_REGION, &region, &error);
			if (error != CL_SUCCESS) {
				return fail(error);
			}
			command.parts.emplace_back(memory, ClReleaser{&_cl});
		}
		error = _cl.clSetKernelArg(command.kernel(), index, sizeof(memory), &memory);
		break;
	}
	}
	if (error != CL_SUCCESS) {
		return fail(error == CL_INVALID_MEM_OBJECT ? CL_INVALID_ARG_VALUE : error);
	}

	return Ok();
}


Solace::Result<std::unique_ptr<GpuQueue>, Error>
OpenClBackend::makeQueue(bool isOutOfOrder) {
	auto error = cl_int{CL_SUCCESS};
	auto flags = cl_command_queue_properties{CL_QUEUE_PROFILING_ENABLE};
	if (isOutOfOrder) {
		flags |= CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE;
	}
	auto* queue = _cl.clCreateCommandQueue(_context, _device, flags, &error);
	if (error != CL_SUCCESS && isOutOfOrder) {  // Commands may overlap, and need not
		queue = _cl.clCreateCommandQueue(_context, _device, CL_QUEUE_PROFILING_ENABLE, &error);
	}
	if (error != CL_SUCCESS) {
		return fail(error);
	}

	return Ok(std::unique_ptr<GpuQueue>{std::make_unique<ClQueue>(_cl, queue)});
}


OpenClBackend::Prepared
OpenClBackend::prepare(gpud::command::Copy const& copy) {
	auto from = find(copy.from, copy.fromOffset, copy.bytes);
	auto to	  = find(copy.to, copy.toOffset, copy.bytes);
	if (!from || !to) {
		return from ? to.moveError() : from.moveError();
	}

	return makeCall(*this, {*from, *to},
					[copy, source = (*from)->memory.get(),
					 dest = (*to)->memory.get()](OpenCl const& cl, cl_command_queue queue, cl_event* event) noexcept {
						return cl.clEnqueueCopyBuffer(queue, source, dest, copy.fromOffset, copy.toOffset, copy.bytes,
													  0, nullptr, event);
					});
}


OpenClBackend::Prepared
OpenClBackend::prepare(gpud::command::Fill const& fill) {
	auto to = find(fill.buffer, fill.offset, fill.bytes);
	if (!to) {
		return to.moveError();
	}

	return makeCall(
		*this, {*to},
		[fill, dest = (*to)->memory.get()](OpenCl const& cl, cl_command_queue queue, cl_event* event) noexcept {
			return cl.clEnqueueFillBuffer(queue, dest, fill.pattern.dataAddress(), fill.pattern.size(), fill.offset,
										  fill.bytes, 0, nullptr, event);
		});
}


OpenClBackend::Prepared
OpenClBackend::prepare(gpud::command::Write const& write) {
	auto to = find(write.buffer, write.offset, write.data.size());
	if (!to) {
		return to.moveError();
	}

	return makeCall(
		*this, {*to},
		[write, dest = (*to)->memory.get()](OpenCl const& cl, cl_command_queue queue, cl_event* event) noexcept {
			return cl.clEnqueueWriteBuffer(queue, dest, CL_FALSE, write.offset, write.data.size(),
										   write.data.dataAddress(), 0, nullptr, event);
		});
}


OpenClBackend::Prepared
OpenClBackend::prepareBarrier() {
	return makeCall(*this, {}, [](OpenCl const& cl, cl_command_queue queue, cl_event* event) noexcept {
		return cl.clEnqueueBarrierWithWaitList(queue, 0, nullptr, event);
	});
}


OpenClBackend::Prepared
OpenClBackend::prepare(KernelRun const& kernel) {
	auto const name	 = std::string{kernel.name.data(), kernel.nameSize};
	auto	   error = cl_int{CL_SUCCESS};
	auto	   made	 = ClKernel{nullptr, ClReleaser{&_cl}};
	{
		auto const lock	   = std::lock_guard{_programsMutex};
		auto const program = _programs.find(kernel.program);
		if (program == _programs.end()) {
			return makeError(GenericError::NOENT, "opencl:program");
		}
		made.reset(_cl.clCreateKernel(program->second.get(), name.c_str(), &error));
	}
	if (error != CL_SUCCESS) {
		return fail(error);
	}

	auto argumentCount = cl_uint{0};
	_cl.clGetKernelInfo(made.get(), CL_KERNEL_NUM_ARGS, sizeof(argumentCount), &argumentCount, nullptr);
	if (argumentCount != kernel.argumentCount) {
		return makeError(GenericError::INVAL, "opencl:arguments");
	}

	auto	   command = std::make_unique<ClCommand>(*this, mv(made));
	auto const limits  = [&]() noexcept {
		auto sizes = std::array<size_t, 8>{};
		_cl.clGetDeviceInfo(_device, CL_DEVICE_MAX_WORK_ITEM_SIZES, sizeof(sizes), sizes.data(), nullptr);
		return sizes;
	}();
	auto groupLimit = size_t{0};
	_cl.clGetKernelWorkGroupInfo(command->kernel(), _device, CL_KERNEL_WORK_GROUP_SIZE, sizeof(groupLimit), &groupLimit,
								 nullptr);
	command->dimensions = kernel.dimensions;
	command->hasLocal	= kernel.hasLocal != 0;
	auto groupSize		= uint64{1};
	for (size_t i = 0; i < kernel.dimensions; ++i) {
		// What a command can be refused for is said now, and not when it is its turn
		auto const global = kernel.global[i];
		auto const local  = command->hasLocal ? kernel.local[i] : 1;
		if (global == 0 || global > std::numeric_limits<uint64>::max() - kernel.offset[i] || local == 0 ||
			global % local != 0 || local > limits[i] || local > groupLimit / groupSize) {
			return makeError(GenericError::INVAL, "opencl:work");
		}
		groupSize *= local;
		command->global[i] = global;
		command->offset[i] = kernel.offset[i];
		command->local[i]  = local;
	}

	for (cl_uint i = 0; i < argumentCount; ++i) {
		if (auto set = setArgument(*command, i, kernel.arguments[i]); !set) {
			return set.moveError();
		}
	}

	return Ok(std::unique_ptr<GpuCommand>{mv(command)});
}
