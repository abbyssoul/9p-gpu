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
#include "../confinement.hpp"
#include "../sharedMemory.hpp"
#include "../workerProtocol.hpp"
#include "mockBackend.hpp"
#include "openClBackend.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace gpud::worker;


namespace {

/// End the process at once. Nothing is cleaned up: that could wait for a GPU that hangs.
[[noreturn]] void
leave(Exit code) noexcept {
	::_exit(code);
}

void
send(Message const& message) noexcept {
	if (::send(SocketDescriptor, &message, sizeof(message), MSG_NOSIGNAL) != sizeof(message)) {
		leave(errno == EPIPE || errno == ECONNRESET ? DaemonGone : CanNotSend);
	}
}

/// It ends the process if there is no such device.
std::unique_ptr<GpuBackend>
makeBackend(std::string_view name, std::string_view deviceNumber) {
	if (name == "mock") {
		return std::make_unique<MockBackend>();
	}
	auto device				= unsigned{0};
	auto const [end, error] = std::from_chars(deviceNumber.data(), deviceNumber.data() + deviceNumber.size(), device);
	if (name != "opencl" || error != std::errc{} || end != deviceNumber.data() + deviceNumber.size()) {
		leave(BadArguments);
	}
	auto const* const cl = OpenCl::load();
	if (!cl) {
		leave(NoOpenCl);
	}
	auto backend = OpenClBackend::make(*cl, device);
	if (!backend) {
		leave(NoDevice);
	}

	return backend;
}

/// What waits for a thread, in its order. The daemon never sends more than there is room for.
template <typename T, size_t Size>
class WaitingLine final {
public:
	/// @return False if there are too many.
	bool push(T&& item) noexcept {
		{
			auto const lock = std::lock_guard{_mutex};
			if (_count == Size) {
				return false;
			}
			_items[(_first + _count) % Size] = std::move(item);
			++_count;
		}
		_hasSome.notify_one();
		return true;
	}

	T pop() noexcept {
		auto lock = std::unique_lock{_mutex};
		_hasSome.wait(lock, [this]() noexcept { return _count > 0; });
		auto item = std::move(_items[_first]);
		_first	  = (_first + 1) % Size;
		--_count;
		return item;
	}

private:
	std::mutex				_mutex;
	std::condition_variable _hasSome;
	std::array<T, Size>		_items{};
	size_t					_first{0};
	size_t					_count{0};
};

struct Command {
	std::uint64_t				number{0};
	std::unique_ptr<GpuCommand> command;
};

/// A program to build.
struct BuildJob {
	std::uint64_t			  number{0};  //!< Of the request
	std::uint64_t			  program{0};
	BuildFormat				  format{};
	std::string				  source{};
	std::string				  options{};
	Solace::MutableMemoryView report{};  //!< A whole place of the shared memory
};

using Builds   = WaitingLine<BuildJob, MaxRequests>;
using Requests = WaitingLine<Message, MaxRequests>;
using Commands = WaitingLine<Command, MaxCommands>;

/// The part of the shared memory that a request names.
Solace::MutableMemoryView
placeOf(Message const& request, gpud::SharedMemory const& shared) noexcept {
	auto const count  = request.values[2];
	auto const offset = request.values[3];
	if (count > PlaceSize || offset > shared.size() || count > shared.size() - offset) {
		leave(BadMessage);
	}

	return Solace::wrapMemory(shared.data() + offset, count);
}

/// Source of programs. The daemon knows their sizes, and so only asks for what they may have.
class Sources final {
public:
	GpuBackend::Result write(Message const& request, Solace::MemoryView data) {
		auto const offset = request.values[1];
		if (offset > MaxSize || data.size() > MaxSize - offset) {
			return Solace::makeError(Solace::GenericError::INVAL, "source");
		}
		auto& source = current(request);
		if (request.values[4] < source.emptied) {  // It was emptied after this was sent
			return Solace::Ok();
		}
		try {
			source.text.resize(std::max(source.text.size(), static_cast<size_t>(offset + data.size())));
		} catch (std::bad_alloc const&) { return Solace::makeError(Solace::GenericError::NOMEM, "source"); }
		std::memcpy(source.text.data() + offset, data.dataAddress(), data.size());

		return Solace::Ok();
	}

	void read(Message const& request, Solace::MutableMemoryView dest) {
		auto const& text   = current(request).text;
		auto const	offset = std::min(static_cast<size_t>(request.values[1]), text.size());
		auto const	count  = std::min(text.size() - offset, static_cast<size_t>(dest.size()));
		auto* const to	   = static_cast<Solace::byte*>(dest.dataAddress());
		std::memcpy(to, text.data() + offset, count);
		std::memset(to + count, 0, dest.size() - count);
	}

	std::string const& get(Message const& request) { return current(request).text; }

	void free(std::uint64_t program) { _sources.erase(program); }

private:
	static constexpr std::uint64_t MaxSize = 1ULL << 30;

	struct Source {
		std::string	  text{};
		std::uint64_t emptied{0};
	};

	Source& current(Message const& request) {
		auto& source = _sources[request.values[0]];
		if (request.values[4] > source.emptied) {
			source.text	   = {};
			source.emptied = request.values[4];
		}
		return source;
	}

	std::map<std::uint64_t, Source> _sources{};
};


GpuBackend::Result
perform(GpuBackend& backend, Sources& sources, Message const& request, gpud::SharedMemory const& shared) {
	auto const& values = request.values;
	switch (request.kind) {
	case MessageKind::Allocate: return backend.allocate(values[0], values[1], static_cast<BufferAccess>(values[2]));
	case MessageKind::Free: return backend.free(values[0]);
	case MessageKind::Write: return backend.write(values[0], values[1], placeOf(request, shared));
	case MessageKind::Read: return backend.read(values[0], values[1], placeOf(request, shared));
	case MessageKind::WriteSource: return sources.write(request, placeOf(request, shared));
	case MessageKind::ReadSource: sources.read(request, placeOf(request, shared)); return Solace::Ok();
	case MessageKind::FreeProgram:
		sources.free(values[0]);
		backend.freeProgram(values[0]);
		return Solace::Ok();
	case MessageKind::Ready:
	case MessageKind::Done:
	case MessageKind::Finished:
	case MessageKind::Build:
	case MessageKind::Run: break;  // That has an answer and a command
	}

	leave(BadMessage);
}

Solace::Result<std::unique_ptr<GpuCommand>, Solace::Error>
prepare(GpuBackend& backend, Message const& request, gpud::SharedMemory const& shared) {
	auto const place = placeOf(request, shared);
	auto	   run	 = KernelRun{};
	if (place.size() != sizeof(run)) {
		leave(BadMessage);
	}
	std::memcpy(&run, place.dataAddress(), sizeof(run));
	if (!hasPossibleSizes(run)) {
		leave(BadMessage);
	}

	return backend.prepare(run);
}

BuildJob
makeJob(Sources& sources, Message const& request, gpud::SharedMemory const& shared) {
	auto const place = placeOf(request, shared);
	auto	   build = BuildRequest{};
	if (place.size() != sizeof(build) || request.values[3] % PlaceSize != 0) {
		leave(BadMessage);
	}
	std::memcpy(&build, place.dataAddress(), sizeof(build));
	if (build.optionsSize > build.options.size()) {
		leave(BadMessage);
	}

	return {
		.number	 = request.request,
		.program = request.values[0],
		.format	 = build.format,
		.source	 = sources.get(request),
		.options = std::string{build.options.data(), build.optionsSize},
		.report	 = Solace::wrapMemory(shared.data() + request.values[3], PlaceSize),
	};
}

/// A log that is too long loses its end: what comes first is mostly the reason of the rest.
void
writeReport(Solace::MutableMemoryView dest, BuildResult const& result) noexcept {
	auto report		   = BuildReport{};
	report.isBuilt	   = result.isBuilt ? 1 : 0;
	report.logSize	   = static_cast<std::uint32_t>(std::min(result.log.size(), BuildReport::MaxLog));
	report.kernelsSize = static_cast<std::uint32_t>(std::min(result.kernels.size(), BuildReport::MaxKernels));
	auto* to		   = static_cast<Solace::byte*>(dest.dataAddress());
	std::memcpy(to, &report, sizeof(report));
	to += sizeof(report);
	std::memcpy(to, result.log.data(), report.logSize);
	std::memcpy(to + report.logSize, result.kernels.data(), report.kernelsSize);
}

/// Build programs, one after the other. That can take a minute, and so has a thread of its own.
[[noreturn]] void
buildPrograms(GpuBackend& backend, Builds& builds) {
	while (true) {
		auto const job	  = builds.pop();
		auto const result = backend.build(job.program, job.format, job.source, job.options);
		auto	   answer = Message{};
		answer.kind		  = MessageKind::Done;
		answer.request	  = job.number;
		if (result) {
			writeReport(job.report, *result);
		} else {
			answer.status = result.getError().value();
		}
		send(answer);
	}
}


std::uint64_t
nowNs() noexcept {
	auto const now = std::chrono::steady_clock::now().time_since_epoch();
	return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

/// Run commands, one after the other.
[[noreturn]] void
runCommands(Commands& commands) {
	while (true) {
		auto next		  = commands.pop();
		auto message	  = Message{};
		message.kind	  = MessageKind::Finished;
		message.request	  = next.number;
		message.values[0] = nowNs();
		auto const result = next.command->run();
		message.values[1] = nowNs();
		message.status	  = result ? 0 : result.getError().value();
		next.command.reset();  // First, as the daemon then counts its buffers as free
		send(message);
	}
}

/// Do what the daemon asks for, one after the other. This thread calls the backend, which can take for ever.
void
serve(std::string_view backendName, std::string_view device, Requests& requests, Commands& commands) {
	auto const shared = gpud::SharedMemory::open(gpud::Descriptor{MemoryDescriptor});
	if (!shared) {
		leave(BadArguments);
	}
	auto const backend	= makeBackend(backendName, device);
	auto const info		= backend->info();
	auto const textSize = std::min(info.text.size(), static_cast<size_t>(MaxDeviceText));
	std::memcpy((*shared).data(), info.text.data(), textSize);
	auto ready		= Message{};
	ready.kind		= MessageKind::Ready;
	ready.values[0] = info.memoryBytes;
	ready.values[1] = info.largestBuffer;
	ready.values[2] = textSize;
	send(ready);

	auto	   sources = Sources{};
	auto	   builds  = Builds{};
	auto const builder = std::jthread{[&]() { buildPrograms(*backend, builds); }};
	while (true) {
		auto const request = requests.pop();
		auto	   answer  = Message{};
		answer.kind		   = MessageKind::Done;
		answer.request	   = request.request;
		if (request.kind == MessageKind::Run) {
			auto prepared = prepare(*backend, request, *shared);
			answer.status = prepared ? 0 : prepared.getError().value();
			send(answer);  // Before it can finish
			if (prepared && !commands.push({request.request, prepared.moveResult()})) {
				leave(BadMessage);
			}
			continue;
		}

		if (request.kind == MessageKind::Build) {
			if (!builds.push(makeJob(sources, request, *shared))) {
				leave(BadMessage);
			}
			continue;  // The builder answers
		}

		auto const result = perform(*backend, sources, request, *shared);
		answer.status	  = result ? 0 : result.getError().value();
		send(answer);
	}
}

/// Listen to the daemon. This thread never calls the backend, so that it always notices when the daemon is gone.
[[noreturn]] void
control(Requests& requests) noexcept {
	while (true) {
		auto	   message = Message{};
		auto const size	   = ::recv(SocketDescriptor, &message, sizeof(message), 0);
		if (size < 0 && errno == EINTR) {
			continue;
		}
		if (size <= 0) {
			leave(DaemonGone);
		}
		if (size != sizeof(message) || !requests.push(std::move(message))) {
			leave(BadMessage);
		}
	}
}

}  // anonymous namespace


/// If the computer runs out of memory, a worker is to end, and not the daemon, which would end all.
void
volunteer() noexcept {
	if (auto* const file = std::fopen("/proc/self/oom_score_adj", "we")) {
		std::fputs("500", file);
		std::fclose(file);
	}
}


/// Arguments: name of the backend, number of the device, and "confined" or "free".
int
main(int argc, char const* argv[]) {
	::prctl(PR_SET_NAME, "9p-gpu-worker");  // It would be that of the descriptor that it was started from
	// No core dumps: they would contain data of clients, and the daemon would only notice a crash once one was written
	::prctl(PR_SET_DUMPABLE, 0);
	if (argc != 4) {
		leave(BadArguments);
	}
	volunteer();

	// Before there is any other thread, and before a driver is loaded
	auto const* const directory	 = std::getenv("HOME");  // NOLINT
	auto const		  isConfined = std::string_view{argv[3]} == Confined;
	if (isConfined && !(directory && gpud::confineProcess(directory))) {
		leave(NotConfined);
	}

	auto	   requests = Requests{};
	auto	   commands = Commands{};
	auto const server	= std::jthread{[&]() { serve(argv[1], argv[2], requests, commands); }};
	auto const runner	= std::jthread{[&]() { runCommands(commands); }};
	control(requests);
}
