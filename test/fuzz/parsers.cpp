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
 * 9p-gpud: any bytes for what reads batches and commands
 *	@file		fuzz/parsers.cpp
 *	@brief		For libFuzzer, see "make fuzz". It ends with the first input that does any harm.
 ******************************************************************************/
#include "batch.hpp"
#include "command.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <variant>


using namespace gpud;

extern "C" size_t LLVMFuzzerMutate(uint8_t* data, size_t size, size_t maxSize);

namespace {

// The worst that can happen without a sanitizer that notices it: wrong results
void
require(bool isTrue, char const* what) {
	if (!isTrue) {
		std::fprintf(stderr, "not true: %s\n", what);
		std::abort();
	}
}


bool
isWithin(Solace::MemoryView part, Solace::MemoryView whole) {
	return part.size() == 0 || (part.begin() >= whole.begin() && part.end() <= whole.end());
}


// Views of a command have to be of the batch, and sizes as the specification limits them
struct Check {
	Solace::MemoryView whole;

	void operator() (command::BindProgram const& bind) const {
		require(!bind.kernel.empty(), "a kernel has a name");
		require(isWithin(bind.kernel.view(), whole), "a name is of the batch");
	}
	void operator() (command::SetBuffer const& set) const { isArgument(set.index); }
	void operator() (command::SetLocal const& set) const { isArgument(set.index); }
	void operator() (command::SetScalar const& set) const {
		isArgument(set.index);
		require(isWithin(set.value, whole), "a value is of the batch");
		require(set.value.size() <= BatchReader::MaxScalar, "a value is not too large");
	}
	void operator() (command::Dispatch const& dispatch) const {
		require(dispatch.dimensions >= 1 && dispatch.dimensions <= 3, "there are 1 to 3 dimensions");
	}
	void operator() (command::Barrier const&) const {}
	void operator() (command::Copy const&) const {}
	void operator() (command::Fill const& fill) const {
		require(isWithin(fill.pattern, whole) && fill.pattern.size() <= 16, "a pattern is of the batch");
	}
	void operator() (command::Write const& write) const {
		require(isWithin(write.data, whole) && write.data.size() <= BatchReader::MaxWrite, "data is of the batch");
	}

	static void isArgument(Solace::uint32 index) {
		require(index < BatchReader::MaxArguments, "the index of an argument is not too large");
	}
};


void
tryBatch(Solace::MemoryView bytes) {
	auto reader = BatchReader::open(bytes);
	if (!reader) {
		require(!BatchNeeds::of(bytes), "what can not be opened needs nothing");
		return;
	}

	// There is only one way to write a batch, as all that means nothing has to be 0. So one of the same commands is the
	// same
	auto again	 = BatchBuilder{(*reader).header().number, (*reader).header().flags};
	auto count	 = Solace::uint32{0};
	auto isWhole = false;
	while (true) {
		auto const next = (*reader).next();
		if (!next) {
			break;
		}
		if ((*next).isNone()) {
			isWhole = true;
			break;
		}
		std::visit(Check{bytes}, **next);
		again.add(**next);
		++count;
		require(count <= BatchReader::MaxCommands, "the number of commands is limited");
	}

	if (isWhole) {
		auto const same = again.bytes();
		require(same.size() == bytes.size() && std::memcmp(same.dataAddress(), bytes.dataAddress(), bytes.size()) == 0,
				"all bytes of a batch were understood");
	}

	auto const needs = BatchNeeds::of(bytes);
	if (needs) {
		require(isWhole, "a batch that is not whole is never accepted");
		require((*needs).commandCount == count, "all commands are counted");
		require((*needs).dispatchCount <= count, "a kernel is a command");
	}
}


// Something to begin with, as the fuzzer would need long to find it
auto
makeExample(unsigned seed) -> BatchBuilder {
	static constexpr Solace::byte Data[16]{1, 2, 3, 4};

	auto batch = BatchBuilder{1 + seed % 3, static_cast<Solace::uint16>(seed >> 2 & 1)};
	batch.add(command::BindProgram{1, "vec_add"})
		.add(command::SetBuffer{0, 1, 128})
		.add(command::SetScalar{1, Solace::wrapMemory(Data, 4)})
		.add(command::SetLocal{2, 64})
		.add(command::Dispatch{.dimensions = 2, .hasLocal = true, .offset = {}, .global = {64, 8}, .local = {8, 1}})
		.add(command::Barrier{})
		.add(command::Copy{1, 2, 0, 64, 32})
		.add(command::Fill{1, 16, 32, Solace::wrapMemory(Data, 4)})
		.add(command::Write{2, 3, Solace::wrapMemory(Data, 5)});
	return batch;
}

}  // namespace


/// Random changes rarely leave a size right that has to fit to all others. So most get it again.
extern "C" size_t
LLVMFuzzerCustomMutator(uint8_t* data, size_t size, size_t maxSize, unsigned seed) {
	if (size < sizeof(BatchHeader) && seed % 2 == 0) {
		auto	   example = makeExample(seed >> 1);
		auto const bytes   = example.bytes();
		if (bytes.size() <= maxSize) {
			std::memcpy(data, bytes.dataAddress(), bytes.size());
			return bytes.size();
		}
	}

	auto const changed = LLVMFuzzerMutate(data, size, maxSize);
	if (changed >= sizeof(BatchHeader) && std::memcmp(data, &BatchHeader::Magic, sizeof(BatchHeader::Magic)) == 0 &&
		seed % 8 != 0) {
		auto const total = static_cast<Solace::uint32>(changed);
		std::memcpy(data + offsetof(BatchHeader, totalBytes), &total, sizeof(total));
	}
	return changed;
}


extern "C" int
LLVMFuzzerTestOneInput(uint8_t const* data, size_t size) {
	tryBatch(Solace::wrapMemory(data, size));

	auto const text = Solace::StringView{reinterpret_cast<char const*>(data), size};
	if (auto const made = parseCommand(text)) {
		require(size <= Command::MaxSize, "a long command is refused");
	}
	if (auto const made = parseQueueCommand(text)) {
		require(size <= QueueCommand::MaxSize, "a long command is refused");
	}
	if (auto const made = parseBuildCommand(text)) {
		require(isWithin((*made).options.view(), Solace::wrapMemory(data, size)), "options are of the text");
	}
	return 0;
}
