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
#include "../workerProtocol.hpp"
#include "mockBackend.hpp"

#include <cerrno>
#include <memory>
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

/// What the daemon asks for. This thread calls the backend, which can take for ever.
void
serve(std::string_view backendName) {
	auto const backend = makeBackend(backendName);
	if (!backend) {
		leave(BadArguments);
	}

	auto const info	 = backend->info();
	auto	   ready = Message{};
	ready.kind		 = MessageKind::Ready;
	ready.values[0]	 = info.memoryBytes;
	ready.values[1]	 = info.largestBuffer;
	send(ready);

	while (true) {  // There are no requests yet
		::pause();
	}
}

/// Listen to the daemon. This thread never calls the backend, so that it always notices when the daemon is gone.
[[noreturn]] void
control() noexcept {
	while (true) {
		auto	   message = Message{};
		auto const size	   = ::recv(SocketDescriptor, &message, sizeof(message), 0);
		if (size < 0 && errno == EINTR) {
			continue;
		}
		leave(size <= 0 ? DaemonGone : BadMessage);
	}
}

}  // anonymous namespace


/// Arguments: name of the backend, and number of the device.
int
main(int argc, char const* argv[]) {
	::prctl(PR_SET_NAME, "9p-gpu-worker");  // It would be that of the descriptor that it was started from
	if (argc != 3) {
		leave(BadArguments);
	}

	auto const server = std::jthread{serve, std::string_view{argv[1]}};
	control();
}
