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
 * 9p-gpud: a file descriptor that is closed
 *	@file		descriptor.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_DESCRIPTOR_HPP
#define GPUD_DESCRIPTOR_HPP

#include <utility>

#include <unistd.h>


namespace gpud {

/// Owns a file descriptor.
class Descriptor final {
public:
	constexpr Descriptor() noexcept = default;
	constexpr explicit Descriptor(int fd) noexcept
		: _fd{fd} {}

	~Descriptor() {
		if (_fd >= 0) {
			::close(_fd);
		}
	}

	constexpr Descriptor(Descriptor&& other) noexcept
		: _fd{std::exchange(other._fd, -1)} {}

	Descriptor& operator= (Descriptor&& other) noexcept {
		auto moved = Descriptor{std::move(other)};
		std::swap(_fd, moved._fd);
		return *this;
	}

	constexpr int  get() const noexcept { return _fd; }
	constexpr bool isOpen() const noexcept { return _fd >= 0; }

private:
	int _fd{-1};
};

}  // End of namespace gpud
#endif  // GPUD_DESCRIPTOR_HPP
