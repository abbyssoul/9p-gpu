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
#include "mockBackend.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string_view>
#include <thread>
#include <vector>

using namespace Solace;
using namespace gpud::worker;


namespace {

constexpr auto GiB	  = uint64{1024 * 1024 * 1024};
constexpr auto Device = DeviceInfo{.memoryBytes = 8 * GiB, .largestBuffer = 2 * GiB};


/// What a kernel gets. Its work has one dimension.
struct MockWork {
	uint64				begin{0};
	uint64				count{0};
	std::vector<byte*>	buffers;
	std::vector<uint32> values;

	template <typename T>
	T get(size_t buffer, uint64 i) const noexcept {
		auto result = T{};
		std::memcpy(&result, buffers[buffer] + i * sizeof(T), sizeof(T));
		return result;
	}

	template <typename T>
	void set(size_t buffer, uint64 i, T value) const noexcept {
		std::memcpy(buffers[buffer] + i * sizeof(T), &value, sizeof(T));
	}

	float floatValue(size_t index) const noexcept { return std::bit_cast<float>(values[index]); }
};

void
vecAdd(MockWork const& work) {
	for (auto i = work.begin; i < work.begin + work.count; ++i) {
		work.set(2, i, work.get<float>(0, i) + work.get<float>(1, i));
	}
}

void
saxpy(MockWork const& work) {
	auto const a = work.floatValue(0);
	for (auto i = work.begin; i < work.begin + work.count; ++i) {
		work.set(1, i, a * work.get<float>(0, i) + work.get<float>(1, i));
	}
}

void
copy(MockWork const& work) {
	for (auto i = work.begin; i < work.begin + work.count; ++i) {
		work.set(1, i, work.get<uint32>(0, i));
	}
}

void
fill(MockWork const& work) {
	for (auto i = work.begin; i < work.begin + work.count; ++i) {
		work.set(0, i, work.values[0]);
	}
}

void
sleepMs(MockWork const& work) {
	std::this_thread::sleep_for(std::chrono::milliseconds{work.values[0]});
}

[[noreturn]] void
hang(MockWork const&) {
	while (true) {
		std::this_thread::sleep_for(std::chrono::hours{1});
	}
}

[[noreturn]] void
crash(MockWork const&) {
	std::abort();
}

struct MockKernel {
	std::string_view name;
	/// 'v' for a value of 4 bytes. For buffers with such elements: 'r' if it is read, 'w' if it is written, 'b' for
	/// both
	std::string_view arguments;
	void (*function)(MockWork const&);
};

constexpr auto Kernels = std::array{
	MockKernel{"vec_add", "rrw", &vecAdd}, MockKernel{"saxpy", "vrb", &saxpy},	  MockKernel{"copy", "rw", &copy},
	MockKernel{"fill", "wv", &fill},	   MockKernel{"sleep_ms", "v", &sleepMs}, MockKernel{"hang", "", &hang},
	MockKernel{"crash", "", &crash},
};

constexpr uint64 ElementSize = 4;

/// Whether a kernel can use such a buffer as it does.
constexpr bool
isAllowed(BufferAccess access, char use) noexcept {
	return access == BufferAccess::ReadWrite || (access == BufferAccess::ReadOnly && use == 'r') ||
		   (access == BufferAccess::WriteOnly && use == 'w');
}

class MockCommand final : public GpuCommand {
public:
	MockCommand(MockGpu& gpu, MockKernel const& kernel) noexcept
		: _gpu{gpu}
		, _kernel{kernel} {}

	Solace::Result<void, Error> run() override {
		auto const use = MockGpu::Use{_gpu};
		_kernel.function(work);

		return Ok();
	}

	MockWork								 work;
	std::vector<std::shared_ptr<MockBuffer>> buffers;

private:
	MockGpu&		  _gpu;
	MockKernel const& _kernel;
};

}  // anonymous namespace


MockGpu::Use::Use(MockGpu& gpu)
	: _gpu{gpu} {
	auto	   lock	  = std::unique_lock{gpu._mutex};
	auto const ticket = gpu._lastTicket++;
	gpu._isNext.wait(lock, [&]() noexcept { return gpu._served == ticket; });
}


MockGpu::Use::~Use() {
	{
		auto const lock = std::lock_guard{_gpu._mutex};
		++_gpu._served;
	}
	_gpu._isNext.notify_all();
}


DeviceInfo
MockBackend::info() {
	return Device;
}


MockBackend::Result
MockBackend::allocate(BufferId buffer, uint64 bytes, BufferAccess access) {
	auto const use = MockGpu::Use{_gpu};  // A new buffer is cleared by the GPU
	if (bytes > Device.memoryBytes - _usedBytes) {
		return makeError(GenericError::NOMEM, "mock:allocate");
	}

	// Large memory that calloc returns only exists once it is used. So tests can have more than the computer
	auto* const memory = static_cast<byte*>(std::calloc(bytes, 1));
	if (!memory) {
		return makeError(GenericError::NOMEM, "mock:allocate");
	}
	if (!_buffers.try_emplace(buffer, std::make_shared<MockBuffer>(memory, bytes, access, _usedBytes)).second) {
		return makeError(GenericError::INVAL, "mock:allocate");
	}

	return Ok();
}


MockBackend::Result
MockBackend::free(BufferId buffer) {
	if (_buffers.erase(buffer) == 0) {
		return makeError(GenericError::NOENT, "mock:free");
	}

	return Ok();
}


Solace::Result<byte*, Error>
MockBackend::find(BufferId buffer, uint64 offset, uint64 count) {
	auto const found = _buffers.find(buffer);
	if (found == _buffers.end()) {
		return makeError(GenericError::NOENT, "mock:buffer");
	}
	auto const& memory = *found->second;
	if (offset > memory.bytes || count > memory.bytes - offset) {
		return makeError(GenericError::INVAL, "mock:buffer");
	}

	return Ok(memory.memory.get() + offset);
}


MockBackend::Result
MockBackend::write(BufferId buffer, uint64 offset, MemoryView data) {
	auto const use = MockGpu::Use{_gpu};
	return find(buffer, offset, data.size()).then([&](byte* to) { std::memcpy(to, data.begin(), data.size()); });
}


MockBackend::Result
MockBackend::read(BufferId buffer, uint64 offset, MutableMemoryView dest) {
	auto const use = MockGpu::Use{_gpu};
	return find(buffer, offset, dest.size()).then([&](byte* from) {
		std::memcpy(dest.dataAddress(), from, dest.size());
	});
}


Solace::Result<std::unique_ptr<GpuCommand>, Error>
MockBackend::prepare(KernelRun const& kernel) {
	auto const name	 = std::string_view{kernel.name.data(), kernel.nameSize};
	auto const found = std::ranges::find(Kernels, name, &MockKernel::name);
	if (kernel.program != 0 || found == Kernels.end()) {
		return makeError(GenericError::NOENT, "mock:kernel");
	}

	auto const begin = kernel.offset[0];
	auto const count = kernel.global[0];
	if (kernel.dimensions != 1 || count == 0 || count > std::numeric_limits<uint64>::max() - begin ||
		(kernel.hasLocal != 0 && (kernel.local[0] == 0 || count % kernel.local[0] != 0)) ||
		kernel.argumentCount != found->arguments.size()) {
		return makeError(GenericError::INVAL, "mock:work");
	}

	auto command		= std::make_unique<MockCommand>(_gpu, *found);
	command->work.begin = begin;
	command->work.count = count;
	for (size_t i = 0; i < found->arguments.size(); ++i) {
		auto const& argument = kernel.arguments[i];
		if (found->arguments[i] == 'v') {
			if (argument.kind != KernelArgument::Kind::Value || argument.size != sizeof(uint32)) {
				return makeError(GenericError::INVAL, "mock:argument");
			}
			command->work.values.push_back(static_cast<uint32>(argument.value));
			continue;
		}

		if (argument.kind != KernelArgument::Kind::Buffer || argument.offset % ElementSize != 0) {
			return makeError(GenericError::INVAL, "mock:argument");
		}
		auto const buffer = _buffers.find(argument.value);
		if (buffer == _buffers.end()) {
			return makeError(GenericError::NOENT, "mock:argument");
		}
		// A GPU would not notice this, and do something else each time
		if (!isAllowed(buffer->second->access, found->arguments[i]) || argument.offset > buffer->second->bytes ||
			begin + count > (buffer->second->bytes - argument.offset) / ElementSize) {
			return makeError(GenericError::INVAL, "mock:argument");
		}
		command->work.buffers.push_back(buffer->second->memory.get() + argument.offset);
		command->buffers.push_back(buffer->second);
	}

	return Ok(std::unique_ptr<GpuCommand>{mv(command)});
}
