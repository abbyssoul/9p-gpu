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
 * 9p-gpud and 9p-gpu-worker: what they say to each other
 *	@file		workerProtocol.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_WORKERPROTOCOL_HPP
#define GPUD_WORKERPROTOCOL_HPP

#include <array>
#include <cstdint>
#include <type_traits>


/**
 * Messages between the daemon and the worker process of a context, over a socket that keeps their borders. Both
 * programs come from one build. It includes nothing of either.
 *
 * The daemon does not trust what it gets: the worker runs code of clients.
 */
namespace gpud::worker {

/// Descriptors that a worker starts with. 0 to 2 are /dev/null, and there are no others.
constexpr int SocketDescriptor	= 3;
constexpr int MemoryDescriptor	= 4;  //!< Shared memory for bulk data
constexpr int ProgramDescriptor = 5;  //!< The worker's own program
constexpr int DescriptorsEnd	= 6;

enum class MessageKind : std::uint16_t {
	Ready = 1,  //!< From the worker, once and first. Values: bytes of the device's memory, bytes of the largest buffer
	Done  = 2,  //!< From the worker, once for each request, with its status

	Allocate = 16,  //!< Buffer, bytes, BufferAccess. It contains zeros
	Free	 = 17,  //!< Buffer
	Write	 = 18,  //!< Buffer, offset in it, bytes, offset in the shared memory
	Read	 = 19,  //!< The same. The data is in the shared memory when it is done
};

struct Message {
	static constexpr std::uint32_t Magic   = 0x57475039;  //!< "9PGW"
	static constexpr std::uint16_t Version = 1;

	std::uint32_t				 magic{Magic};
	std::uint16_t				 version{Version};
	MessageKind					 kind{};
	std::uint64_t				 request{0};  //!< Number of what is asked or answered, or 0
	std::int32_t				 status{0};  //!< In answers: 0, or an errno
	std::uint32_t				 reserved{0};
	std::array<std::uint64_t, 5> values{};  //!< By kind. Those that are not used are 0
};

static_assert(sizeof(Message) == 64 && std::is_trivially_copyable_v<Message>);

/// Most messages that can be under way in one direction. A socket of Linux has room for more, so sending never waits.
constexpr int MaxRequests = 128;
constexpr int MaxCommands = 64;

/// The shared memory is divided into places of this size. A request uses one at most, and from its beginning.
constexpr std::uint64_t PlaceSize = 1024 * 1024;

/// What kernels may do with a buffer. The client can always read and write it.
enum class BufferAccess : std::uint64_t {
	ReadWrite = 0,
	ReadOnly  = 1,
	WriteOnly = 2,
};

}  // End of namespace gpud::worker
#endif  // GPUD_WORKERPROTOCOL_HPP
