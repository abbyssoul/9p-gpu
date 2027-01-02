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
 * lib9pgpu-ocl: buffers, and commands that copy
 *	@file		memory.cpp
 ******************************************************************************/
#include "api.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <span>

using namespace ninepgpu;
using namespace ninepgpu::ocl;
using Solace::mv;


namespace {

using Solace::byte;
using Solace::uint64;

/// Writes of up to this size are a part of a batch, so they need no round trip.
constexpr auto LargestInBatch = size_t{512 * 1024};

/// How far parts of rows are apart, in bytes.
struct Pitches {
	size_t row;
	size_t slice;
};

/// A box of bytes in a buffer.
struct Box {
	size_t	begin{0};
	Pitches pitches{};
	size_t	span{0};  //!< From its first byte to the end of the last one
};

using Three = size_t const*;

/// @return A box without any bytes if the values do not fit together.
Box
boxOf(Three origin, Three region, size_t rowPitch, size_t slicePitch) noexcept {
	if (!origin || !region || region[0] == 0 || region[1] == 0 || region[2] == 0) {
		return {};
	}
	auto const row	 = rowPitch == 0 ? region[0] : rowPitch;
	auto const slice = slicePitch == 0 ? region[1] * row : slicePitch;
	if (row < region[0] || slice < region[1] * row || slice % row != 0) {
		return {};
	}
	return {.begin	 = origin[2] * slice + origin[1] * row + origin[0],
			.pitches = {row, slice},
			.span	 = (region[2] - 1) * slice + (region[1] - 1) * row + region[0]};
}

/// Call `f(offset in a, offset in b, bytes)` for what is in one piece in both.
template <typename F>
void
forPieces(Three region, Pitches a, Pitches b, F&& f) {
	auto bytes	= region[0];
	auto rows	= region[1];
	auto slices = region[2];
	if (a.row == bytes && b.row == bytes) {
		bytes *= rows;
		rows = 1;
		if (a.slice == bytes && b.slice == bytes) {
			bytes *= slices;
			slices = 1;
		}
	}
	for (auto z = size_t{0}; z < slices; ++z) {
		for (auto y = size_t{0}; y < rows; ++y) {
			f(z * a.slice + y * a.row, z * b.slice + y * b.row, bytes);
		}
	}
}

/// Put data into the batch. It is copied. There must be room in the storage for it, or the others would move.
void
addWrite(Command& command, _cl_mem const& to, size_t offset, void const* data, size_t size) {
	auto const* const from = static_cast<byte const*>(data);
	for (auto at = size_t{0}; at < size; at += gpud::BatchReader::MaxWrite) {
		auto const part	 = std::min(size - at, size_t{gpud::BatchReader::MaxWrite});
		auto const begin = command.storage.size();
		command.storage.insert(command.storage.end(), from + at, from + at + part);
		command.batched.emplace_back(gpud::command::Write{to.buffer, to.offset + offset + at,
														  Solace::wrapMemory(command.storage.data() + begin, part)});
	}
}

Solace::MemoryView
viewOf(void const* data, size_t size) noexcept {
	return Solace::wrapMemory(static_cast<byte const*>(data), size);
}

Solace::MutableMemoryView
spaceOf(void* data, size_t size) noexcept {
	return Solace::wrapMemory(static_cast<byte*>(data), size);
}

cl_int
checkFlags(cl_mem_flags flags, cl_mem_flags known) noexcept {
	auto const areOne = [flags](cl_mem_flags group) noexcept { return std::popcount(flags & group) <= 1; };
	return (flags & ~known) == 0 && areOne(CL_MEM_READ_WRITE | CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY) &&
				   areOne(CL_MEM_HOST_NO_ACCESS | CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_WRITE_ONLY) &&
				   areOne(CL_MEM_USE_HOST_PTR | CL_MEM_ALLOC_HOST_PTR) &&
				   areOne(CL_MEM_USE_HOST_PTR | CL_MEM_COPY_HOST_PTR)
			   ? CL_SUCCESS
			   : CL_INVALID_VALUE;
}

constexpr auto AccessFlags	= cl_mem_flags{CL_MEM_READ_WRITE | CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY};
constexpr auto HostFlags	= cl_mem_flags{CL_MEM_HOST_NO_ACCESS | CL_MEM_HOST_READ_ONLY | CL_MEM_HOST_WRITE_ONLY};
constexpr auto PointerFlags = cl_mem_flags{CL_MEM_USE_HOST_PTR | CL_MEM_ALLOC_HOST_PTR | CL_MEM_COPY_HOST_PTR};

/// Whether the program may look at it, or change it.
bool
allows(_cl_mem const& buffer, bool isWrite) noexcept {
	return (buffer.flags & (CL_MEM_HOST_NO_ACCESS | (isWrite ? CL_MEM_HOST_READ_ONLY : CL_MEM_HOST_WRITE_ONLY))) == 0;
}

}  // namespace


/////////////////////////////////////////////////////////////
/// Buffers
/////////////////////////////////////////////////////////////

cl_mem CL_API_CALL
ninepgpu::ocl::clCreateBuffer(cl_context context, cl_mem_flags flags, size_t size, void* host, cl_int* error) {
	return make<_cl_mem>(error, [&]() -> Made<_cl_mem> {
		if (!isValid(context)) {
			return CL_INVALID_CONTEXT;
		}
		if (checkFlags(flags, AccessFlags | HostFlags | PointerFlags) != CL_SUCCESS) {
			return CL_INVALID_VALUE;
		}
		if (size == 0 || size > context->device->largestBuffer) {
			return CL_INVALID_BUFFER_SIZE;
		}
		auto const hasContent = (flags & (CL_MEM_USE_HOST_PTR | CL_MEM_COPY_HOST_PTR)) != 0;
		if (hasContent != (host != nullptr)) {
			return CL_INVALID_HOST_PTR;
		}

		auto made = context->allocate(size);
		if (!made) {
			explain("no buffer of " + std::to_string(size) +
					" bytes: " + std::string{std::strerror(made.getError().value())});
			return toClError(made.getError().value());
		}
		auto buffer = Ref<_cl_mem>::adopt(
			new _cl_mem{context, nullptr, (flags & AccessFlags) == 0 ? flags | CL_MEM_READ_WRITE : flags, *made, 0,
						size, (flags & CL_MEM_USE_HOST_PTR) != 0 ? host : nullptr});
		if (hasContent) {
			if (auto const failed = context->remote->write(buffer->buffer, 0, viewOf(host, size)); failed != 0) {
				return toClError(failed);
			}
		}
		return buffer.release();
	});
}


cl_mem CL_API_CALL
ninepgpu::ocl::clCreateSubBuffer(cl_mem handle, cl_mem_flags flags, cl_buffer_create_type type, void const* info,
								 cl_int* error) {
	return make<_cl_mem>(error, [&]() -> Made<_cl_mem> {
		auto const parent = findBuffer(handle);
		if (parent.isNone() || !parent->parent.isNone()) {
			return CL_INVALID_MEM_OBJECT;
		}
		if (type != CL_BUFFER_CREATE_TYPE_REGION || !info || checkFlags(flags, AccessFlags | HostFlags) != CL_SUCCESS) {
			return CL_INVALID_VALUE;
		}
		auto const& region = *static_cast<cl_buffer_region const*>(info);
		if (region.size == 0) {
			return CL_INVALID_BUFFER_SIZE;
		}
		if (region.origin > parent->bytes || region.size > parent->bytes - region.origin) {
			return CL_INVALID_VALUE;
		}
		if (region.origin % parent->context->device->alignment != 0) {
			return CL_MISALIGNED_SUB_BUFFER_OFFSET;
		}
		// What is not said is as in the other one
		for (auto const group : {AccessFlags, HostFlags}) {
			flags |= (flags & group) == 0 ? parent->flags & group : 0;
		}
		flags |= parent->flags & PointerFlags;
		return new _cl_mem{parent->context.get(),
						   parent.get(),
						   flags,
						   parent->buffer,
						   region.origin,
						   region.size,
						   parent->host ? static_cast<std::byte*>(parent->host) + region.origin : nullptr};
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clRetainMemObject(cl_mem buffer) {
	return retain(buffer, CL_INVALID_MEM_OBJECT);
}


cl_int CL_API_CALL
ninepgpu::ocl::clReleaseMemObject(cl_mem buffer) {
	return release(buffer, CL_INVALID_MEM_OBJECT);
}


cl_int CL_API_CALL
ninepgpu::ocl::clSetMemObjectDestructorCallback(cl_mem buffer, void(CL_CALLBACK* callback)(cl_mem, void*), void* data) {
	return guarded([&]() -> cl_int {
		if (!isValid(buffer)) {
			return CL_INVALID_MEM_OBJECT;
		}
		if (!callback) {
			return CL_INVALID_VALUE;
		}
		auto const lock = std::lock_guard{buffer->mutex};
		buffer->callbacks.emplace_back(callback, data);
		return CL_SUCCESS;
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clGetMemObjectInfo(cl_mem buffer, cl_mem_info what, size_t size, void* value, size_t* needed) {
	return guarded([&]() -> cl_int {
		if (!isValid(buffer)) {
			return CL_INVALID_MEM_OBJECT;
		}
		auto const answer = Answer{size, value, needed};
		switch (what) {
		case CL_MEM_TYPE: return answer.value<cl_mem_object_type>(CL_MEM_OBJECT_BUFFER);
		case CL_MEM_FLAGS: return answer.value<cl_mem_flags>(buffer->flags);
		case CL_MEM_SIZE: return answer.value<size_t>(buffer->bytes);
		case CL_MEM_HOST_PTR: return answer.value<void*>(buffer->host);
		case CL_MEM_MAP_COUNT: {
			auto const lock = std::lock_guard{buffer->mutex};
			return answer.value<cl_uint>(static_cast<cl_uint>(buffer->mappings.size()));
		}
		case CL_MEM_REFERENCE_COUNT: return answer.value<cl_uint>(buffer->users);
		case CL_MEM_CONTEXT: return answer.value<cl_context>(buffer->context.get());
		case CL_MEM_ASSOCIATED_MEMOBJECT: return answer.value<cl_mem>(buffer->parent.get());
		case CL_MEM_OFFSET: return answer.value<size_t>(buffer->offset);
		case CL_MEM_USES_SVM_POINTER: return answer.value<cl_bool>(CL_FALSE);
		default: return CL_INVALID_VALUE;
		}
	});
}


/// There are no images, and that is not an error.
cl_int CL_API_CALL
ninepgpu::ocl::clGetSupportedImageFormats(cl_context context, cl_mem_flags, cl_mem_object_type, cl_uint,
										  cl_image_format*, cl_uint* found) {
	if (!isValid(context)) {
		return CL_INVALID_CONTEXT;
	}
	if (found) {
		*found = 0;
	}
	return CL_SUCCESS;
}


/////////////////////////////////////////////////////////////
/// Between the program and a buffer
/////////////////////////////////////////////////////////////

cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueReadBuffer(cl_command_queue queue, cl_mem handle, cl_bool isBlocking, size_t offset,
								   size_t size, void* dest, cl_uint count, cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		auto command = Command{};
		if (auto const wrong = takeBuffer(queue, handle, offset, size, command); wrong != CL_SUCCESS) {
			return wrong;
		}
		if (!dest) {
			return CL_INVALID_VALUE;
		}
		auto const& from = *command.buffers[0];
		if (!allows(from, false)) {
			return CL_INVALID_OPERATION;
		}
		command.direct = [number = from.buffer, at = from.offset + offset, dest, size](RemoteContext& remote) {
			return remote.read(number, at, spaceOf(dest, size));
		};
		return enqueue(queue, CL_COMMAND_READ_BUFFER, mv(command), count, waits, event, isBlocking != CL_FALSE);
	});
}


/// Small ones are copied, so the program does not wait for the server even if it asks to.
cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueWriteBuffer(cl_command_queue queue, cl_mem handle, cl_bool isBlocking, size_t offset,
									size_t size, void const* data, cl_uint count, cl_event const* waits,
									cl_event* event) {
	return guarded([&]() -> cl_int {
		auto command = Command{};
		if (auto const wrong = takeBuffer(queue, handle, offset, size, command); wrong != CL_SUCCESS) {
			return wrong;
		}
		if (!data) {
			return CL_INVALID_VALUE;
		}
		auto const& to = *command.buffers[0];
		if (!allows(to, true)) {
			return CL_INVALID_OPERATION;
		}
		if (size <= LargestInBatch) {
			command.storage.reserve(size);
			addWrite(command, to, offset, data, size);
			return enqueue(queue, CL_COMMAND_WRITE_BUFFER, mv(command), count, waits, event);
		}
		command.direct = [number = to.buffer, at = to.offset + offset, data, size](RemoteContext& remote) {
			return remote.write(number, at, viewOf(data, size));
		};
		return enqueue(queue, CL_COMMAND_WRITE_BUFFER, mv(command), count, waits, event, isBlocking != CL_FALSE);
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueReadBufferRect(cl_command_queue queue, cl_mem handle, cl_bool isBlocking, size_t const* origin,
									   size_t const* hostOrigin, size_t const* region, size_t rowPitch,
									   size_t slicePitch, size_t hostRowPitch, size_t hostSlicePitch, void* dest,
									   cl_uint count, cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		auto const from	   = boxOf(origin, region, rowPitch, slicePitch);
		auto const to	   = boxOf(hostOrigin, region, hostRowPitch, hostSlicePitch);
		auto	   command = Command{};
		if (auto const wrong = takeBuffer(queue, handle, from.begin, from.span, command); wrong != CL_SUCCESS) {
			return wrong;
		}
		if (!dest || to.span == 0) {
			return CL_INVALID_VALUE;
		}
		auto const& buffer = *command.buffers[0];
		if (!allows(buffer, false)) {
			return CL_INVALID_OPERATION;
		}
		// What is between the rows comes too, as a round trip for each row would take longer
		command.direct = [number = buffer.buffer, at = buffer.offset + from.begin, from, to,
						  size	= std::array{region[0], region[1], region[2]},
						  place = static_cast<std::byte*>(dest) + to.begin](RemoteContext& remote) {
			auto const ofSlice = (size[1] - 1) * from.pitches.row + size[0];
			auto	   found   = std::make_unique_for_overwrite<std::byte[]>(ofSlice);
			auto const one	   = std::array{size[0], size[1], size_t{1}};
			for (auto z = size_t{0}; z < size[2]; ++z) {
				if (auto const error = remote.read(number, at + z * from.pitches.slice, spaceOf(found.get(), ofSlice));
					error != 0) {
					return error;
				}
				forPieces(one.data(), from.pitches, to.pitches, [&](size_t a, size_t b, size_t bytes) {
					std::memcpy(place + z * to.pitches.slice + b, found.get() + a, bytes);
				});
			}
			return 0;
		};
		return enqueue(queue, CL_COMMAND_READ_BUFFER_RECT, mv(command), count, waits, event, isBlocking != CL_FALSE);
	});
}


/// What is between the rows must not change, so each goes alone, but many in a batch.
cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueWriteBufferRect(cl_command_queue queue, cl_mem handle, cl_bool isBlocking, size_t const* origin,
										size_t const* hostOrigin, size_t const* region, size_t rowPitch,
										size_t slicePitch, size_t hostRowPitch, size_t hostSlicePitch, void const* data,
										cl_uint count, cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		auto const to	   = boxOf(origin, region, rowPitch, slicePitch);
		auto const from	   = boxOf(hostOrigin, region, hostRowPitch, hostSlicePitch);
		auto	   command = Command{};
		if (auto const wrong = takeBuffer(queue, handle, to.begin, to.span, command); wrong != CL_SUCCESS) {
			return wrong;
		}
		if (!data || from.span == 0) {
			return CL_INVALID_VALUE;
		}
		auto const& buffer = *command.buffers[0];
		if (!allows(buffer, true)) {
			return CL_INVALID_OPERATION;
		}
		auto const* const begin	  = static_cast<std::byte const*>(data) + from.begin;
		auto			  largest = size_t{0};
		forPieces(region, to.pitches, from.pitches,
				  [&](size_t, size_t, size_t bytes) noexcept { largest = std::max(largest, bytes); });
		if (largest <= LargestInBatch) {
			command.storage.reserve(region[0] * region[1] * region[2]);
			forPieces(region, to.pitches, from.pitches, [&](size_t a, size_t b, size_t bytes) {
				addWrite(command, buffer, to.begin + a, begin + b, bytes);
			});
			return enqueue(queue, CL_COMMAND_WRITE_BUFFER_RECT, mv(command), count, waits, event);
		}
		command.direct = [number = buffer.buffer, at = buffer.offset + to.begin, to, from, begin,
						  size = std::array{region[0], region[1], region[2]}](RemoteContext& remote) {
			auto error = 0;
			forPieces(size.data(), to.pitches, from.pitches, [&](size_t a, size_t b, size_t bytes) {
				error = error != 0 ? error : remote.write(number, at + a, viewOf(begin + b, bytes));
			});
			return error;
		};
		return enqueue(queue, CL_COMMAND_WRITE_BUFFER_RECT, mv(command), count, waits, event, isBlocking != CL_FALSE);
	});
}


/////////////////////////////////////////////////////////////
/// Mapped buffers: copies in the memory of this computer
/////////////////////////////////////////////////////////////

void* CL_API_CALL
ninepgpu::ocl::clEnqueueMapBuffer(cl_command_queue queue, cl_mem handle, cl_bool isBlocking, cl_map_flags flags,
								  size_t offset, size_t size, cl_uint count, cl_event const* waits, cl_event* event,
								  cl_int* error) {
	auto*	   result = static_cast<void*>(nullptr);
	auto const failed = guarded([&]() -> cl_int {
		auto command = Command{};
		if (auto const wrong = takeBuffer(queue, handle, offset, size, command); wrong != CL_SUCCESS) {
			return wrong;
		}
		constexpr auto Known = cl_map_flags{CL_MAP_READ | CL_MAP_WRITE | CL_MAP_WRITE_INVALIDATE_REGION};
		auto const	   isNew = (flags & CL_MAP_WRITE_INVALIDATE_REGION) != 0;
		if ((flags & ~Known) != 0 || (isNew && flags != CL_MAP_WRITE_INVALIDATE_REGION)) {
			return CL_INVALID_VALUE;
		}
		auto& buffer = *command.buffers[0];
		if (((flags & CL_MAP_READ) != 0 && !allows(buffer, false)) ||
			((flags & ~CL_MAP_READ) != 0 && !allows(buffer, true))) {
			return CL_INVALID_OPERATION;
		}

		auto mapping = _cl_mem::Mapping{.offset = offset, .bytes = size, .isWritten = (flags & ~CL_MAP_READ) != 0};
		if (buffer.host) {
			mapping.pointer = static_cast<std::byte*>(buffer.host) + offset;
		} else {
			// Aligned for the largest type of OpenCL
			constexpr auto Alignment = size_t{128};
			mapping.memory			 = std::make_unique_for_overwrite<std::byte[]>(size + Alignment);
			auto const at			 = reinterpret_cast<std::uintptr_t>(mapping.memory.get());
			mapping.pointer			 = mapping.memory.get() + (Alignment - at % Alignment) % Alignment;
		}
		auto* const pointer = mapping.pointer;
		{
			auto const lock = std::lock_guard{buffer.mutex};
			buffer.mappings.push_back(mv(mapping));
		}
		// Also for writing alone: nobody says which bytes are left as they are
		if (isNew) {
			command.batched.emplace_back(gpud::command::Barrier{});
		} else {
			command.direct = [number = buffer.buffer, at = buffer.offset + offset, pointer,
							  size](RemoteContext& remote) { return remote.read(number, at, spaceOf(pointer, size)); };
		}
		auto const status =
			enqueue(queue, CL_COMMAND_MAP_BUFFER, mv(command), count, waits, event, isBlocking != CL_FALSE);
		if (status != CL_SUCCESS) {
			auto const lock = std::lock_guard{buffer.mutex};
			std::erase_if(buffer.mappings, [pointer](auto const& one) noexcept { return one.pointer == pointer; });
			return status;
		}
		result = pointer;
		return CL_SUCCESS;
	});
	if (error) {
		*error = failed;
	}
	return result;
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueUnmapMemObject(cl_command_queue queue, cl_mem handle, void* pointer, cl_uint count,
									   cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		auto command = Command{};
		if (auto const wrong = takeBuffer(queue, handle, 0, 1, command); wrong != CL_SUCCESS) {
			return wrong;
		}
		auto& buffer  = *command.buffers[0];
		auto  mapping = std::make_shared<_cl_mem::Mapping>();
		{
			auto const lock	 = std::lock_guard{buffer.mutex};
			auto const found = std::ranges::find(buffer.mappings, pointer, &_cl_mem::Mapping::pointer);
			if (!pointer || found == buffer.mappings.end()) {
				return CL_INVALID_VALUE;
			}
			*mapping = mv(*found);
			buffer.mappings.erase(found);
		}
		if (mapping->isWritten && mapping->bytes > LargestInBatch) {
			command.direct = [number = buffer.buffer, at = buffer.offset + mapping->offset,
							  mapping](RemoteContext& remote) {
				return remote.write(number, at, viewOf(mapping->pointer, mapping->bytes));
			};
		} else if (mapping->isWritten) {
			command.storage.reserve(mapping->bytes);
			addWrite(command, buffer, mapping->offset, mapping->pointer, mapping->bytes);
		} else {
			command.batched.emplace_back(gpud::command::Barrier{});
		}
		return enqueue(queue, CL_COMMAND_UNMAP_MEM_OBJECT, mv(command), count, waits, event);
	});
}


/////////////////////////////////////////////////////////////
/// Within the GPU
/////////////////////////////////////////////////////////////

cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueCopyBuffer(cl_command_queue queue, cl_mem from, cl_mem to, size_t fromOffset, size_t toOffset,
								   size_t size, cl_uint count, cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		auto command = Command{};
		for (auto const& [buffer, offset] : {std::pair{from, fromOffset}, std::pair{to, toOffset}}) {
			if (auto const wrong = takeBuffer(queue, buffer, offset, size, command); wrong != CL_SUCCESS) {
				return wrong;
			}
		}
		auto const& a	   = *command.buffers[0];
		auto const& b	   = *command.buffers[1];
		auto const	aBegin = a.offset + fromOffset;
		auto const	bBegin = b.offset + toOffset;
		if (a.buffer == b.buffer && aBegin < bBegin + size && bBegin < aBegin + size) {
			return CL_MEM_COPY_OVERLAP;
		}
		command.batched.emplace_back(gpud::command::Copy{a.buffer, b.buffer, aBegin, bBegin, size});
		return enqueue(queue, CL_COMMAND_COPY_BUFFER, mv(command), count, waits, event);
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueCopyBufferRect(cl_command_queue queue, cl_mem from, cl_mem to, size_t const* fromOrigin,
									   size_t const* toOrigin, size_t const* region, size_t fromRowPitch,
									   size_t fromSlicePitch, size_t toRowPitch, size_t toSlicePitch, cl_uint count,
									   cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		auto const a	   = boxOf(fromOrigin, region, fromRowPitch, fromSlicePitch);
		auto const b	   = boxOf(toOrigin, region, toRowPitch, toSlicePitch);
		auto	   command = Command{};
		for (auto const& [buffer, box] : {std::pair{from, a}, std::pair{to, b}}) {
			if (auto const wrong = takeBuffer(queue, buffer, box.begin, box.span, command); wrong != CL_SUCCESS) {
				return wrong;
			}
		}
		auto const& source = *command.buffers[0];
		auto const& dest   = *command.buffers[1];
		auto const	aBegin = source.offset + a.begin;
		auto const	bBegin = dest.offset + b.begin;
		if (source.buffer == dest.buffer) {
			// Boxes side by side are allowed, and those with other pitches must not be the same buffer
			auto hasOverlap = false;
			if (a.pitches.row != b.pitches.row || a.pitches.slice != b.pitches.slice) {
				return CL_INVALID_VALUE;
			}
			if (aBegin < bBegin + b.span && bBegin < aBegin + a.span) {
				auto const sides = [&](auto const& origin, auto const& other) noexcept {
					auto all = true;
					for (auto i = 0; i < 3; ++i) {
						all = all && origin[i] < other[i] + region[i] && other[i] < origin[i] + region[i];
					}
					return all;
				};
				hasOverlap = sides(fromOrigin, toOrigin);
			}
			if (hasOverlap) {
				return CL_MEM_COPY_OVERLAP;
			}
		}
		forPieces(region, a.pitches, b.pitches, [&](size_t atA, size_t atB, size_t bytes) {
			command.batched.emplace_back(
				gpud::command::Copy{source.buffer, dest.buffer, aBegin + atA, bBegin + atB, bytes});
		});
		return enqueue(queue, CL_COMMAND_COPY_BUFFER_RECT, mv(command), count, waits, event);
	});
}


cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueFillBuffer(cl_command_queue queue, cl_mem handle, void const* pattern, size_t patternSize,
								   size_t offset, size_t size, cl_uint count, cl_event const* waits, cl_event* event) {
	return guarded([&]() -> cl_int {
		auto command = Command{};
		if (auto const wrong = takeBuffer(queue, handle, offset, size, command); wrong != CL_SUCCESS) {
			return wrong;
		}
		constexpr auto LargestPattern  = size_t{128};
		constexpr auto LargestOfServer = size_t{16};
		if (!pattern || !std::has_single_bit(patternSize) || patternSize > LargestPattern ||
			offset % patternSize != 0 || size % patternSize != 0) {
			return CL_INVALID_VALUE;
		}
		auto const& buffer = *command.buffers[0];
		auto const* begin  = static_cast<byte const*>(pattern);
		if (patternSize <= LargestOfServer) {
			command.storage.assign(begin, begin + patternSize);
			command.batched.emplace_back(
				gpud::command::Fill{buffer.buffer, buffer.offset + offset, size,
									Solace::wrapMemory(command.storage.data(), command.storage.size())});
		} else {
			// The first one is written, and then copied: each time twice as much
			command.storage.assign(begin, begin + patternSize);
			auto const at = buffer.offset + offset;
			command.batched.emplace_back(gpud::command::Write{
				buffer.buffer, at, Solace::wrapMemory(command.storage.data(), command.storage.size())});
			for (auto done = patternSize; done < size;) {
				auto const next = std::min(done, size - done);
				command.batched.emplace_back(gpud::command::Copy{buffer.buffer, buffer.buffer, at, at + done, next});
				done += next;
			}
		}
		return enqueue(queue, CL_COMMAND_FILL_BUFFER, mv(command), count, waits, event);
	});
}


/// They are where they are needed already.
cl_int CL_API_CALL
ninepgpu::ocl::clEnqueueMigrateMemObjects(cl_command_queue queue, cl_uint number, cl_mem const* buffers,
										  cl_mem_migration_flags flags, cl_uint count, cl_event const* waits,
										  cl_event* event) {
	return guarded([&]() -> cl_int {
		if (number == 0 || !buffers ||
			(flags & ~cl_mem_migration_flags{CL_MIGRATE_MEM_OBJECT_HOST | CL_MIGRATE_MEM_OBJECT_CONTENT_UNDEFINED}) !=
				0) {
			return CL_INVALID_VALUE;
		}
		auto command = Command{};
		for (auto* const buffer : std::span{buffers, number}) {
			if (auto const wrong = takeBuffer(queue, buffer, 0, 1, command); wrong != CL_SUCCESS) {
				return wrong;
			}
		}
		command.batched.emplace_back(gpud::command::Barrier{});
		return enqueue(queue, CL_COMMAND_MIGRATE_MEM_OBJECTS, mv(command), count, waits, event);
	});
}
