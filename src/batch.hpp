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
 * 9p-gpud and 9p-gpu-worker: batches of commands for a queue
 *	@file		batch.hpp
 *	@brief		The format "9PGQ" of docs/filesystem-spec.md, 3.8.
 ******************************************************************************/
#pragma once
#ifndef GPUD_BATCH_HPP
#define GPUD_BATCH_HPP

#include "workerProtocol.hpp"

#include <solace/error.hpp>
#include <solace/memoryView.hpp>
#include <solace/optional.hpp>
#include <solace/result.hpp>
#include <solace/stringView.hpp>
#include <solace/types.hpp>

#include <array>
#include <bit>
#include <variant>
#include <vector>


namespace gpud {

/// What a batch begins with. Like all of it, this is little-endian.
struct BatchHeader {
	static constexpr Solace::uint32 Magic	= 0x51475039;  //!< "9PGQ"
	static constexpr Solace::uint16 Version = 1;
	static constexpr Solace::uint16 Profile = 1;  //!< A flag: report each command in "events"

	Solace::uint32 magic{Magic};
	Solace::uint16 version{Version};
	Solace::uint16 flags{0};
	Solace::uint32 commandCount{0};
	Solace::uint32 totalBytes{0};
	Solace::uint64 number{0};
};
static_assert(sizeof(BatchHeader) == 24);

enum class Opcode : Solace::uint16 {
	BindProgram = 1,
	SetBuffer	= 2,
	SetScalar	= 3,
	SetLocal	= 4,
	Dispatch	= 5,
	Barrier		= 6,
	Copy		= 7,
	Fill		= 8,
	Write		= 9,
};

/// Commands of a batch. Views are of its bytes.
namespace command {

struct BindProgram {
	Solace::uint64	   program{0};
	Solace::StringView kernel{};
};

struct SetBuffer {
	Solace::uint32 index{0};
	Solace::uint64 buffer{0};
	Solace::uint64 offset{0};
};

struct SetScalar {
	Solace::uint32	   index{0};
	Solace::MemoryView value{};
};

struct SetLocal {
	Solace::uint32 index{0};
	Solace::uint64 bytes{0};
};

struct Dispatch {
	Solace::uint32				  dimensions{1};
	bool						  hasLocal{false};
	std::array<Solace::uint64, 3> offset{};
	std::array<Solace::uint64, 3> global{};
	std::array<Solace::uint64, 3> local{};
};

struct Barrier {};

struct Copy {
	Solace::uint64 from{0};
	Solace::uint64 to{0};
	Solace::uint64 fromOffset{0};
	Solace::uint64 toOffset{0};
	Solace::uint64 bytes{0};
};

struct Fill {
	Solace::uint64	   buffer{0};
	Solace::uint64	   offset{0};
	Solace::uint64	   bytes{0};
	Solace::MemoryView pattern{};
};

struct Write {
	Solace::uint64	   buffer{0};
	Solace::uint64	   offset{0};
	Solace::MemoryView data{};
};

}  // End of namespace command

using BatchCommand = std::variant<command::BindProgram, command::SetBuffer, command::SetScalar, command::SetLocal,
								  command::Dispatch, command::Barrier, command::Copy, command::Fill, command::Write>;


/**
 * Reads a batch, one command after the other. It trusts nothing: whatever the bytes are, it only returns commands with
 * possible sizes, or an error. Whether programs and buffers exist is for others to find out.
 */
class BatchReader final {
public:
	/// Largest batch. It has to fit into a place of the shared memory, and with the head of a Twrite into 1 MiB.
	static constexpr Solace::uint32 MaxBytes	 = 1024 * 1024 - 4096;
	static constexpr Solace::uint32 MaxCommands	 = 16384;
	static constexpr Solace::uint32 MaxArguments = worker::KernelRun::MaxArguments;
	static constexpr Solace::uint32 MaxScalar	 = 4096;
	static constexpr Solace::uint32 MaxWrite	 = 65536;

	using Error = Solace::Error;
	template <typename T>
	using Result = Solace::Result<T, Error>;

	/// @return INVAL if it does not begin as a batch does, or its size is another.
	static auto open(Solace::MemoryView bytes) noexcept -> Result<BatchReader>;

	/// @return The number of a batch, also if the rest of it is wrong, or 0 if it does not begin as a batch does.
	static auto numberOf(Solace::MemoryView bytes) noexcept -> Solace::uint64;

	BatchHeader const& header() const noexcept { return _header; }

	/// @return The next command, or none after the last one.
	auto next() noexcept -> Result<Solace::Optional<BatchCommand>>;

private:
	BatchReader(BatchHeader const& header, Solace::MemoryView rest) noexcept
		: _header{header}
		, _rest{rest} {}

	BatchHeader const  _header;
	Solace::MemoryView _rest;
	Solace::uint32	   _count{0};
};


/// What a batch needs to be accepted, without looking at the GPU.
struct BatchNeeds {
	struct Part {
		Solace::uint64 buffer{0};
		Solace::uint64 end{0};  //!< So many bytes it has to have
	};

	std::vector<Part>			buffers{};  //!< Each once, by number
	std::vector<Solace::uint64> programs{};  //!< The same
	Solace::uint32				commandCount{0};
	Solace::uint32				dispatchCount{0};
	Solace::uint64				writtenBytes{0};  //!< That come with it

	/// Read all of a batch. @return Why it is none, or can not work whatever there is.
	/// @throws std::bad_alloc
	static auto of(Solace::MemoryView bytes) -> Solace::Result<BatchNeeds, Solace::Error>;
};


/**
 * Which numbers of a queue were used. Batches that are sent together can overtake each other, so some can be used
 * before others.
 */
class BatchNumbers final {
public:
	using uint64 = Solace::uint64;

	/// How far a number can be ahead of the first one that was not used.
	static constexpr uint64 MaxAhead = 16;

	/// The first one that was not used. All before it were.
	uint64 first() const noexcept { return _first; }

	/// The one after the last one that was used.
	uint64 next() const noexcept { return _first + static_cast<uint64>(std::bit_width(_ahead)); }

	/// Whether one before the last one is missing.
	bool hasGap() const noexcept { return _ahead != 0; }

	bool canUse(uint64 number) const noexcept {
		return number >= _first && number - _first <= MaxAhead && (_ahead >> (number - _first) & 1) == 0;
	}

	/// Only if it can be.
	void use(uint64 number) noexcept {
		_ahead |= uint32{1} << (number - _first);
		while ((_ahead & 1) != 0) {
			_ahead >>= 1;
			++_first;
		}
	}

	/// Take back the last one that was used. @return False if others came after it.
	bool giveBack(uint64 number) noexcept {
		if (_ahead != 0 || number + 1 != _first) {
			return false;
		}
		--_first;
		return true;
	}

	/// Give those up that are missing. @return The next one.
	uint64 closeGaps() noexcept {
		_first = next();
		_ahead = 0;
		return _first;
	}

private:
	using uint32 = Solace::uint32;

	uint64 _first{1};
	uint32 _ahead{0};  //!< A bit for each that was used, from _first on
};


/// Writes a batch: for "dispatch", and for tests. It does not check anything. @throws std::bad_alloc
class BatchBuilder final {
public:
	explicit BatchBuilder(Solace::uint64 number, Solace::uint16 flags = 0);

	BatchBuilder& add(BatchCommand const& command);

	/// All that one kernel needs.
	BatchBuilder& add(worker::KernelRun const& kernel);

	void setNumber(Solace::uint64 number) noexcept { _header.number = number; }

	/// @return The batch, with the right counts. It is valid until this is changed.
	auto bytes() noexcept -> Solace::MemoryView;

private:
	BatchHeader				  _header;
	std::vector<Solace::byte> _bytes;
};

}  // End of namespace gpud
#endif  // GPUD_BATCH_HPP
