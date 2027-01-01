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
 * 9p-gpud unit tests: a worker with a fault, which its first argument names
 *	@file		test/lyingWorker.cpp
 ******************************************************************************/
#include "workerProtocol.hpp"

#include <array>
#include <cstdlib>
#include <string_view>

#include <dirent.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace gpud::worker;


namespace {

void
send(void const* data, size_t size) noexcept {
	::send(SocketDescriptor, data, size, MSG_NOSIGNAL);
}

void
send(Message const& message) noexcept {
	send(&message, sizeof(message));
}

/// Stay until the daemon is gone.
void
stay() noexcept {
	auto message = Message{};
	while (::recv(SocketDescriptor, &message, sizeof(message), 0) > 0) {}
}

/// Whether this process has got what it should, and nothing else.
bool
isClean() noexcept {
	auto* const directory = ::opendir("/proc/self/fd");
	auto		count	  = 0;
	while (auto const* const entry = ::readdir(directory)) {
		auto const fd = std::atoi(entry->d_name);
		count += entry->d_name[0] != '.' && fd != ::dirfd(directory);
	}
	::closedir(directory);

	auto blocked = sigset_t{};
	::sigprocmask(SIG_BLOCK, nullptr, &blocked);
	struct sigaction onPipe{};
	::sigaction(SIGPIPE, nullptr, &onPipe);

	return count == DescriptorsEnd && environ[0] == nullptr && sigismember(&blocked, SIGTERM) == 0 &&
		   onPipe.sa_handler == SIG_DFL && ::getsid(0) == ::getpid();
}

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	auto const fault = std::string_view{argc > 1 ? argv[1] : ""};
	auto	   ready = Message{};
	ready.kind		 = MessageKind::Ready;
	ready.values	 = {1000, 100, 0, 0, 0};

	if (fault == "says-nothing") {
	} else if (fault == "exits") {
		return 7;
	} else if (fault == "crashes") {
		std::abort();
	} else if (fault == "closes-socket") {
		::close(SocketDescriptor);
		while (true) {
			::pause();
		}
	} else if (fault == "leaves-child") {  // That keeps the socket open
		send(ready);
		if (::fork() != 0) {
			::usleep(100'000);
			return 7;
		}
		::usleep(1'000'000);
		return 0;
	} else if (fault == "is-clean") {
		if (!isClean()) {
			return 8;
		}
		send(ready);
	} else if (fault == "other-magic") {
		ready.magic += 1;
		send(ready);
	} else if (fault == "other-version") {
		ready.version += 1;
		send(ready);
	} else if (fault == "other-kind") {
		ready.kind = static_cast<MessageKind>(99);
		send(ready);
	} else if (fault == "reserved") {
		ready.reserved = 1;
		send(ready);
	} else if (fault == "unused-value") {
		ready.values[4] = 1;
		send(ready);
	} else if (fault == "request-number") {
		ready.request = 1;
		send(ready);
	} else if (fault == "status") {
		ready.status = 5;
		send(ready);
	} else if (fault == "no-memory") {
		ready.values = {0, 0, 0, 0, 0};
		send(ready);
	} else if (fault == "buffer-too-large") {
		ready.values[1] = 1001;
		send(ready);
	} else if (fault == "short") {
		send(&ready, sizeof(ready) - 1);
	} else if (fault == "long") {
		auto const two = std::array{ready, ready};
		send(&two, sizeof(ready) + 1);
	} else if (fault == "empty") {
		send(&ready, 0);
	} else if (fault == "ready-twice") {
		send(ready);
		send(ready);
	} else if (fault == "ready-and-exits") {
		send(ready);
		return 7;
	} else {
		return 9;
	}

	stay();
	return 0;
}
