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
#include <cstddef>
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

/// The third argument of a worker, after its backend and device.
constexpr char Confined[]			 = "confined";  //!< It confines itself before it loads a driver
constexpr char NotConfinedArgument[] = "free";

/// Exit codes of a worker. Nobody sees what it writes, but the daemon logs these.
enum Exit : int {
	DaemonGone	 = 0,
	BadArguments = 2,
	BadMessage	 = 3,
	CanNotSend	 = 4,
	DeviceLost	 = 5,
	NoOpenCl	 = 6,
	NoDevice	 = 7,
	NotConfined	 = 8,
};

/// What an exit code means, for people.
constexpr char const*
describeExit(int code) noexcept {
	switch (code) {
	case DaemonGone: return "the daemon has closed its connection";
	case BadArguments: return "it can not work with its arguments";
	case BadMessage: return "it did not understand the daemon";
	case CanNotSend: return "it could not answer the daemon";
	case DeviceLost: return "the GPU does nothing any more for this context";
	case NoOpenCl: return "there is no libOpenCL.so.1";
	case NoDevice:
		return "there is no such device, or its driver failed. This user may need the groups 'render' and 'video'";
	case NotConfined: return "it could not confine itself with Landlock";
	default: return "unknown";
	}
}

/// Longest text about a device.
constexpr std::uint64_t MaxDeviceText = 16384;

enum class MessageKind : std::uint16_t {
	/// From the worker, once and first. Values: bytes of the device's memory, bytes of the largest buffer, and size of
	/// a
	/// text about it, which is at the beginning of the shared memory. Nothing else is there yet.
	Ready = 1,
	Done  = 2,  //!< From the worker, once for each request, with its status
	/// From the worker, once for each batch that it has accepted, with its status. Those of a queue finish in the order
	/// of their numbers. The request is that of its Submit. Values: when the driver got it, and when it began and
	/// ended, in ns of any clock, or zeros.
	Finished = 3,
	/// The same for one command of a batch with BatchHeader::Profile, before that. The last value is its index.
	Profiled = 4,

	Allocate = 16,  //!< Buffer, bytes, BufferAccess. It contains zeros
	Free	 = 17,  //!< Buffer
	Write	 = 18,  //!< Buffer, offset in it, bytes, offset in the shared memory
	Read	 = 19,  //!< The same. The data is in the shared memory when it is done
	/// Queue, number of a batch in it, bytes, and their offset in the shared memory. It is done when it was accepted.
	/// It begins once all with lower numbers are over, or were given up.
	Submit = 20,

	// Of a program. The last value says how often its source was emptied: one that is higher than before empties it
	WriteSource = 21,  //!< Program, offset in its source, bytes, offset in the shared memory
	ReadSource	= 22,  //!< The same. What is behind the end of the source is zeros
	/// Program, zero, size of a BuildRequest, and its offset in the shared memory. When it is done, a BuildReport is
	/// there. Others are answered meanwhile.
	Build		= 23,
	FreeProgram = 24,  //!< Program. Commands keep what they need of it

	// The queue 0 is there from the start
	MakeQueue = 25,  //!< Queue, and 1 if commands of a batch may overlap
	FreeQueue = 26,  //!< Queue. It has no batches
	/// Queue, and a number. Such a batch was refused and will not come: those after it are not run.
	SkipBatch = 27,
	/// Queue, and a number. From this on, batches have nothing to do with what was before. Missing ones were given up.
	ResetQueue = 28,
};

struct Message {
	static constexpr std::uint32_t Magic   = 0x57475039;  //!< "9PGW"
	static constexpr std::uint16_t Version = 5;

	std::uint32_t				 magic{Magic};
	std::uint16_t				 version{Version};
	MessageKind					 kind{};
	std::uint64_t				 request{0};  //!< Number of what is asked or answered, or 0
	std::int32_t				 status{0};  //!< In answers: 0, or an errno
	std::uint32_t				 reserved{0};
	std::array<std::uint64_t, 5> values{};  //!< By kind. Those that are not used are 0
};

static_assert(sizeof(Message) == 64 && std::is_trivially_copyable_v<Message>);

/// Most messages that can be under way to the worker. A socket of Linux has room for more, so sending never waits.
constexpr int MaxRequests = 128;
/// Most batches of a context that are not done.
constexpr int MaxBatches = 64;

/// The shared memory is divided into places of this size. A request uses one at most, and from its beginning.
constexpr std::uint64_t PlaceSize = 1024 * 1024;

/// What kernels may do with a buffer. The client can always read and write it.
enum class BufferAccess : std::uint64_t {
	ReadWrite = 0,
	ReadOnly  = 1,
	WriteOnly = 2,
};

struct KernelArgument {
	enum class Kind : std::uint32_t {
		Buffer = 1,  //!< Its number, and where the kernel's view of it begins
		Value  = 2,  //!< As many bytes as size says, at data, or if that is null the first ones of value
		Local  = 3,  //!< As many bytes of memory as value says, for each group
	};

	Kind		  kind{Kind::Value};
	std::uint32_t size{0};
	std::uint64_t value{0};
	std::uint64_t offset{0};
	void const*	  data{nullptr};
};

/// A kernel to run, with its arguments.
struct KernelRun {
	static constexpr std::size_t MaxName	  = 256;
	static constexpr std::size_t MaxArguments = 128;

	std::uint64_t							 program{0};  //!< 0 is the one that the backend brings along
	std::uint32_t							 nameSize{0};
	std::uint32_t							 argumentCount{0};
	std::uint32_t							 dimensions{1};
	std::uint32_t							 hasLocal{0};
	std::array<std::uint64_t, 3>			 offset{};
	std::array<std::uint64_t, 3>			 global{};
	std::array<std::uint64_t, 3>			 local{};
	std::array<char, MaxName>				 name{};
	std::array<KernelArgument, MaxArguments> arguments{};
};

enum class BuildFormat : std::uint32_t {
	OpenClC = 1,
	SpirV	= 2,
};

struct BuildRequest {
	static constexpr std::size_t MaxOptions = 2048;

	BuildFormat					 format{BuildFormat::OpenClC};
	std::uint32_t				 optionsSize{0};
	std::array<char, MaxOptions> options{};
};

static_assert(std::is_trivially_copyable_v<BuildRequest>);

/// What came of a build. After it come its log, the names of its kernels with spaces between them, and a description of
/// them in lines.
struct BuildReport {
	static constexpr std::size_t MaxLog		= 64 * 1024;
	static constexpr std::size_t MaxKernels = 16 * 1024;
	static constexpr std::size_t MaxDetails = 64 * 1024;

	std::uint32_t isBuilt{0};  //!< 1, or 0 if the compiler has refused the source
	std::uint32_t logSize{0};
	std::uint32_t kernelsSize{0};
	std::uint32_t detailsSize{0};
};

static_assert(sizeof(BuildReport) + BuildReport::MaxLog + BuildReport::MaxKernels + BuildReport::MaxDetails <=
			  PlaceSize);

/// Whether its counts are possible, so that it is safe to look at the rest.
constexpr bool
hasPossibleSizes(KernelRun const& run) noexcept {
	return run.nameSize > 0 && run.nameSize <= KernelRun::MaxName && run.argumentCount <= KernelRun::MaxArguments &&
		   run.dimensions >= 1 && run.dimensions <= 3 && run.hasLocal <= 1;
}

}  // End of namespace gpud::worker
#endif  // GPUD_WORKERPROTOCOL_HPP
