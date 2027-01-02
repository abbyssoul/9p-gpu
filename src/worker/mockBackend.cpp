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
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace Solace;
using namespace gpud::worker;


namespace {

constexpr auto GiB	  = uint64{1024 * 1024 * 1024};
auto const	   Device = DeviceInfo{.memoryBytes = 8 * GiB, .largestBuffer = 2 * GiB};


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

std::uint64_t
nowNs() noexcept {
	auto const now = std::chrono::steady_clock::now().time_since_epoch();
	return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

struct MockKernel {
	std::string_view name;
	/// 'v' for a value of 4 bytes. For buffers with such elements: 'r' if it is read, 'w' if it is written, 'b' for
	/// both
	std::string_view arguments;
	void (*function)(MockWork const&);  //!< Null for one that fails
};

constexpr auto Kernels = std::array{
	MockKernel{"vec_add", "rrw", &vecAdd}, MockKernel{"saxpy", "vrb", &saxpy},	  MockKernel{"copy", "rw", &copy},
	MockKernel{"fill", "wv", &fill},	   MockKernel{"sleep_ms", "v", &sleepMs}, MockKernel{"hang", "", &hang},
	MockKernel{"crash", "", &crash},	   MockKernel{"fail", "", nullptr},
};

constexpr uint64 ElementSize = 4;

/// Whether a kernel can use such a buffer as it does.
constexpr bool
isAllowed(BufferAccess access, char use) noexcept {
	return access == BufferAccess::ReadWrite || (access == BufferAccess::ReadOnly && use == 'r') ||
		   (access == BufferAccess::WriteOnly && use == 'w');
}

/// The same text, with spaces for comments.
std::string
withoutComments(std::string_view source) {
	auto text = std::string{source};
	for (size_t i = 0; i + 1 < text.size(); ++i) {
		if (text[i] != '/' || (text[i + 1] != '/' && text[i + 1] != '*')) {
			continue;
		}
		auto const isLine = text[i + 1] == '/';
		auto const found  = text.find(isLine ? "\n" : "*/", i + 2);
		auto const end	  = found == std::string::npos ? text.size() : found + (isLine ? 0 : 2);
		std::fill(text.begin() + static_cast<std::ptrdiff_t>(i), text.begin() + static_cast<std::ptrdiff_t>(end), ' ');
		i = end - 1;
	}

	return text;
}

constexpr bool
isInWord(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/// Takes names, and all else one by one.
std::string_view
nextToken(std::string_view& text) noexcept {
	auto const begin = std::ranges::find_if(text, [](char c) noexcept { return c > ' '; });
	auto	   end	 = std::find_if_not(begin, text.end(), isInWord);
	if (end == begin && begin != text.end()) {
		++end;
	}
	auto const token = std::string_view{begin, end};
	text			 = std::string_view{end, text.end()};

	return token;
}

/// Names after "kernel void", which have a '(' behind them.
std::vector<std::string_view>
findKernels(std::string_view text) {
	auto found	= std::vector<std::string_view>{};
	auto tokens = std::array<std::string_view, 4>{};
	do {
		std::ranges::rotate(tokens, tokens.begin() + 1);
		tokens.back() = nextToken(text);
		if ((tokens[0] == "kernel" || tokens[0] == "__kernel") && tokens[1] == "void" && tokens[3] == "(") {
			found.push_back(tokens[2]);
		}
	} while (!tokens.back().empty());

	return found;
}


/// Try what code of a client would do, if it was no kernel. @return The error of each attempt, or "possible".
std::string
tryToEscape(std::string const& file) {
	auto const describe = [](char const* what, bool isPossible) {
		auto const error = isPossible ? 0 : errno;
		return std::string{what} + ": " +
			   (error == 0		  ? "possible"
				: error == EACCES ? "EACCES"
				: error == EPERM  ? "EPERM"
								  : std::to_string(error)) +
			   '\n';
	};
	auto const canOpen = [](std::string const& path, int flags) {
		auto const fd = ::open(path.c_str(), flags | O_CLOEXEC, 0600);
		if (fd >= 0) {
			::close(fd);
		}
		return fd >= 0;
	};
	auto const canConnect = [](sockaddr const& address, socklen_t size) {
		auto const fd	  = ::socket(address.sa_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
		auto const isDone = ::connect(fd, &address, size) == 0;
		auto const error  = errno;
		::close(fd);
		errno = error;
		return isDone;
	};
	auto const parent = ::getppid();
	auto	   result = describe("read", canOpen(file, O_RDONLY));
	result += describe("write", canOpen(file + ".new", O_WRONLY | O_CREAT));
	result += describe("signal", ::kill(parent, 0) == 0);
	result += describe("memory", canOpen("/proc/" + std::to_string(parent) + "/mem", O_RDONLY));
	result += describe("environment", canOpen("/proc/" + std::to_string(parent) + "/environ", O_RDONLY));

	auto tcp			= sockaddr_in{};
	tcp.sin_family		= AF_INET;
	tcp.sin_port		= htons(9);
	tcp.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	result += describe("tcp", canConnect(reinterpret_cast<sockaddr const&>(tcp), sizeof(tcp)));

	auto const* const home = std::getenv("HOME");  // NOLINT
	result += describe("own", home && canOpen(std::string{home} + "/file", O_WRONLY | O_CREAT));
	return result;
}


class MockCommand final : public GpuCommand {
public:
	MockCommand(MockGpu& gpu, MockKernel const& kernel) noexcept
		: _gpu{gpu}
		, _kernel{kernel} {}

	Solace::Result<void, Error> start(GpuQueue&) override {
		_times.submitted = nowNs();
		auto const use	 = MockGpu::Use{_gpu};
		_times.started	 = nowNs();
		if (!_kernel.function) {
			return makeError(GenericError::IO, "mock:fail");
		}
		_kernel.function(work);
		_times.ended = nowNs();
		return Ok();
	}

	Solace::Result<GpuTimes, Error> finish() override { return Ok(GpuTimes{_times}); }

	MockWork								 work;
	std::vector<std::shared_ptr<MockBuffer>> buffers;

private:
	MockGpu&		  _gpu;
	MockKernel const& _kernel;
	GpuTimes		  _times{};
};

/// Changes a part of a buffer.
template <typename Change>
class MockTransfer final : public GpuCommand {
public:
	MockTransfer(MockGpu& gpu, Change&& change)
		: _gpu{gpu}
		, _change{mv(change)} {}

	Solace::Result<void, Error> start(GpuQueue&) override {
		_times.submitted = nowNs();
		auto const use	 = MockGpu::Use{_gpu};
		_times.started	 = nowNs();
		_change();
		_times.ended = nowNs();
		return Ok();
	}

	Solace::Result<GpuTimes, Error> finish() override { return Ok(GpuTimes{_times}); }

private:
	MockGpu& _gpu;
	Change	 _change;
	GpuTimes _times{};
};

template <typename Change>
GpuBackend::Prepared
makeTransfer(MockGpu& gpu, Change&& change) {
	return Ok(std::unique_ptr<GpuCommand>{std::make_unique<MockTransfer<Change>>(gpu, mv(change))});
}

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
	auto result = Device;
	result.text = "name: Mock GPU\nformats: opencl-c\n";

	return result;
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


Solace::Result<std::shared_ptr<byte>, Error>
MockBackend::find(BufferId buffer, uint64 offset, uint64 count) {
	auto const found = _buffers.find(buffer);
	if (found == _buffers.end()) {
		return makeError(GenericError::NOENT, "mock:buffer");
	}
	auto const& memory = *found->second;
	if (offset > memory.bytes || count > memory.bytes - offset) {
		return makeError(GenericError::INVAL, "mock:buffer");
	}

	return Ok(std::shared_ptr<byte>{found->second, memory.memory.get() + offset});
}


MockBackend::Result
MockBackend::write(BufferId buffer, uint64 offset, MemoryView data) {
	auto const use = MockGpu::Use{_gpu};
	return find(buffer, offset, data.size()).then([&](std::shared_ptr<byte> const& to) {
		std::memcpy(to.get(), data.begin(), data.size());
	});
}


MockBackend::Result
MockBackend::read(BufferId buffer, uint64 offset, MutableMemoryView dest) {
	auto const use = MockGpu::Use{_gpu};
	return find(buffer, offset, dest.size()).then([&](std::shared_ptr<byte> const& from) {
		std::memcpy(dest.dataAddress(), from.get(), dest.size());
	});
}


Solace::Result<BuildResult, Error>
MockBackend::build(ProgramId program, BuildFormat format, std::string_view source, std::string_view options) {
	auto const has = [&](std::string_view option) noexcept { return options.find(option) != std::string_view::npos; };
	if (has("-mock-hang")) {
		hang({});
	}
	if (has("-mock-sleep")) {
		std::this_thread::sleep_for(std::chrono::milliseconds{500});
	}

	auto	   result = BuildResult{.isBuilt = true};
	auto const escape = std::string_view{"-mock-escape="};
	if (auto const found = options.find(escape); found != std::string_view::npos) {
		auto const file = options.substr(found + escape.size());
		result.log		= tryToEscape(std::string{file.substr(0, file.find(' '))});
	}
	auto fail = [&](std::string const& reason) {
		result.isBuilt = false;
		result.log += "error: " + reason + '\n';
	};
	auto kernels = std::set<std::string, std::less<>>{};
	if (format != BuildFormat::OpenClC) {
		fail("the mock only takes OpenCL C");
	} else {
		auto const text = withoutComments(source);
		if (auto const error = text.find("#error"); error != std::string::npos) {
			fail(text.substr(error, std::min(text.find('\n', error), text.size()) - error));
		}
		for (auto const name : findKernels(text)) {
			auto const found = std::ranges::find(Kernels, name, &MockKernel::name);
			if (found == Kernels.end()) {
				fail("the mock has no kernel '" + std::string{name} + "'");
			} else if (kernels.emplace(name).second) {
				result.log +=
					"kernel " + std::string{name} + ": " + std::to_string(found->arguments.size()) + " arguments\n";
				result.kernels += (result.kernels.empty() ? "" : " ") + std::string{name};
				result.details += "kernel: " + std::string{name} + " 1024 1 0 0 0 0 0\n";
				for (size_t i = 0; i < found->arguments.size(); ++i) {
					auto const isValue = found->arguments[i] == 'v';
					result.details += std::string{isValue ? "argument: private" : "argument: global"} + " none none x" +
									  std::to_string(i) + (isValue ? " uint\n" : " uint*\n");
				}
			}
		}
		if (result.isBuilt && kernels.empty()) {
			fail("there is no kernel");
		}
	}

	auto const lock = std::lock_guard{_programsMutex};
	if (result.isBuilt) {
		_programs.insert_or_assign(program, mv(kernels));
	} else {
		result.kernels.clear();
		result.details.clear();
		_programs.erase(program);
	}

	return Ok(mv(result));
}


void
MockBackend::freeProgram(ProgramId program) {
	auto const lock = std::lock_guard{_programsMutex};
	_programs.erase(program);
}


MockBackend::Prepared
MockBackend::prepare(gpud::command::Copy const& copy) {
	auto from = find(copy.from, copy.fromOffset, copy.bytes);
	auto to	  = find(copy.to, copy.toOffset, copy.bytes);
	if (!from || !to) {
		return from ? to.moveError() : from.moveError();
	}

	return makeTransfer(_gpu, [source = *from, dest = *to, bytes = copy.bytes]() noexcept {
		std::memmove(dest.get(), source.get(), bytes);
	});
}


MockBackend::Prepared
MockBackend::prepare(gpud::command::Fill const& fill) {
	auto to = find(fill.buffer, fill.offset, fill.bytes);
	if (!to) {
		return to.moveError();
	}

	return makeTransfer(_gpu, [dest = *to, bytes = fill.bytes, pattern = fill.pattern]() noexcept {
		for (uint64 i = 0; i < bytes; i += pattern.size()) {
			std::memcpy(dest.get() + i, pattern.dataAddress(), pattern.size());
		}
	});
}


MockBackend::Prepared
MockBackend::prepare(gpud::command::Write const& write) {
	auto to = find(write.buffer, write.offset, write.data.size());
	if (!to) {
		return to.moveError();
	}

	return makeTransfer(
		_gpu, [dest = *to, data = write.data]() noexcept { std::memcpy(dest.get(), data.dataAddress(), data.size()); });
}


/// Nothing overlaps here anyway.
MockBackend::Prepared
MockBackend::prepareBarrier() {
	return Ok(std::unique_ptr<GpuCommand>{});
}


Solace::Result<std::unique_ptr<GpuQueue>, Error>
MockBackend::makeQueue(bool) {
	return Ok(std::make_unique<GpuQueue>());
}


MockBackend::Prepared
MockBackend::prepare(KernelRun const& kernel) {
	auto const name	   = std::string_view{kernel.name.data(), kernel.nameSize};
	auto const found   = std::ranges::find(Kernels, name, &MockKernel::name);
	auto	   isKnown = found != Kernels.end();
	if (kernel.program != 0) {
		auto const lock	   = std::lock_guard{_programsMutex};
		auto const program = _programs.find(kernel.program);
		isKnown			   = isKnown && program != _programs.end() && program->second.contains(name);
	}
	if (!isKnown) {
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
			command->work.values.push_back(static_cast<uint32>(argument.value));  // Its first bytes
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
