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
 * 9p-gpud and 9p-gpu-worker: memory that both use
 *	@file		sharedMemory.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_SHAREDMEMORY_HPP
#define GPUD_SHAREDMEMORY_HPP

#include "descriptor.hpp"

#include <solace/error.hpp>
#include <solace/result.hpp>
#include <solace/types.hpp>

#include <utility>


namespace gpud {

/// Memory that another process can use too, once it has the descriptor. Its pages exist only when they were used.
class SharedMemory final {
public:
	/// Make new memory. Nobody can change its size: if it was smaller suddenly, to use it would end this process.
	static auto make(Solace::uint64 bytes) -> Solace::Result<SharedMemory, Solace::Error>;

	/// Use memory that another process has made.
	static auto open(Descriptor&& file) -> Solace::Result<SharedMemory, Solace::Error>;

	~SharedMemory();

	SharedMemory(SharedMemory&& other) noexcept
		: _file{std::move(other._file)}
		, _address{std::exchange(other._address, nullptr)}
		, _size{std::exchange(other._size, 0)} {}

	SharedMemory& operator= (SharedMemory&&) = delete;

	int			   descriptor() const noexcept { return _file.get(); }
	Solace::byte*  data() const noexcept { return _address; }
	Solace::uint64 size() const noexcept { return _size; }

private:
	SharedMemory(Descriptor&& file, Solace::byte* address, Solace::uint64 size) noexcept
		: _file{std::move(file)}
		, _address{address}
		, _size{size} {}

	Descriptor	   _file;
	Solace::byte*  _address;
	Solace::uint64 _size;
};

}  // End of namespace gpud
#endif  // GPUD_SHAREDMEMORY_HPP
