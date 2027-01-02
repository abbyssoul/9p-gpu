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
 * 9p-gpud unit tests: the format of batches
 *	@file		test/test_batch.cpp
 ******************************************************************************/
#include "batch.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace Solace;
using namespace gpud;


namespace {

using Bytes = std::vector<byte>;

MemoryView
viewOf(Bytes const& bytes) {
	return wrapMemory(bytes.data(), bytes.size());
}

Bytes
copyOf(MemoryView bytes) {
	return {bytes.begin(), bytes.end()};
}

/// Reads all of it. @return Number of its commands, or -1 if it is not valid.
int
readAll(MemoryView bytes) {
	auto reader = BatchReader::open(bytes);
	if (!reader) {
		return -1;
	}
	for (auto count = 0;; ++count) {
		auto const command = (*reader).next();
		if (!command) {
			return -1;
		}
		if (!*command) {
			return count;
		}
	}
}

constexpr byte Data[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

/// One of each command.
Bytes
makeExample() {
	auto const data	   = wrapMemory(Data);
	auto	   builder = BatchBuilder{7, BatchHeader::Profile};
	builder.add(command::BindProgram{3, "scale"})
		.add(command::SetBuffer{0, 1, 256})
		.add(command::SetScalar{1, data.slice(0, 12)})
		.add(command::SetLocal{2, 64})
		.add(command::Dispatch{2, true, {1, 2, 0}, {8, 4, 0}, {2, 2, 0}})
		.add(command::Barrier{})
		.add(command::Copy{1, 2, 0, 16, 32})
		.add(command::Fill{2, 8, 24, data.slice(0, 8)})
		.add(command::Write{1, 5, data.slice(0, 3)});

	return copyOf(builder.bytes());
}

template <typename T>
void
put(Bytes& bytes, size_t offset, T value) {
	std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

/// One command, and what is wrong with it.
Bytes
makeOne(BatchCommand const& command) {
	return copyOf(BatchBuilder{1}.add(command).bytes());
}

}  // anonymous namespace


/// Clients make batches themselves, so the bytes are what counts, and not only that both sides here agree.
TEST(TestBatch, hasTheFormatOfTheSpecification) {
	auto const expected = Bytes{
		'9', 'P', 'G', 'Q', 1,	0, 0, 0, 2, 0, 0, 0, 88, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0,  // Header
		1,	 0,	  0,   0,	32, 0, 0, 0, 9, 0, 0, 0, 0,	 0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 0,
		'n', 'a', 'm', 'e', 0,	0, 0, 0, 9, 0, 0, 0, 32, 0, 0, 0,  // OP_WRITE_BUF without its data: that is below
		2,	 0,	  0,   0,	0,	0, 0, 0, 8, 0, 0, 0, 0,	 0, 0, 0,
	};
	auto bytes = expected;
	for (auto const value : {3, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 0, 0, 0, 0, 0}) {
		bytes.push_back(static_cast<byte>(value));
	}
	put(bytes, 12, static_cast<uint32>(bytes.size()));
	put(bytes, 60, uint32{40});

	auto builder = BatchBuilder{5};
	builder.add(command::BindProgram{9, "name"}).add(command::Write{2, 8, wrapMemory(Data).slice(0, 3)});
	EXPECT_EQ(bytes, copyOf(builder.bytes()));
	EXPECT_EQ(2, readAll(viewOf(bytes)));
}


TEST(TestBatch, readsWhatWasWritten) {
	auto const bytes  = makeExample();
	auto	   reader = BatchReader::open(viewOf(bytes));
	ASSERT_TRUE(reader);
	EXPECT_EQ(7U, (*reader).header().number);
	EXPECT_EQ(BatchHeader::Profile, (*reader).header().flags);

	auto commands = std::vector<BatchCommand>{};
	while (true) {
		auto const next = (*reader).next();
		ASSERT_TRUE(next);
		if (!*next) {
			break;
		}
		commands.push_back(**next);
	}
	ASSERT_EQ(9U, commands.size());

	auto const& bind = std::get<command::BindProgram>(commands[0]);
	EXPECT_EQ(3U, bind.program);
	EXPECT_TRUE(bind.kernel.equals("scale"));
	auto const& buffer = std::get<command::SetBuffer>(commands[1]);
	EXPECT_EQ((std::array<uint64, 3>{0, 1, 256}), (std::array<uint64, 3>{buffer.index, buffer.buffer, buffer.offset}));
	auto const& scalar = std::get<command::SetScalar>(commands[2]);
	EXPECT_EQ(1U, scalar.index);
	EXPECT_EQ(copyOf(wrapMemory(Data).slice(0, 12)), copyOf(scalar.value));
	EXPECT_EQ(64U, std::get<command::SetLocal>(commands[3]).bytes);
	auto const& dispatch = std::get<command::Dispatch>(commands[4]);
	EXPECT_EQ(2U, dispatch.dimensions);
	EXPECT_TRUE(dispatch.hasLocal);
	EXPECT_EQ((std::array<uint64, 3>{1, 2, 0}), dispatch.offset);
	EXPECT_EQ((std::array<uint64, 3>{8, 4, 0}), dispatch.global);
	EXPECT_EQ((std::array<uint64, 3>{2, 2, 0}), dispatch.local);
	EXPECT_TRUE(std::holds_alternative<command::Barrier>(commands[5]));
	auto const& copy = std::get<command::Copy>(commands[6]);
	EXPECT_EQ((std::array<uint64, 5>{1, 2, 0, 16, 32}),
			  (std::array<uint64, 5>{copy.from, copy.to, copy.fromOffset, copy.toOffset, copy.bytes}));
	auto const& fill = std::get<command::Fill>(commands[7]);
	EXPECT_EQ((std::array<uint64, 3>{2, 8, 24}), (std::array<uint64, 3>{fill.buffer, fill.offset, fill.bytes}));
	EXPECT_EQ(copyOf(wrapMemory(Data).slice(0, 8)), copyOf(fill.pattern));
	auto const& write = std::get<command::Write>(commands[8]);
	EXPECT_EQ(5U, write.offset);
	EXPECT_EQ(copyOf(wrapMemory(Data).slice(0, 3)), copyOf(write.data));
}


TEST(TestBatch, refusesOtherHeaders) {
	auto const good = makeExample();
	ASSERT_EQ(9, readAll(viewOf(good)));
	struct Case {
		char const* name;
		size_t		offset;
		byte		value;
		bool		hasNumber;
	};
	constexpr Case Cases[] = {
		{"magic", 0, '8', false},		{"version", 4, 2, false},	 {"flags", 6, 2, true},
		{"more flags", 7, 1, true},		{"no commands", 8, 0, true}, {"fewer commands", 8, 8, true},
		{"more commands", 8, 10, true}, {"too many", 10, 1, true},	 {"size", 12, 1, true},
		{"number", 16, 0, false},
	};
	for (auto const& [name, offset, value, hasNumber] : Cases) {
		auto bad	= good;
		bad[offset] = value;
		EXPECT_EQ(-1, readAll(viewOf(bad))) << name;
		EXPECT_EQ(hasNumber ? 7U : 0U, BatchReader::numberOf(viewOf(bad))) << name;
	}
	for (size_t size = 0; size < good.size(); ++size) {
		EXPECT_EQ(-1, readAll(viewOf(good).slice(0, size))) << size;
		auto cut = Bytes{good.begin(), good.begin() + static_cast<std::ptrdiff_t>(size)};
		if (size >= 24) {
			put(cut, 12, static_cast<uint32>(size));
			EXPECT_EQ(-1, readAll(viewOf(cut))) << size << ": a part that says so";
		}
	}
	auto longer = good;
	longer.resize(longer.size() + 8);
	put(longer, 12, static_cast<uint32>(longer.size()));
	EXPECT_EQ(-1, readAll(viewOf(longer)));
}


/// All of a command that has to be 0, or is a size, is changed to something else.
TEST(TestBatch, refusesOtherCommands) {
	constexpr size_t Record	 = 24;
	constexpr size_t Payload = Record + 8;
	auto const		 data	 = wrapMemory(Data);
	struct Case {
		char const*	 name;
		BatchCommand command;
		size_t		 offset;
		uint64		 value;
		size_t		 size;
	};
	auto const bind		= command::BindProgram{1, "abc"};
	auto const buffer	= command::SetBuffer{1, 2, 3};
	auto const scalar	= command::SetScalar{1, data.slice(0, 5)};
	auto const local	= command::SetLocal{1, 2};
	auto const dispatch = command::Dispatch{1, false, {}, {4, 0, 0}, {}};
	auto const copy		= command::Copy{1, 2, 3, 4, 5};
	auto const fill		= command::Fill{1, 8, 16, data.slice(0, 4)};
	auto const write	= command::Write{1, 2, data.slice(0, 5)};
	auto const cases	= std::vector<Case>{
		{"opcode 0", bind, Record, 0, 2},
		{"opcode 10", bind, Record, 10, 2},
		{"flags", bind, Record + 2, 1, 2},
		{"size 0", bind, Record + 4, 0, 4},
		{"odd size", bind, Record + 4, 30, 4},
		{"huge size", bind, Record + 4, ~0U - 7, 4},
		{"no name", bind, Payload + 8, 0, 4},
		{"shorter name", bind, Payload + 8, 2, 4},
		{"longer name", bind, Payload + 8, 9, 4},
		{"zero in the name", bind, Payload + 8, 4, 4},
		{"reserved of bind", bind, Payload + 12, 1, 4},
		{"padding of bind", bind, Payload + 21, 1, 1},
		{"index of a buffer", buffer, Payload, 128, 4},
		{"reserved of a buffer", buffer, Payload + 4, 1, 4},
		{"index of a value", scalar, Payload, ~0U, 4},
		{"no value", scalar, Payload + 4, 0, 4},
		{"longer value", scalar, Payload + 4, 9, 4},
		{"huge value", scalar, Payload + 4, ~0U, 4},
		{"padding of a value", scalar, Payload + 15, 1, 1},
		{"index of local", local, Payload, 128, 4},
		{"reserved of local", local, Payload + 4, 1, 4},
		{"no local bytes", local, Payload + 8, 0, 8},
		{"no dimensions", dispatch, Payload, 0, 4},
		{"four dimensions", dispatch, Payload, 4, 4},
		{"a dimension without a size", dispatch, Payload, 2, 4},
		{"has local 2", dispatch, Payload + 4, 2, 4},
		{"no local size", dispatch, Payload + 4, 1, 4},
		{"unused offset", dispatch, Payload + 16, 1, 8},
		{"no work", dispatch, Payload + 32, 0, 8},
		{"unused size", dispatch, Payload + 40, 1, 8},
		{"a local size that is not wanted", dispatch, Payload + 56, 1, 8},
		{"unused local size", dispatch, Payload + 72, 1, 8},
		{"copy of nothing", copy, Payload + 32, 0, 8},
		{"fill of nothing", fill, Payload + 16, 0, 8},
		{"no pattern", fill, Payload + 24, 0, 4},
		{"odd pattern", fill, Payload + 24, 3, 4},
		{"long pattern", fill, Payload + 24, 32, 4},
		{"offset of fill", fill, Payload + 8, 2, 8},
		{"size of fill", fill, Payload + 16, 6, 8},
		{"reserved of fill", fill, Payload + 28, 1, 4},
		{"rest of a pattern", fill, Payload + 36, 1, 1},
		{"write of nothing", write, Payload + 16, 0, 4},
		{"longer write", write, Payload + 16, 9, 4},
		{"reserved of write", write, Payload + 20, 1, 4},
		{"padding of write", write, Payload + 30, 1, 1},
	};
	for (auto const& [name, command, offset, value, size] : cases) {
		auto bytes = makeOne(command);
		ASSERT_EQ(1, readAll(viewOf(bytes))) << name;
		ASSERT_LE(offset + size, bytes.size()) << name;
		std::memcpy(bytes.data() + offset, &value, size);
		EXPECT_EQ(-1, readAll(viewOf(bytes))) << name;
	}

	auto const large = Bytes(BatchReader::MaxWrite + 1);
	EXPECT_EQ(1, readAll(viewOf(makeOne(command::Write{1, 0, viewOf(large).slice(0, BatchReader::MaxWrite)}))));
	EXPECT_EQ(-1, readAll(viewOf(makeOne(command::Write{1, 0, viewOf(large)}))));
	EXPECT_EQ(1, readAll(viewOf(makeOne(command::SetScalar{127, viewOf(large).slice(0, BatchReader::MaxScalar)}))));
	EXPECT_EQ(-1, readAll(viewOf(makeOne(command::SetScalar{1, viewOf(large).slice(0, BatchReader::MaxScalar + 1)}))));
}


TEST(TestBatch, hasLimits) {
	auto most = BatchBuilder{1};
	for (uint32 i = 0; i < BatchReader::MaxCommands; ++i) {
		most.add(command::Barrier{});
	}
	EXPECT_EQ(int{BatchReader::MaxCommands}, readAll(most.bytes()));
	EXPECT_EQ(-1, readAll(most.add(command::Barrier{}).bytes()));

	auto const data	 = Bytes(BatchReader::MaxWrite);
	auto	   large = BatchBuilder{1};
	while (large.bytes().size() + 40 + data.size() <= BatchReader::MaxBytes) {
		large.add(command::Write{1, 0, viewOf(data)});
	}
	EXPECT_LT(0, readAll(large.bytes()));
	EXPECT_EQ(-1, readAll(large.add(command::Write{1, 0, viewOf(data)}).bytes()));
}


TEST(TestBatch, knowsWhatIsNeeded) {
	auto const data	 = wrapMemory(Data);
	auto	   batch = BatchBuilder{1};
	batch.add(command::BindProgram{2, "a"})
		.add(command::SetBuffer{0, 5, 100})
		.add(command::Dispatch{1, false, {}, {1}, {}});
	batch.add(command::BindProgram{1, "b"}).add(command::Dispatch{1, false, {}, {1}, {}});
	batch.add(command::BindProgram{2, "c"}).add(command::Copy{5, 3, 0, 8, 200}).add(command::Write{3, 9, data});
	auto const needs = BatchNeeds::of(batch.bytes());
	ASSERT_TRUE(needs);
	EXPECT_EQ((std::vector<uint64>{1, 2}), (*needs).programs);
	EXPECT_EQ(8U, (*needs).commandCount);
	EXPECT_EQ(2U, (*needs).dispatchCount);
	auto parts = std::vector<std::pair<uint64, uint64>>{};
	for (auto const& part : (*needs).buffers) {
		parts.emplace_back(part.buffer, part.end);
	}
	EXPECT_EQ((std::vector<std::pair<uint64, uint64>>{{3, 208}, {5, 200}}), parts);

	// More than what is looked at for repetitions
	auto many = BatchBuilder{1};
	for (uint64 i = 0; i < 100; ++i) {
		many.add(command::Copy{i % 20, 100, 0, i, 1});
	}
	auto const all = BatchNeeds::of(many.bytes());
	ASSERT_TRUE(all);
	ASSERT_EQ(21U, (*all).buffers.size());
	EXPECT_EQ(100U, (*all).buffers.back().end);
}


TEST(TestBatch, refusesWhatCanNotWork) {
	constexpr auto Max	  = std::numeric_limits<uint64>::max();
	auto const	   isGood = [](BatchCommand const& command) { return BatchNeeds::of(viewOf(makeOne(command))).isOk(); };
	EXPECT_FALSE(isGood(command::Dispatch{1, false, {}, {1}, {}})) << "No program";
	EXPECT_TRUE(isGood(command::Copy{1, 1, 0, 16, 16}));
	EXPECT_TRUE(isGood(command::Copy{1, 1, 16, 0, 16}));
	EXPECT_FALSE(isGood(command::Copy{1, 1, 0, 15, 16}));
	EXPECT_FALSE(isGood(command::Copy{1, 1, 15, 0, 16}));
	EXPECT_FALSE(isGood(command::Copy{1, 1, 3, 3, 1}));
	EXPECT_FALSE(isGood(command::Copy{1, 2, Max, 0, 1}));
	EXPECT_FALSE(isGood(command::Copy{1, 2, 0, 1, Max}));
	EXPECT_FALSE(isGood(command::Fill{1, Max - 3, 4, wrapMemory(Data).slice(0, 4)}));
	EXPECT_FALSE(isGood(command::SetBuffer{1, 1, Max}));
}


/// Random changes of good batches, as a fuzzer makes them. Sanitizers see what is read past the end.
TEST(TestBatch, takesAnyBytes) {
	auto const good	  = makeExample();
	auto	   random = std::minstd_rand{1};
	auto	   valid  = 0;
	for (auto i = 0; i < 300'000; ++i) {
		auto bytes = good;
		for (auto changes = random() % 4; changes > 0; --changes) {
			auto const at	 = random() % bytes.size();
			auto const value = random();
			if (value % 3 == 0) {
				bytes[at] = static_cast<byte>(value >> 8);
			} else if (value % 3 == 1) {
				bytes[at] ^= static_cast<byte>(1U << (value >> 8) % 8);
			} else {
				put(bytes, at / 8 * 8, value % 2 ? ~uint64{0} : uint64{0});
			}
		}
		if (random() % 4 == 0) {
			bytes.resize(random() % (bytes.size() + 1));
		}
		auto const exact = Bytes{bytes};  // Nothing is behind it
		valid += BatchNeeds::of(viewOf(exact)).isOk();
		BatchReader::numberOf(viewOf(exact));
	}
	EXPECT_LT(50'000, valid);
	EXPECT_GT(290'000, valid);
}


TEST(TestBatchNumbers, countsInOrder) {
	auto numbers = BatchNumbers{};
	EXPECT_EQ(1U, numbers.next());
	EXPECT_FALSE(numbers.canUse(0));
	for (uint64 i = 1; i < 100; ++i) {
		ASSERT_TRUE(numbers.canUse(i));
		ASSERT_TRUE(numbers.canUse(i + 16));
		ASSERT_FALSE(numbers.canUse(i + 17));
		numbers.use(i);
		ASSERT_FALSE(numbers.canUse(i));
		ASSERT_FALSE(numbers.hasGap());
		ASSERT_EQ(i + 1, numbers.next());
	}
	EXPECT_TRUE(numbers.giveBack(99));
	EXPECT_EQ(99U, numbers.next());
	EXPECT_FALSE(numbers.giveBack(97));
}


TEST(TestBatchNumbers, takesThemInAnyOrder) {
	auto random = std::minstd_rand{1};
	for (auto round = 0; round < 200; ++round) {
		auto numbers = BatchNumbers{};
		auto used	 = std::set<uint64>{};
		while (used.size() < 200) {
			auto first = uint64{1};
			while (used.contains(first)) {
				++first;
			}
			auto const number = first - std::min(first, uint64{3}) + random() % 24;
			auto const isNew  = number >= first && number <= first + 16 && !used.contains(number);
			ASSERT_EQ(isNew, numbers.canUse(number)) << first << ' ' << number;
			if (isNew) {
				numbers.use(number);
				used.insert(number);
			}
			auto const last = used.empty() ? 0 : *used.rbegin();
			ASSERT_EQ(last + 1, numbers.next());
			ASSERT_EQ(last > used.size(), numbers.hasGap());
			if (last > used.size()) {
				ASSERT_FALSE(numbers.giveBack(last));
			}
		}
		auto const next = numbers.next();
		EXPECT_EQ(next, numbers.closeGaps());
		EXPECT_EQ(next, numbers.first());
		EXPECT_FALSE(numbers.hasGap());
	}
}
