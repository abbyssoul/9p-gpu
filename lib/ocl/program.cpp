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
 * lib9pgpu-ocl: programs and kernels
 *	@file		program.cpp
 ******************************************************************************/
#include "api.hpp"

#include <algorithm>
#include <cerrno>
#include <format>
#include <span>

using namespace ninepgpu;
using namespace ninepgpu::ocl;
using Solace::mv;


namespace {

/// A "binary" is what a program can be built from again: a driver's would only be for the GPU that has made it.
constexpr auto BinaryHead = std::string_view{"9p-gpu program 1\n"};

constexpr auto OpenClC = std::string_view{"opencl-c"};
constexpr auto SpirV   = std::string_view{"spirv"};

constexpr auto LongestOptions = size_t{2048};

std::string
binaryOf(_cl_program const& program) {
	return std::format("{}{}\n{}\n{}{}", BinaryHead, program.format, program.options.size(), program.options,
					   program.source);
}

/// @return Nullptr if it is none.
std::unique_ptr<_cl_program>
readBinary(cl_context context, std::string_view bytes) {
	if (!bytes.starts_with(BinaryHead)) {
		return nullptr;
	}
	bytes.remove_prefix(BinaryHead.size());
	auto const line = [&bytes]() noexcept {
		auto const end	  = std::min(bytes.find('\n'), bytes.size());
		auto const result = bytes.substr(0, end);
		bytes.remove_prefix(std::min(end + 1, bytes.size()));
		return result;
	};
	auto const format = line();
	auto const number = line();
	auto	   size	  = size_t{0};
	for (auto const c : number) {
		if (c < '0' || c > '9' || size > LongestOptions) {
			return nullptr;
		}
		size = size * 10 + static_cast<size_t>(c - '0');
	}
	if ((format != OpenClC && format != SpirV) || size > bytes.size() || size > LongestOptions) {
		return nullptr;
	}
	auto program	 = std::make_unique<_cl_program>(context, std::string{format}, std::string{bytes.substr(size)});
	program->options = bytes.substr(0, size);

	return program;
}

Made<_cl_program>
makeFromIl(cl_context context, void const* il, size_t size) {
	if (!isValid(context)) {
		return CL_INVALID_CONTEXT;
	}
	if (!il || size == 0) {
		return CL_INVALID_VALUE;
	}
	if (!context->device->has("formats", SpirV)) {
		return CL_INVALID_OPERATION;
	}
	return new _cl_program{context, std::string{SpirV}, std::string{static_cast<char const*>(il), size}};
}

/// Of a value, if its name says so. 0 if not, as for a struct.
size_t
sizeOfType(std::string_view type) noexcept {
	struct Known {
		std::string_view name;
		size_t			 size;
	};
	constexpr auto All = std::array{
		Known{"char", 1}, Known{"uchar", 1}, Known{"unsigned char", 1}, Known{"short", 2},	Known{"ushort", 2},
		Known{"half", 2}, Known{"int", 4},	 Known{"uint", 4},			Known{"float", 4},	Known{"unsigned int", 4},
		Known{"long", 8}, Known{"ulong", 8}, Known{"unsigned long", 8}, Known{"double", 8},
	};
	auto width = size_t{1};
	if (auto const end = type.find_last_not_of("0123456789"); end + 1 < type.size()) {
		width = 0;
		for (auto const c : type.substr(end + 1)) {
			width = width * 10 + static_cast<size_t>(c - '0');
		}
		width = width == 3 ? 4 : width;  // It takes as much room
		type  = type.substr(0, end + 1);
	}
	auto const found = std::ranges::find(All, type, &Known::name);

	return found == All.end() || width == 0 || width > 16 ? 0 : found->size * width;
}

}  // namespace


/////////////////////////////////////////////////////////////
/// Programs
/////////////////////////////////////////////////////////////

cl_program CL_API_CALL
ninepgpu::ocl::clCreateProgramWithSource(cl_context context, cl_uint count, char const** texts, size_t const* sizes,
										 cl_int* error) {
	return make<_cl_program>(error, [&]() -> Made<_cl_program> {
		if (!isValid(context)) {
			return CL_INVALID_CONTEXT;
		}
		if (count == 0 || !texts) {
			return CL_INVALID_VALUE;
		}
		auto source = std::string{};
		for (auto i = cl_uint{0}; i < count; ++i) {
			if (!texts[i]) {
				return CL_INVALID_VALUE;
			}
			source.append(texts[i], sizes && sizes[i] != 0 ? sizes[i] : std::strlen(texts[i]));
		}
		// Some programs count the zero at the end
		std::erase(source, '\0');
		return new _cl_program{context, std::string{OpenClC}, mv(source)};
	});
}


cl_program CL_API_CALL
ninepgpu::ocl::clCreateProgramWithIL(cl_context context, void const* il, size_t size, cl_int* error) {
	return make<_cl_program>(error, [&]() { return makeFromIl(context, il, size); });
}


cl_program CL_API_CALL
ninepgpu::ocl::clCreateProgramWithBinary(cl_context context, cl_uint count, cl_device_id const* devices,
										 size_t const* sizes, unsigned char const** binaries, cl_int* status,
										 cl_int* error) {
	return make<_cl_program>(error, [&]() -> Made<_cl_program> {
		if (!isValid(context)) {
			return CL_INVALID_CONTEXT;
		}
		if (count != 1 || !devices || !sizes || !binaries || !binaries[0] || sizes[0] == 0) {
			return CL_INVALID_VALUE;
		}
		if (devices[0] != context->device) {
			return CL_INVALID_DEVICE;
		}
		auto program = readBinary(context, {reinterpret_cast<char const*>(binaries[0]), sizes[0]});
		if (status) {
			*status = program ? CL_SUCCESS : CL_INVALID_BINARY;
		}
		if (!program) {
			return CL_INVALID_BINARY;
		}
		return program.release();
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clRetainProgram(cl_program program) {
	return retain(program, CL_INVALID_PROGRAM);
}


cl_int CL_API_CALL
ninepgpu::ocl::clReleaseProgram(cl_program program) {
	return release(program, CL_INVALID_PROGRAM);
}


/// It waits, also if there is a callback.
cl_int CL_API_CALL
ninepgpu::ocl::clBuildProgram(cl_program program, cl_uint count, cl_device_id const* devices, char const* options,
							  void(CL_CALLBACK* callback)(cl_program, void*), void* data) {
	auto const result = guarded([&]() -> cl_int {
		if (!isValid(program)) {
			return CL_INVALID_PROGRAM;
		}
		if ((count == 0) != (devices == nullptr) || (!callback && data)) {
			return CL_INVALID_VALUE;
		}
		if (count > 1 || (devices && devices[0] != program->context->device)) {
			return CL_INVALID_DEVICE;
		}
		auto const lock = std::lock_guard{program->mutex};
		if (program->kernels > 0) {
			return CL_INVALID_OPERATION;
		}
		auto line = options ? std::string{options} : program->options;
		std::ranges::replace_if(line, [](char c) noexcept { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
		if (line.size() > LongestOptions) {
			return CL_INVALID_BUILD_OPTIONS;
		}

		auto& remote	 = *program->context->remote;
		program->options = mv(line);
		program->status	 = CL_BUILD_ERROR;
		program->log.clear();
		program->built.reset();
		auto number = remote.makeProgram();
		if (!number && number.getError().value() == ENOSPC) {
			program->context->service->drain();  // The one before is still to be freed
			number = remote.makeProgram();
		}
		if (!number) {
			program->log = "9p-gpu: the server takes no more programs, see max-programs-per-context\n";
			return CL_OUT_OF_RESOURCES;
		}
		auto built	   = std::make_shared<Built>();
		built->context = program->context;
		built->program = *number;
		auto made	   = remote.build(*number, program->format, program->source, program->options);
		program->log   = mv(made.log);
		if (made.error != 0) {
			if (program->log.empty()) {
				program->log = std::string{"9p-gpu: "} + std::strerror(made.error) + '\n';
			}
			explain("a program was not built: " + program->log);
			return made.error == EINVAL ? CL_BUILD_PROGRAM_FAILURE : CL_OUT_OF_RESOURCES;
		}
		built->kernels	= mv(made.kernels);
		program->built	= mv(built);
		program->status = CL_BUILD_SUCCESS;
		return CL_SUCCESS;
	});
	if (callback && isValid(program)) {
		callback(program, data);
	}
	return result;
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetProgramInfo(cl_program program, cl_program_info what, size_t size, void* value, size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(program)) {
			return CL_INVALID_PROGRAM;
		}
		auto const answer = Answer{size, value, needed};
		auto const lock	  = std::lock_guard{program->mutex};
		switch (what) {
		case CL_PROGRAM_REFERENCE_COUNT: return answer.value<cl_uint>(program->users);
		case CL_PROGRAM_CONTEXT: return answer.value<cl_context>(program->context.get());
		case CL_PROGRAM_NUM_DEVICES: return answer.value<cl_uint>(1);
		case CL_PROGRAM_DEVICES: return answer.value<cl_device_id>(program->context->device);
		case CL_PROGRAM_SOURCE: return answer.text(program->format == OpenClC ? program->source : std::string{});
		case CL_PROGRAM_IL:
			return program->format == SpirV ? answer.bytes(program->source.data(), program->source.size())
											: answer.bytes(nullptr, 0);
		case CL_PROGRAM_BINARY_SIZES: return answer.value<size_t>(program->built ? binaryOf(*program).size() : 0);
		case CL_PROGRAM_BINARIES: {  // The program gives a list of places
			if (value && size >= sizeof(void*) && program->built) {
				auto const binary = binaryOf(*program);
				if (auto* const dest = *static_cast<void**>(value)) {
					std::memcpy(dest, binary.data(), binary.size());
				}
			}
			if (needed) {
				*needed = sizeof(void*);
			}
			return value && size < sizeof(void*) ? CL_INVALID_VALUE : CL_SUCCESS;
		}
		case CL_PROGRAM_NUM_KERNELS:
		case CL_PROGRAM_KERNEL_NAMES: {
			if (!program->built) {
				return CL_INVALID_PROGRAM_EXECUTABLE;
			}
			auto const& kernels = program->built->kernels;
			if (what == CL_PROGRAM_NUM_KERNELS) {
				return answer.value<size_t>(kernels.size());
			}
			auto names = std::string{};
			for (auto const& kernel : kernels) {
				names += (names.empty() ? "" : ";") + kernel.name;
			}
			return answer.text(names);
		}
		default: return CL_INVALID_VALUE;
		}
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetProgramBuildInfo(cl_program program, cl_device_id device, cl_program_build_info what, size_t size,
									 void* value, size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(program)) {
			return CL_INVALID_PROGRAM;
		}
		if (device != program->context->device) {
			return CL_INVALID_DEVICE;
		}
		auto const answer = Answer{size, value, needed};
		auto const lock	  = std::lock_guard{program->mutex};
		switch (what) {
		case CL_PROGRAM_BUILD_STATUS: return answer.value<cl_build_status>(program->status);
		case CL_PROGRAM_BUILD_OPTIONS: return answer.text(program->options);
		case CL_PROGRAM_BUILD_LOG: return answer.text(program->log);
		case CL_PROGRAM_BINARY_TYPE:
			return answer.value<cl_program_binary_type>(program->built ? CL_PROGRAM_BINARY_TYPE_EXECUTABLE
																	   : CL_PROGRAM_BINARY_TYPE_NONE);
		case CL_PROGRAM_BUILD_GLOBAL_VARIABLE_TOTAL_SIZE: return answer.value<size_t>(0);
		default: return CL_INVALID_VALUE;
		}
	});
}


/////////////////////////////////////////////////////////////
/// Kernels
/////////////////////////////////////////////////////////////

cl_kernel CL_API_CALL
ninepgpu::ocl::clCreateKernel(cl_program program, char const* name, cl_int* error) {
	return make<_cl_kernel>(error, [&]() -> Made<_cl_kernel> {
		if (!isValid(program)) {
			return CL_INVALID_PROGRAM;
		}
		if (!name) {
			return CL_INVALID_VALUE;
		}
		auto const lock = std::lock_guard{program->mutex};
		if (!program->built) {
			return CL_INVALID_PROGRAM_EXECUTABLE;
		}
		auto const found = std::ranges::find(program->built->kernels, std::string_view{name}, &KernelInfo::name);
		if (found == program->built->kernels.end()) {
			return CL_INVALID_KERNEL_NAME;
		}
		return new _cl_kernel{program, program->built, *found};
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clCreateKernelsInProgram(cl_program program, cl_uint count, cl_kernel* kernels, cl_uint* found) {
	return guarded([&]() -> cl_int {
		if (!isValid(program)) {
			return CL_INVALID_PROGRAM;
		}
		auto const lock = std::lock_guard{program->mutex};
		if (!program->built) {
			return CL_INVALID_PROGRAM_EXECUTABLE;
		}
		auto const& all = program->built->kernels;
		if (kernels && count < all.size()) {
			return CL_INVALID_VALUE;
		}
		if (found) {
			*found = static_cast<cl_uint>(all.size());
		}
		if (kernels) {
			auto made = std::vector<std::unique_ptr<_cl_kernel>>{};
			for (auto const& kernel : all) {
				made.push_back(std::make_unique<_cl_kernel>(program, program->built, kernel));
			}
			std::ranges::transform(made, kernels, [](auto& kernel) noexcept { return kernel.release(); });
		}
		return CL_SUCCESS;
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clRetainKernel(cl_kernel kernel) {
	return retain(kernel, CL_INVALID_KERNEL);
}


cl_int CL_API_CALL
ninepgpu::ocl::clReleaseKernel(cl_kernel kernel) {
	return release(kernel, CL_INVALID_KERNEL);
}


/// The same bytes can be a number or the handle of a buffer: what the compiler knows decides, if it says so.
cl_int CL_API_CALL
ninepgpu::ocl::clSetKernelArg(cl_kernel kernel, cl_uint index, size_t size, void const* value) {
	return guarded([&]() -> cl_int {
		if (!isValid(kernel)) {
			return CL_INVALID_KERNEL;
		}
		if (index >= kernel->arguments.size()) {
			return CL_INVALID_ARG_INDEX;
		}
		auto const& info   = kernel->info.arguments[index];
		auto		handle = cl_mem{nullptr};
		auto const	asked  = std::string_view{info.addressSpace};
		auto const	canBe  = value && size == sizeof(handle);
		if (canBe) {
			std::memcpy(&handle, value, sizeof(handle));
		}
		using Is	 = _cl_kernel::Argument::Is;
		auto made	 = _cl_kernel::Argument{};
		auto isKnown = asked != "none";
		if (asked == "global" || asked == "constant" || (!isKnown && canBe && !findBuffer(handle).isNone())) {
			if (size != sizeof(handle)) {
				return CL_INVALID_ARG_SIZE;
			}
			auto const buffer = findBuffer(handle);
			if (buffer.isNone()) {  // Kernels can not get a null pointer here, as the server has no way to say so
				return value && handle ? CL_INVALID_MEM_OBJECT : CL_INVALID_ARG_VALUE;
			}
			if (buffer->context.get() != kernel->program->context.get()) {
				return CL_INVALID_MEM_OBJECT;
			}
			made.is		= Is::Buffer;
			made.buffer = handle;
		} else if (asked == "local" || (!isKnown && !value)) {
			if (size == 0) {
				return CL_INVALID_ARG_SIZE;
			}
			if (value) {
				return CL_INVALID_ARG_VALUE;
			}
			made.is			= Is::Local;
			made.localBytes = size;
		} else {
			if (!value) {
				return CL_INVALID_ARG_VALUE;
			}
			auto const expected = sizeOfType(info.type);
			if (size == 0 || size > gpud::BatchReader::MaxScalar || (expected != 0 && size != expected)) {
				return CL_INVALID_ARG_SIZE;
			}
			auto const* const begin = static_cast<std::byte const*>(value);
			made.is					= Is::Scalar;
			made.value.assign(begin, begin + size);
		}
		auto const lock			 = std::lock_guard{kernel->mutex};
		kernel->arguments[index] = mv(made);
		return CL_SUCCESS;
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetKernelInfo(cl_kernel kernel, cl_kernel_info what, size_t size, void* value, size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(kernel)) {
			return CL_INVALID_KERNEL;
		}
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_KERNEL_FUNCTION_NAME: return answer.text(kernel->info.name);
		case CL_KERNEL_NUM_ARGS: return answer.value<cl_uint>(static_cast<cl_uint>(kernel->arguments.size()));
		case CL_KERNEL_REFERENCE_COUNT: return answer.value<cl_uint>(kernel->users);
		case CL_KERNEL_CONTEXT: return answer.value<cl_context>(kernel->program->context.get());
		case CL_KERNEL_PROGRAM: return answer.value<cl_program>(kernel->program.get());
		case CL_KERNEL_ATTRIBUTES: return answer.text("");
		default: return CL_INVALID_VALUE;
		}
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetKernelWorkGroupInfo(cl_kernel kernel, cl_device_id device, cl_kernel_work_group_info what,
										size_t size, void* value, size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(kernel)) {
			return CL_INVALID_KERNEL;
		}
		if (device && device != kernel->program->context->device) {
			return CL_INVALID_DEVICE;
		}
		auto const	answer = Answer{size, value, needed};
		auto const& info   = kernel->info;
		switch (what) {
		case CL_KERNEL_WORK_GROUP_SIZE:
			return answer.value<size_t>(info.workGroupSize != 0 ? info.workGroupSize
																: kernel->program->context->device->largestGroup);
		case CL_KERNEL_COMPILE_WORK_GROUP_SIZE: {
			auto const sizes = std::array<size_t, 3>{info.requiredSize[0], info.requiredSize[1], info.requiredSize[2]};
			return answer.list(std::span<size_t const>{sizes});
		}
		case CL_KERNEL_LOCAL_MEM_SIZE: {
			auto	   bytes = info.localBytes;
			auto const lock	 = std::lock_guard{kernel->mutex};
			for (auto const& argument : kernel->arguments) {
				bytes += argument.localBytes;
			}
			return answer.value<cl_ulong>(bytes);
		}
		case CL_KERNEL_PREFERRED_WORK_GROUP_SIZE_MULTIPLE:
			return answer.value<size_t>(std::max(info.preferredMultiple, cl_ulong{1}));
		case CL_KERNEL_PRIVATE_MEM_SIZE: return answer.value<cl_ulong>(info.privateBytes);
		default: return CL_INVALID_VALUE;
		}
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetKernelArgInfo(cl_kernel kernel, cl_uint index, cl_kernel_arg_info what, size_t size, void* value,
								  size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(kernel)) {
			return CL_INVALID_KERNEL;
		}
		if (index >= kernel->arguments.size()) {
			return CL_INVALID_ARG_INDEX;
		}
		auto const& info = kernel->info.arguments[index];
		if (info.addressSpace == "none") {
			return CL_KERNEL_ARG_INFO_NOT_AVAILABLE;
		}
		auto const has = [&info](std::string_view word) {
			return ("," + info.qualifiers + ",").find("," + std::string{word} + ",") != std::string::npos;
		};
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_KERNEL_ARG_ADDRESS_QUALIFIER:
			return answer.value<cl_kernel_arg_address_qualifier>(
				info.addressSpace == "global"	  ? CL_KERNEL_ARG_ADDRESS_GLOBAL
				: info.addressSpace == "constant" ? CL_KERNEL_ARG_ADDRESS_CONSTANT
				: info.addressSpace == "local"	  ? CL_KERNEL_ARG_ADDRESS_LOCAL
												  : CL_KERNEL_ARG_ADDRESS_PRIVATE);
		case CL_KERNEL_ARG_ACCESS_QUALIFIER:
			return answer.value<cl_kernel_arg_access_qualifier>(CL_KERNEL_ARG_ACCESS_NONE);
		case CL_KERNEL_ARG_TYPE_NAME: return answer.text(info.type);
		case CL_KERNEL_ARG_NAME: return answer.text(info.name);
		case CL_KERNEL_ARG_TYPE_QUALIFIER:
			return answer.value<cl_kernel_arg_type_qualifier>(
				(has("const") ? cl_kernel_arg_type_qualifier{CL_KERNEL_ARG_TYPE_CONST} : 0) |
				(has("restrict") ? cl_kernel_arg_type_qualifier{CL_KERNEL_ARG_TYPE_RESTRICT} : 0) |
				(has("volatile") ? cl_kernel_arg_type_qualifier{CL_KERNEL_ARG_TYPE_VOLATILE} : 0));
		default: return CL_INVALID_VALUE;
		}
	});
}


/////////////////////////////////////////////////////////////
/// Run them
/////////////////////////////////////////////////////////////

namespace {

/// The server would refuse it too, but only when the program does not look any more.
cl_int
checkSizes(_cl_kernel const& kernel, gpud::command::Dispatch const& sizes) {
	auto const& device	 = *kernel.program->context->device;
	auto const& required = kernel.info.requiredSize;
	auto const	isFixed	 = required[0] != 0;
	auto		items	 = cl_ulong{1};
	for (auto i = 0U; i < sizes.dimensions; ++i) {
		if (sizes.global[i] == 0) {
			return CL_INVALID_GLOBAL_WORK_SIZE;
		}
		if (!sizes.hasLocal) {
			continue;
		}
		auto const side = sizes.local[i];
		if (side == 0 || sizes.global[i] % side != 0 || (isFixed && side != required[i])) {
			return CL_INVALID_WORK_GROUP_SIZE;
		}
		if (side > device.largestSides[i]) {
			return CL_INVALID_WORK_ITEM_SIZE;
		}
		items *= side;
	}
	if (isFixed && !sizes.hasLocal) {
		return CL_INVALID_WORK_GROUP_SIZE;
	}
	auto const largest = kernel.info.workGroupSize != 0 ? kernel.info.workGroupSize : device.largestGroup;

	return items > largest ? CL_INVALID_WORK_GROUP_SIZE : CL_SUCCESS;
}

}  // namespace


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueNDRangeKernel(cl_command_queue queue, cl_kernel kernel, cl_uint dimensions,
									  size_t const* offset, size_t const* global, size_t const* local, cl_uint count,
									  cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		if (!isValid(queue)) {
			return CL_INVALID_COMMAND_QUEUE;
		}
		if (!isValid(kernel)) {
			return CL_INVALID_KERNEL;
		}
		if (kernel->program->context.get() != queue->context.get()) {
			return CL_INVALID_CONTEXT;
		}
		if (dimensions < 1 || dimensions > 3) {
			return CL_INVALID_WORK_DIMENSION;
		}
		if (!global) {
			return CL_INVALID_GLOBAL_WORK_SIZE;
		}
		auto sizes		 = gpud::command::Dispatch{};
		sizes.dimensions = dimensions;
		sizes.hasLocal	 = local != nullptr;
		for (auto i = 0U; i < dimensions; ++i) {
			sizes.offset[i] = offset ? offset[i] : 0;
			sizes.global[i] = global[i];
			sizes.local[i]	= local ? local[i] : 0;
		}
		if (auto const wrong = checkSizes(*kernel, sizes); wrong != CL_SUCCESS) {
			return wrong;
		}

		auto command	 = Command{};
		command.built	 = kernel->built;
		auto const lock	 = std::lock_guard{kernel->mutex};
		auto	   bytes = size_t{0};
		for (auto const& argument : kernel->arguments) {
			bytes += argument.value.size();
		}
		command.storage.reserve(bytes);  // Views stay where they are
		command.batched.reserve(kernel->arguments.size() + 2);
		command.buffers.reserve(kernel->arguments.size());
		auto const& name = kernel->info.name;
		command.batched.emplace_back(gpud::command::BindProgram{
			kernel->built->program,
			Solace::StringView{name.data(), static_cast<Solace::StringView::size_type>(name.size())}});
		for (auto i = cl_uint{0}; i < kernel->arguments.size(); ++i) {
			auto const& argument = kernel->arguments[i];
			switch (argument.is) {
			case _cl_kernel::Argument::Is::None: return CL_INVALID_KERNEL_ARGS;
			case _cl_kernel::Argument::Is::Buffer: {
				auto buffer = findBuffer(argument.buffer);
				if (buffer.isNone()) {
					return CL_INVALID_KERNEL_ARGS;
				}
				command.batched.emplace_back(gpud::command::SetBuffer{i, buffer->buffer, buffer->offset});
				command.buffers.push_back(mv(buffer));
				break;
			}
			case _cl_kernel::Argument::Is::Local:
				command.batched.emplace_back(gpud::command::SetLocal{i, argument.localBytes});
				break;
			case _cl_kernel::Argument::Is::Scalar: {
				auto const		  begin = command.storage.size();
				auto const* const from	= reinterpret_cast<Solace::byte const*>(argument.value.data());
				command.storage.insert(command.storage.end(), from, from + argument.value.size());
				command.batched.emplace_back(gpud::command::SetScalar{
					i, Solace::wrapMemory(command.storage.data() + begin, argument.value.size())});
				break;
			}
			}
		}
		command.batched.emplace_back(sizes);
		return enqueue(queue, CL_COMMAND_NDRANGE_KERNEL, mv(command), count, waits, event);
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueTask(cl_command_queue queue, cl_kernel kernel, cl_uint count, cl_event const* waits,
							 cl_event* event) {
	auto const one = size_t{1};
	return ninepgpu::ocl::clEnqueueNDRangeKernel(queue, kernel, 1, nullptr, &one, &one, count, waits, event);
}
