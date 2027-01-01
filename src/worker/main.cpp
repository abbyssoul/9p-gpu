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
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>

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

/// Requests that wait for the backend. The daemon never sends more than it has room for.
class Requests final {
public:
	/// @return False if there are too many.
	bool push(Message const& message) noexcept {
		{
			auto const lock = std::lock_guard{_mutex};
			if (_count == _messages.size()) {
				return false;
			}
			_messages[(_first + _count) % _messages.size()] = message;
			++_count;
		}
		_hasSome.notify_one();
		return true;
	}

	Message pop() noexcept {
		auto lock = std::unique_lock{_mutex};
		_hasSome.wait(lock, [this]() noexcept { return _count > 0; });
		auto const message = _messages[_first];
		_first			   = (_first + 1) % _messages.size();
		--_count;
		return message;
	}

private:
	std::mutex						 _mutex;
	std::condition_variable			 _hasSome;
	std::array<Message, MaxRequests> _messages{};
	size_t							 _first{0};
	size_t							 _count{0};
};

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
	case MessageKind::Done: break;
	}

	leave(BadMessage);
}

/// Do what the daemon asks for, one after the other. This thread calls the backend, which can take for ever.
void
serve(std::string_view backendName, Requests& requests) {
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
		auto const result  = perform(*backend, request, *shared);
		auto	   answer  = Message{};
		answer.kind		   = MessageKind::Done;
		answer.request	   = request.request;
		answer.status	   = result ? 0 : result.getError().value();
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
		if (size != sizeof(message) || !requests.push(message)) {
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
	auto const server	= std::jthread{[&]() { serve(argv[1], requests); }};
	control(requests);
}
