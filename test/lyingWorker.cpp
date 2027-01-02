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
#include <cstring>
#include <string_view>

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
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
		finished.values	  = {4, 5, 6, 0, 0};
		auto const isLate = fault != "early";
		if (isLate) {
			send(answer);
		}
		if (request.kind != MessageKind::Submit || fault == "never") {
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
			finished.values[4] = 1;
		} else if (fault == "backwards") {
			finished.values = {4, 6, 5, 0, 0};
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

/// Answer builds with a report that has the fault.
int
buildWith(std::string_view fault) noexcept {
	struct stat status{};
	::fstat(MemoryDescriptor, &status);
	auto* const shared = static_cast<char*>(
		::mmap(nullptr, static_cast<size_t>(status.st_size), PROT_READ | PROT_WRITE, MAP_SHARED, MemoryDescriptor, 0));
	auto request = Message{};
	while (::recv(SocketDescriptor, &request, sizeof(request), 0) > 0) {
		auto answer	   = Message{};
		answer.kind	   = MessageKind::Done;
		answer.request = request.request;
		if (request.kind == MessageKind::Build) {
			auto	   report = BuildReport{.isBuilt = 1};
			auto const text	  = std::string_view{"a\0ba\0b\n\x7F"
												 "cd",
												 10};
			if (fault == "other-flag") {
				report.isBuilt = 2;
			} else if (fault == "long-log") {
				report.logSize = BuildReport::MaxLog + 1;
			} else if (fault == "long-kernels") {
				report.kernelsSize = ~0U;
			} else if (fault == "long-details") {
				report.detailsSize = BuildReport::MaxDetails + 1;
			} else if (fault == "odd-names") {
				report.logSize	   = 3;
				report.kernelsSize = 6;
				report.detailsSize = 1;
			} else if (fault == "refuses") {
				answer.status = ENOMEM;
			} else {
				return 9;
			}
			auto* const place = shared + request.values[3];
			std::memcpy(place, &report, sizeof(report));
			std::memcpy(place + sizeof(report), text.data(), text.size());
		}
		send(answer);
	}
	return 0;
}

/// Whether the size of the shared memory can not be changed. The daemon would be ended by a signal if it used what is
/// gone.
bool
canNotResize() noexcept {
	struct stat status{};
	return ::fstat(MemoryDescriptor, &status) == 0 && ::ftruncate(MemoryDescriptor, 0) != 0 &&
		   ::ftruncate(MemoryDescriptor, status.st_size * 2) != 0 &&
		   ::fcntl(MemoryDescriptor, F_ADD_SEALS, F_SEAL_WRITE) != 0 &&
		   ::fallocate(MemoryDescriptor, 0, status.st_size, 4096) != 0;
}

/// Send a descriptor along. If the daemon took it, it could run out of them.
void
sendDescriptor(Message& message) noexcept {
	auto data			  = iovec{.iov_base = &message, .iov_len = sizeof(message)};
	auto space			  = std::array<char, CMSG_SPACE(sizeof(int))>{};
	auto header			  = msghdr{};
	header.msg_iov		  = &data;
	header.msg_iovlen	  = 1;
	header.msg_control	  = space.data();
	header.msg_controllen = space.size();
	auto* const control	  = CMSG_FIRSTHDR(&header);
	control->cmsg_level	  = SOL_SOCKET;
	control->cmsg_type	  = SCM_RIGHTS;
	control->cmsg_len	  = CMSG_LEN(sizeof(int));
	std::memcpy(CMSG_DATA(control), &SocketDescriptor, sizeof(int));
	::sendmsg(SocketDescriptor, &header, MSG_NOSIGNAL);
}

/// Whether nothing of the daemon's environment is there.
bool
isOwnEnvironment() noexcept {
	auto count = 0;
	for (auto const* const* entry = environ; *entry; ++entry) {
		auto const text = std::string_view{*entry};
		count += text.starts_with("PATH=/usr/bin") || text.starts_with("HOME=") || text.starts_with("TMPDIR=") ||
						 text.starts_with("XDG_CACHE_HOME=") || text.starts_with("POCL_CACHE_DIR=")
					 ? 1
					 : 100;
	}
	return count == 5;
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

	return count == DescriptorsEnd && isOwnEnvironment() && sigismember(&blocked, SIGTERM) == 0 &&
		   onPipe.sa_handler == SIG_DFL && ::getsid(0) == ::getpid();
}

}  // anonymous namespace


int
main(int argc, char const* argv[]) {
	auto const fault = std::string_view{argc > 1 ? argv[1] : ""};
	auto	   ready = Message{};
	ready.kind		 = MessageKind::Ready;
	ready.values	 = {1000, 100, 0, 0, 0};

	if (fault == "mock") {  // Not a fault: so a test can have honest ones beside others
		::execv(HONEST_WORKER, const_cast<char* const*>(argv));
		return 10;
	} else if (fault == "is-slow") {
		::usleep(150'000);
		argv[1] = "mock";
		::execv(HONEST_WORKER, const_cast<char* const*>(argv));
		return 10;
	} else if (fault.starts_with("text:")) {
		auto const text = fault.substr(5);
		if (::pwrite(MemoryDescriptor, text.data(), text.size(), 0) != static_cast<ssize_t>(text.size())) {
			return 8;
		}
		ready.values[2] = text == "long" ? MaxDeviceText + 1 : text.size();
		send(ready);
	} else if (fault == "says-nothing") {
	} else if (fault == "can-not-resize") {
		if (!canNotResize()) {
			return 8;
		}
		send(ready);
	} else if (fault == "sends-descriptor") {
		sendDescriptor(ready);
	} else if (fault == "done-first" || fault == "finished-first" || fault == "run-first") {
		ready.kind	 = fault == "done-first"	   ? MessageKind::Done
					   : fault == "finished-first" ? MessageKind::Finished
												   : MessageKind::Submit;
		ready.values = {};
		send(ready);
	} else if (fault == "floods") {
		while (::send(SocketDescriptor, &ready, sizeof(ready), MSG_NOSIGNAL) > 0) {}
	} else if (fault == "finishes-unasked") {
		send(ready);
		ready	   = Message{};
		ready.kind = MessageKind::Finished;
		send(ready);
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
		auto const child = ::fork();
		if (child == 0) {
			::sleep(5);
			return 0;
		}
		ready.values[0] = static_cast<std::uint64_t>(child) + 1000;  // For the test
		send(ready);
		::usleep(100'000);
		return 7;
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
	} else if (fault.starts_with("builds-")) {
		send(ready);
		return buildWith(fault.substr(7));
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
