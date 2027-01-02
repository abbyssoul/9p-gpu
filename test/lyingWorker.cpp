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
#include <cerrno>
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

/// Answer requests, each with the fault.
int
answerWith(std::string_view fault) noexcept {
	auto request = Message{};
	auto first	 = std::uint64_t{0};
	while (::recv(SocketDescriptor, &request, sizeof(request), 0) > 0) {
		auto answer	   = Message{};
		answer.kind	   = MessageKind::Done;
		answer.request = request.request;
		first		   = first ? first : request.request;
		if (fault == "never") {
			continue;
		} else if (fault == "exits") {
			return 7;
		} else if (fault == "twice") {
			send(answer);
		} else if (fault == "other-number") {
			answer.request += 1;
		} else if (fault == "huge-number") {
			answer.request = ~std::uint64_t{0};
		} else if (fault == "first-number") {
			answer.request = first;
		} else if (fault == "odd-status") {
			answer.status = EPERM;
		} else if (fault == "negative-status") {
			answer.status = -EIO;
		} else if (fault == "value") {
			answer.values[0] = 1;
		} else if (fault == "refuses") {
			answer.status = ENOMEM;
		} else if (fault == "refuses-free") {
			answer.status = request.kind == MessageKind::Free ? ENOENT : 0;
		} else if (fault == "then-exits") {
			send(answer);
			return 7;
		} else {
			return 9;
		}
		send(answer);
	}
	return 0;
}

/// Accept commands, and finish them with the fault.
int
finishWith(std::string_view fault) noexcept {
	auto request = Message{};
	auto waiting = std::uint64_t{0};
	while (::recv(SocketDescriptor, &request, sizeof(request), 0) > 0) {
		auto answer		  = Message{};
		answer.kind		  = MessageKind::Done;
		answer.request	  = request.request;
		auto finished	  = answer;
		finished.kind	  = MessageKind::Finished;
		finished.values	  = {5, 6, 0, 0, 0};
		auto const isLate = fault != "early";
		if (isLate) {
			send(answer);
		}
		if (request.kind != MessageKind::Run || fault == "never") {
			continue;
		}

		if (fault == "twice") {
			send(finished);
		} else if (fault == "second-first") {
			if (waiting == 0) {
				waiting = request.request;
				continue;
			}
		} else if (fault == "and-leaves-unread") {
			if (waiting == 0) {
				waiting = request.request;
				continue;
			}
			::recv(SocketDescriptor, &request, sizeof(request), MSG_PEEK);  // There is another one now
			auto first	  = finished;
			first.request = waiting;
			send(first);
			::usleep(50'000);
			send(finished);
			return 7;
		} else if (fault == "other-number") {
			finished.request += 1;
		} else if (fault == "odd-status") {
			finished.status = EPERM;
		} else if (fault == "value") {
			finished.values[2] = 1;
		} else if (fault == "backwards") {
			finished.values = {6, 5, 0, 0, 0};
		} else if (fault == "failure") {
			finished.status = EIO;
		} else if (fault == "then-exits") {
			send(finished);
			return 7;
		} else if (isLate) {
			return 9;
		}
		send(finished);
		if (!isLate) {
			send(answer);
		}
	}
	return 0;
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
		::prctl(PR_SET_DUMPABLE, 0);  // As the real one. To write a core dump can take longer than the test waits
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
	} else if (fault == "unasked") {
		send(ready);
		ready	   = Message{};
		ready.kind = MessageKind::Done;
		send(ready);
	} else if (fault.starts_with("answers-")) {
		send(ready);
		return answerWith(fault.substr(8));
	} else if (fault.starts_with("finishes-")) {
		send(ready);
		return finishWith(fault.substr(9));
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
