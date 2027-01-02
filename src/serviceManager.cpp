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
#include "serviceManager.hpp"

#include <cstddef>  // offsetof
#include <cstdlib>  // getenv
#include <cstring>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>


void
gpud::notifyServiceManager(Solace::StringView message) noexcept {
	auto const* const path = std::getenv("NOTIFY_SOCKET");
	sockaddr_un		  address{};
	auto const		  size = path ? std::strlen(path) : 0;
	if (size < 2 || size >= sizeof(address.sun_path)) {
		return;
	}

	address.sun_family = AF_UNIX;
	std::memcpy(address.sun_path, path, size);
	if (path[0] == '@') {  // A name that is not in the file system
		address.sun_path[0] = '\0';
	}

	auto const fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd >= 0) {
		auto const					addressSize = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + size);
		[[maybe_unused]] auto const sent		= ::sendto(fd, message.data(), message.size(), MSG_NOSIGNAL,
														   reinterpret_cast<sockaddr const*>(&address), addressSize);
		::close(fd);
	}
}
