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
#include "../sharedMemory.hpp"
#include "../workerProtocol.hpp"
#include "mockBackend.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace gpud::worker;


namespace {

/// Exit codes. Nobody sees what the worker writes, but the daemon logs these.
enum Exit : int {
	DaemonGone	 = 0,
	BadArguments = 2,
	BadMessage	 = 3,
	CanNotSend	 = 4,
};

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

std::unique_ptr<GpuBackend>
makeBackend(std::string_view name) {
	return name == "mock" ? std::make_unique<MockBackend>() : nullptr;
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

GpuBackend::Result
perform(GpuBackend& backend, Message const& request, gpud::SharedMemory const& shared) {
	auto const& values = request.values;
	switch (request.kind) {
	case MessageKind::Allocate: return backend.allocate(values[0], values[1], static_cast<BufferAccess>(values[2]));
	case MessageKind::Free: return backend.free(values[0]);
	case MessageKind::Write: return backend.write(values[0], values[1], placeOf(request, shared));
	case MessageKind::Read: return backend.read(values[0], values[1], placeOf(request, shared));
	case MessageKind::Ready:
	case MessageKind::Done:
	case MessageKind::Finished:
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
serve(std::string_view backendName, Requests& requests, Commands& commands) {
	auto const shared  = gpud::SharedMemory::open(gpud::Descriptor{MemoryDescriptor});
	auto const backend = makeBackend(backendName);
	if (!backend || !shared) {
		leave(BadArguments);
	}

	auto const info	 = backend->info();
	auto	   ready = Message{};
	ready.kind		 = MessageKind::Ready;
	ready.values[0]	 = info.memoryBytes;
	ready.values[1]	 = info.largestBuffer;
	send(ready);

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

		auto const result = perform(*backend, request, *shared);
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


/// Arguments: name of the backend, and number of the device.
int
main(int argc, char const* argv[]) {
	::prctl(PR_SET_NAME, "9p-gpu-worker");  // It would be that of the descriptor that it was started from
	// No core dumps: they would contain data of clients, and the daemon would only notice a crash once one was written
	::prctl(PR_SET_DUMPABLE, 0);
	if (argc != 3) {
		leave(BadArguments);
	}

	auto	   requests = Requests{};
	auto	   commands = Commands{};
	auto const server	= std::jthread{[&]() { serve(argv[1], requests, commands); }};
	auto const runner	= std::jthread{[&]() { runCommands(commands); }};
	control(requests);
}
