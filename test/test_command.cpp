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
 * 9p-gpud unit tests: commands of "ctl", for a context and for its queue
 *	@file		test/test_command.cpp
 ******************************************************************************/
#include "command.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Solace;
using namespace gpud;


namespace {

using Kind = Command::Kind;

/// It is parsed from memory of its size, so that AddressSanitizer notices who reads on.
std::optional<Command>
parse(std::string_view text) {
	auto const memory = std::vector<char>{text.begin(), text.end()};
	auto const result = parseCommand(StringView{memory.data(), static_cast<StringView::size_type>(memory.size())});
	if (!result) {
		EXPECT_EQ(EINVAL, result.getError().value()) << text;
		EXPECT_FALSE(result.getError().tag().empty()) << text;
		return {};
	}
	return *result;
}

std::string
reasonOf(std::string_view text) {
	auto const result = parseCommand(StringView{text.data(), static_cast<StringView::size_type>(text.size())});
	return result ? "" : std::string{result.getError().tag().data()};
}

/// Another way to decide what is valid, to compare with.
std::optional<Command>
parseSlowly(std::string text) {
	if (text.size() > 256) {
		return {};
	}
	if (text.ends_with('\n')) {
		text.pop_back();
	}
	auto words = std::vector<std::string>{{}};
	for (auto const c : text) {
		if (c == ' ' || c == '\t') {
			words.emplace_back();
		} else {
			words.back() += c;
		}
	}
	std::erase(words, "");
	if (words == std::vector<std::string>{"destroy"}) {
		return Command{.kind = Kind::Destroy};
	}
	if (words.size() < 2 || words[1].find_first_not_of("0123456789") != std::string::npos) {
		return {};
	}
	auto number = uint64{0};
	for (auto const c : words[1]) {
		auto const digit = static_cast<uint64>(c - '0');
		if (__builtin_mul_overflow(number, 10U, &number) || __builtin_add_overflow(number, digit, &number)) {
			return {};
		}
	}
	if (words[0] == "free" && words.size() == 2) {
		return Command{.kind = Kind::Free, .number = number};
	}
	if (words[0] != "alloc" || words.size() > 3) {
		return {};
	}
	auto const access = words.size() == 3 ? words[2] : "rw";
	if (access != "rw" && access != "ro" && access != "wo") {
		return {};
	}
	return Command{.kind   = Kind::Allocate,
				   .number = number,
				   .access = access == "rw"	  ? BufferAccess::ReadWrite
							 : access == "ro" ? BufferAccess::ReadOnly
											  : BufferAccess::WriteOnly};
}

}  // anonymous namespace


TEST(TestCommand, parsesAll) {
	EXPECT_EQ((Command{Kind::Allocate, 4096}), parse("alloc 4096\n"));
	EXPECT_EQ((Command{Kind::Allocate, 4096}), parse("alloc 4096"));
	EXPECT_EQ((Command{Kind::Allocate, 4096, BufferAccess::ReadWrite}), parse("alloc 4096 rw\n"));
	EXPECT_EQ((Command{Kind::Allocate, 1, BufferAccess::ReadOnly}), parse("alloc 1 ro\n"));
	EXPECT_EQ((Command{Kind::Allocate, 1, BufferAccess::WriteOnly}), parse("alloc 1 wo\n"));
	EXPECT_EQ((Command{Kind::Free, 12}), parse("free 12\n"));
	EXPECT_EQ((Command{Kind::Destroy}), parse("destroy\n"));

	EXPECT_EQ((Command{Kind::Allocate, 7, BufferAccess::ReadOnly}), parse(" \talloc \t 7\tro  \n"));
	EXPECT_EQ((Command{Kind::Free, 7}), parse("free 007"));
	EXPECT_EQ((Command{Kind::Free, 0}), parse("free 0")) << "The context knows that there is none";
	EXPECT_EQ((Command{Kind::Free, std::numeric_limits<uint64>::max()}), parse("free 18446744073709551615"));
}


TEST(TestCommand, refusesAllElse) {
	for (auto const* const text : {"",
								   "\n",
								   " ",
								   " \t\n",
								   "allo 1",
								   "allocate 1",
								   "ALLOC 1",
								   "alloc",
								   "alloc \n",
								   "alloc x",
								   "alloc 1x",
								   "alloc -1",
								   "alloc +1",
								   "alloc 0x10",
								   "alloc 1.5",
								   "alloc 1k",
								   "alloc 18446744073709551616",
								   "alloc 99999999999999999999999",
								   "alloc 1 rx",
								   "alloc 1 r",
								   "alloc 1 rww",
								   "alloc 1 RO",
								   "alloc 1 ro ro",
								   "alloc 1 2",
								   "alloc rw 1",
								   "alloc1",
								   "free",
								   "free x",
								   "free -1",
								   "free 1 2",
								   "free 18446744073709551616",
								   "destroy 1",
								   "destroyed",
								   "destroy\n\n",
								   "\ndestroy",
								   "destroy\ndestroy",
								   "alloc 1\nfree 1\n",
								   "destroy\r\n",
								   "destroy\v",
								   "destroy;",
								   "alloc\xC2\xA0"
								   "1"}) {
		EXPECT_FALSE(parse(text)) << '"' << text << '"';
	}
	using namespace std::string_view_literals;
	EXPECT_FALSE(parse("destroy\0"sv));
	EXPECT_FALSE(parse("free 1\0"sv));
	EXPECT_FALSE(parse("\0"sv));
}


TEST(TestCommand, saysWhy) {
	EXPECT_EQ("only one command can be written at once", reasonOf("free 1\nfree 2\n"));
	EXPECT_EQ("there is no command", reasonOf("\n"));
	EXPECT_EQ("there is no such command", reasonOf("alocate 1\n"));
	EXPECT_EQ("it has to be: alloc <bytes> [rw|ro|wo]", reasonOf("alloc 1k\n"));
	EXPECT_EQ("it has to be: free <buffer>", reasonOf("free\n"));
}


TEST(TestCommand, parsesQueues) {
	EXPECT_EQ((Command{.kind = Kind::MakeQueue}), parse("queue\n"));
	EXPECT_EQ((Command{.kind = Kind::MakeQueue}), parse("queue in-order"));
	EXPECT_EQ((Command{.kind = Kind::MakeQueue, .isOutOfOrder = true}), parse("queue out-of-order\n"));
	EXPECT_EQ((Command{Kind::FreeQueue, 3}), parse("free-queue 3\n"));
	for (auto const* const text : {"queue 1", "queue in-order 1", "queue out", "free-queue", "free-queue 1 2"}) {
		EXPECT_FALSE(parse(text)) << text;
	}
}


TEST(TestCommand, parsesPrograms) {
	EXPECT_EQ((Command{Kind::MakeProgram}), parse("prog\n"));
	EXPECT_EQ((Command{Kind::MakeProgram}), parse(" prog "));
	EXPECT_EQ((Command{Kind::FreeProgram, 12}), parse("free-prog 12\n"));
	for (auto const* const text : {"prog 1", "free-prog", "free-prog x", "free-prog 1 2", "free-prog -1"}) {
		EXPECT_FALSE(parse(text)) << text;
	}
}


TEST(TestBuildCommand, parses) {
	auto const same = [](std::string_view text, BuildFormat format, std::string_view options) {
		auto const result = parseBuildCommand(StringView{text.data(), static_cast<StringView::size_type>(text.size())});
		return result && (*result).format == format &&
			   std::string_view{(*result).options.data(), (*result).options.size()} == options;
	};
	EXPECT_TRUE(same("format=opencl-c\n", BuildFormat::OpenClC, ""));
	EXPECT_TRUE(same("format=spirv", BuildFormat::SpirV, ""));
	EXPECT_TRUE(same(" format=opencl-c  options=-w\n", BuildFormat::OpenClC, "-w"));
	EXPECT_TRUE(same("format=opencl-c options=-w -D A=\"b c\" \n", BuildFormat::OpenClC, "-w -D A=\"b c\" "));
	EXPECT_TRUE(same("format=opencl-c options=\n", BuildFormat::OpenClC, ""));
	EXPECT_FALSE(same({"format=opencl-c options=a\0b", 27}, BuildFormat::OpenClC, "a"));
}


TEST(TestCommand, hasALongestOne) {
	auto const withSize = [](size_t size) { return "destroy" + std::string(size - 8, ' ') + "\n"; };
	EXPECT_TRUE(parse(withSize(Command::MaxSize)));
	EXPECT_FALSE(parse(withSize(Command::MaxSize + 1)));
	EXPECT_EQ("the command is too long", reasonOf(withSize(Command::MaxSize + 1)));
	EXPECT_FALSE(parse(std::string(1 << 20, 'a')));
}


/// Bytes of any kind, and parts of commands in any order: half of it nearly valid.
TEST(TestCommand, agreesWithAnotherParser) {
	constexpr auto Parts =
		std::to_array<std::string_view>({"alloc", "free", "destroy", " ", " ", " ", "\t", "\n", "1", "42", "0",
										 "18446744073709551615", "18446744073709551616", "rw", "ro", "wo", "-", "x"});

	auto random = std::minstd_rand{1};
	auto valid	= 0;
	for (auto i = 0; i < 200'000; ++i) {
		auto	   text	 = std::string{};
		auto const isRaw = i % 2 == 0;
		auto const count = random() / 7 % 8;
		for (auto n = 0U; n < count; ++n) {
			if (isRaw) {
				text += static_cast<char>(random() / 7);
			} else {
				text += Parts[random() / 7 % Parts.size()];
			}
		}
		auto const expected = parseSlowly(text);
		ASSERT_EQ(expected, parse(text)) << '"' << text << '"';
		valid += expected.has_value();
	}
	EXPECT_LT(500, valid) << "This did not test enough";
}


/////////////////////////////////////////////////////////////
/// Commands for a queue
/////////////////////////////////////////////////////////////

namespace {

/// What a dispatch says, in a form that can be compared.
struct Dispatch {
	uint64							   program{0};
	std::string						   name;
	std::vector<uint64>				   sizes;
	std::vector<uint64>				   offset;  // Zeros if there are none
	std::vector<uint64>				   local;  // Empty if there are none
	std::vector<std::array<uint64, 3>> arguments;  // Kind, size, value

	friend bool operator== (Dispatch const&, Dispatch const&) = default;
};

std::array<uint64, 3>
argument(KernelArgument::Kind kind, uint64 size, uint64 value) {
	return {static_cast<uint64>(kind), size, value};
}

auto
buf(uint64 number) {
	return argument(KernelArgument::Kind::Buffer, 0, number);
}

template <typename T>
auto
val(T value) {
	auto bytes = uint64{0};
	std::memcpy(&bytes, &value, sizeof(value));
	return argument(KernelArgument::Kind::Value, sizeof(value), bytes);
}

gpud::Result<QueueCommand>
parseForQueue(std::string_view text) {
	auto const memory = std::vector<char>{text.begin(), text.end()};  // Of its size, for AddressSanitizer
	return parseQueueCommand(StringView{memory.data(), static_cast<StringView::size_type>(memory.size())});
}

std::string
whyNotForQueue(std::string_view text) {
	auto const result = parseForQueue(text);
	return result ? "" : std::string{result.getError().tag().data()};
}

std::optional<Dispatch>
parseDispatch(std::string_view text) {
	auto const result = parseForQueue(text);
	if (!result) {
		EXPECT_EQ(EINVAL, result.getError().value()) << text;
		EXPECT_FALSE(result.getError().tag().empty()) << text;
		EXPECT_GT(180U, result.getError().tag().size()) << "It has to fit into a reply, and into status";
		return {};
	}
	if ((*result).kind != QueueCommand::Kind::Dispatch) {
		return {};
	}

	auto const& kernel = (*result).kernel;
	EXPECT_TRUE(worker::hasPossibleSizes(kernel)) << text;
	auto const firstOf = [&](auto const& numbers) {
		return std::vector<uint64>{numbers.begin(), numbers.begin() + kernel.dimensions};
	};
	auto dispatch = Dispatch{
		.program   = kernel.program,
		.name	   = {kernel.name.data(), kernel.nameSize},
		.sizes	   = firstOf(kernel.global),
		.offset	   = firstOf(kernel.offset),
		.local	   = kernel.hasLocal != 0 ? firstOf(kernel.local) : std::vector<uint64>{},
		.arguments = {},
	};
	for (uint32 i = 0; i < kernel.argumentCount; ++i) {
		auto const& item = kernel.arguments[i];
		EXPECT_EQ(0U, item.offset);
		dispatch.arguments.push_back(argument(item.kind, item.size, item.value));
	}
	return dispatch;
}

/// Another way to decide what is valid, to compare with. Without numbers that have a point.
std::optional<Dispatch>
parseDispatchSlowly(std::string text) {
	if (text.size() > 4096 || !text.ends_with('\n') || text.find('\n') + 1 != text.size()) {
		return {};
	}
	text.back() = ' ';
	auto words	= std::vector<std::string>{};
	auto word	= std::string{};
	for (auto const c : text) {
		if (c != ' ' && c != '\t') {
			word += c;
		} else if (!word.empty()) {
			words.push_back(std::exchange(word, {}));
		}
	}

	auto const numberOf = [](std::string const& digits, uint64 largest) -> std::optional<uint64> {
		auto number = uint64{0};
		for (auto const c : digits) {
			if (c < '0' || c > '9' || __builtin_mul_overflow(number, 10U, &number) ||
				__builtin_add_overflow(number, static_cast<uint64>(c - '0'), &number)) {
				return {};
			}
		}
		return digits.empty() || number > largest ? std::nullopt : std::optional{number};
	};
	constexpr auto Any = std::numeric_limits<uint64>::max();
	if (words.size() < 4 || words[0] != "dispatch" || !numberOf(words[1], Any)) {
		return {};
	}
	auto result	   = Dispatch{};
	result.program = *numberOf(words[1], Any);
	result.name	   = words[2];
	if (result.name.size() > 256 ||
		std::ranges::any_of(result.name, [](char c) noexcept { return (c >= 0 && c < 33) || c == 127; })) {
		return {};
	}

	// Each part is its option and all up to the next one
	auto parts = std::vector<std::vector<std::string>>{{""}};
	for (auto i = size_t{3}; i < words.size(); ++i) {
		if (words[i] == "--offset" || words[i] == "--local" || words[i] == "--args") {
			parts.emplace_back();
		}
		parts.back().push_back(words[i]);
	}
	auto last = std::string{};  // The options are in the order of the alphabet, but for "--args"
	for (auto const& part : parts) {
		auto const& option = part[0];
		if (!option.empty() && (option == last || (last == "--local" && option == "--offset") || last == "--args")) {
			return {};
		}
		last = option;
		if (option == "--args") {
			for (auto const& spec : std::vector<std::string>{part.begin() + 1, part.end()}) {
				auto const colon = spec.find(':');
				if (colon == std::string::npos) {
					return {};
				}
				auto const type	  = spec.substr(0, colon);
				auto const number = numberOf(spec.substr(colon + 1), type == "u32" ? 0xFFFFFFFF : Any);
				if (!number) {
					return {};
				}
				if (type == "buf") {
					result.arguments.push_back(buf(*number));
				} else if (type == "local") {
					result.arguments.push_back(argument(KernelArgument::Kind::Local, 0, *number));
				} else if (type == "u32") {
					result.arguments.push_back(val(static_cast<uint32>(*number)));
				} else if (type == "u64") {
					result.arguments.push_back(val(*number));
				} else {
					return {};
				}
			}
			continue;
		}
		auto numbers = std::vector<uint64>{};
		for (auto const& item : std::vector<std::string>{part.begin() + 1, part.end()}) {
			if (!numberOf(item, Any)) {
				return {};
			}
			numbers.push_back(*numberOf(item, Any));
		}
		if (option.empty() ? numbers.empty() || numbers.size() > 3 : numbers.size() != result.sizes.size()) {
			return {};
		}
		(option.empty() ? result.sizes : option == "--offset" ? result.offset : result.local) = numbers;
	}
	result.offset.resize(result.sizes.size());
	return result.arguments.size() <= 128 ? std::optional{result} : std::nullopt;
}

constexpr auto Whole = std::string_view{
	"dispatch 12 vec_add 64 32 16 --offset 1 2 3 --local 8 4 2 --args buf:7 u32:5 f32:1.5 local:100\n"};

}  // anonymous namespace


TEST(TestQueueCommand, parsesDispatch) {
	EXPECT_EQ((Dispatch{12,
						"vec_add",
						{64, 32, 16},
						{1, 2, 3},
						{8, 4, 2},
						{buf(7), val(uint32{5}), val(1.5F), argument(KernelArgument::Kind::Local, 0, 100)}}),
			  parseDispatch(Whole));
	EXPECT_EQ((Dispatch{0, "hang", {1}, {0}, {}, {}}), parseDispatch("dispatch 0 hang 1\n"));
	EXPECT_EQ((Dispatch{0, "hang", {1}, {0}, {}, {}}), parseDispatch("\tdispatch  0 \t hang 1  --args \n"));
	EXPECT_EQ((Dispatch{0, "a", {1, 2}, {0, 0}, {3, 4}, {}}), parseDispatch("dispatch 0 a 1 2 --local 3 4\n"));
	EXPECT_EQ((Dispatch{0, "a", {1, 2}, {3, 4}, {}, {buf(1)}}),
			  parseDispatch("dispatch 0 a 1 2 --offset 3 4 --args buf:1\n"));
	EXPECT_EQ((Dispatch{0, "a", {0}, {0}, {0}, {buf(0)}}), parseDispatch("dispatch 0 a 0 --local 0 --args buf:0\n"))
		<< "What a kernel takes is for others to know";
	EXPECT_EQ((Dispatch{0, "--args", {1}, {0}, {}, {}}), parseDispatch("dispatch 0 --args 1\n"));
	EXPECT_EQ((Dispatch{0, "\xC3\xA4", {1}, {0}, {}, {}}), parseDispatch("dispatch 0 \xC3\xA4 1\n"));
	constexpr auto Most = std::numeric_limits<uint64>::max();
	EXPECT_EQ((Dispatch{Most, "a", {Most}, {Most}, {Most}, {buf(Most)}}),
			  parseDispatch("dispatch 18446744073709551615 a 18446744073709551615 --offset 18446744073709551615 "
							"--local 18446744073709551615 --args buf:18446744073709551615\n"));
}


TEST(TestQueueCommand, parsesValues) {
	auto const valueOf = [](std::string const& spec) -> std::optional<std::array<uint64, 3>> {
		auto const result = parseDispatch("dispatch 0 a 1 --args " + spec + "\n");
		return result && result->arguments.size() == 1 ? std::optional{result->arguments[0]} : std::nullopt;
	};
	EXPECT_EQ(val(uint32{0xFFFFFFFF}), valueOf("u32:4294967295"));
	EXPECT_EQ(val(std::numeric_limits<uint64>::max()), valueOf("u64:18446744073709551615"));
	EXPECT_EQ(val(uint64{1}), valueOf("u64:1"));
	EXPECT_EQ(val(0.1F), valueOf("f32:0.1"));
	EXPECT_EQ(val(0.1), valueOf("f64:0.1"));
	EXPECT_EQ(val(-1e-3F), valueOf("f32:-1e-3"));
	EXPECT_EQ(val(-0.0F), valueOf("f32:-0"));
	EXPECT_EQ(val(1e300), valueOf("f64:1e300"));
	EXPECT_EQ(val(std::numeric_limits<float>::max()), valueOf("f32:3.4028235e38"));
	EXPECT_EQ(val(-std::numeric_limits<float>::infinity()), valueOf("f32:-inf"));
	auto const nan = valueOf("f64:nan");
	ASSERT_TRUE(nan);
	EXPECT_TRUE(std::isnan(std::bit_cast<double>((*nan)[2])));

	for (auto const* const spec :
		 {"",		"buf",		"buf:",	   "buf:x",			"buf:-1",	   "buf: 1",  "u32:4294967296", "u32:-1",
		  "u32:+1", "u32:0x10", "u32:1.0", "u32:",			"u64:1e3",	   "f32:",	  "f32:1.5f",		"f32:+1",
		  "f32:x",	"f32:0x1",	"f32:1,5", "f32:1e39",		"f64:1e309",   "f32:1:1", "local:",			"local:-1",
		  ":1",		":",		"i32:1",   "U32:1",			"u321",		   "1",		  "u32:1,u32:2",	"buf:1 2",
		  "--args", "--local",	"local",   "buf:1 --local", "buf:1 --args"}) {
		EXPECT_FALSE(valueOf(spec)) << spec;
	}
}


TEST(TestQueueCommand, refusesAllElse) {
	for (auto const* const text : {"",
								   "\n",
								   "dispatc 0 a 1\n",
								   "dispatch\n",
								   "dispatch 0\n",
								   "dispatch 0 a\n",
								   "dispatch x a 1\n",
								   "dispatch -1 a 1\n",
								   "dispatch a 1\n",
								   "dispatch 0 a x\n",
								   "dispatch 0 a 1k\n",
								   "dispatch 0 a -1\n",
								   "dispatch 0 a 1 2 3 4\n",
								   "dispatch 0 a 18446744073709551616\n",
								   "dispatch 0 a --args\n",
								   "dispatch 0 a --offset 1\n",
								   "dispatch 0 a 1 --offset\n",
								   "dispatch 0 a 1 --offset 1 2\n",
								   "dispatch 0 a 1 2 --offset 1\n",
								   "dispatch 0 a 1 2 --offset 1 --local 1 1\n",
								   "dispatch 0 a 1 --offset -1\n",
								   "dispatch 0 a 1 --local\n",
								   "dispatch 0 a 1 --local 1 2\n",
								   "dispatch 0 a 1 2 3 --local 1 2\n",
								   "dispatch 0 a 1 --local 1 --offset 1\n",
								   "dispatch 0 a 1 --local 1 --local 1\n",
								   "dispatch 0 a 1 --offset 1 --offset 1\n",
								   "dispatch 0 a 1 --args buf:1 --local 1\n",
								   "dispatch 0 a 1 --arg buf:1\n",
								   "dispatch 0 a 1 --\n",
								   "dispatch 0 a 1 -args\n",
								   "dispatch 0 a 1 buf:1\n",
								   "dispatch 0 a\x01 1\n",
								   "dispatch 0 a\x7F 1\n",
								   "dispatch 0 a 1\ndispatch 0 a 1\n",
								   "dispatch 0 a 1\n\n",
								   "dispatch 0 a 1\r\n",
								   "reset 1\n",
								   "resets\n",
								   "reset\nreset",
								   "alloc 1\n",
								   "free 1\n",
								   "destroy\n"}) {
		EXPECT_FALSE(parseDispatch(text)) << '"' << text << '"';
		EXPECT_FALSE(whyNotForQueue(text).empty()) << '"' << text << '"';
	}
	using namespace std::string_view_literals;
	EXPECT_FALSE(parseDispatch("dispatch 0 a\0b 1\n"sv)) << "OpenCL would only see the first part";
	EXPECT_FALSE(parseDispatch("dispatch 0 a 1\0\n"sv));
	for (auto c = char{1}; c < ' '; ++c) {
		auto const isBlank = c == '\t';  // Then it is the name "a", and "b" is no size
		EXPECT_EQ(isBlank	  ? "there have to be one to three sizes, and all have to be numbers"
				  : c == '\n' ? "only one command can be written at once"
							  : "this can not be the name of a kernel",
				  whyNotForQueue(std::string{"dispatch 0 a"} + c + "b 1\n"))
			<< int{c};
	}
}


TEST(TestQueueCommand, parsesOthers) {
	for (auto const* const text : {"reset", "reset\n", " reset \n"}) {
		auto const result = parseForQueue(text);
		ASSERT_TRUE(result) << text;
		EXPECT_EQ(QueueCommand::Kind::Reset, (*result).kind);
	}
	auto const cancel = parseForQueue("cancel\n");
	ASSERT_TRUE(cancel);
	EXPECT_EQ(QueueCommand::Kind::Cancel, (*cancel).kind);
	EXPECT_FALSE(parseForQueue("cancel 1\n"));
}


/// dd and bash divide long text into several writes. None of the parts may run.
TEST(TestQueueCommand, refusesEachPart) {
	for (auto i = size_t{0}; i < Whole.size(); ++i) {
		EXPECT_FALSE(parseDispatch(Whole.substr(0, i))) << i;
		if (i > 0) {
			EXPECT_FALSE(parseDispatch(Whole.substr(i))) << i;
		}
	}
	EXPECT_EQ("dispatch has to end with a newline, as it could be cut off", whyNotForQueue("dispatch 0 a 10"));
}


TEST(TestQueueCommand, hasItsLimits) {
	auto const withArguments = [](size_t count, std::string const& spec = " u64:18446744073709551615") {
		auto text = std::string{"dispatch 0 a 1 --args"};
		for (auto i = size_t{0}; i < count; ++i) {
			text += spec;
		}
		return text + "\n";
	};
	auto const most = parseDispatch(withArguments(128));
	ASSERT_TRUE(most);
	EXPECT_EQ(128U, most->arguments.size());
	EXPECT_FALSE(parseDispatch(withArguments(129)));
	EXPECT_EQ("a kernel can have 128 arguments at most", whyNotForQueue(withArguments(129)));

	auto const withName = [](size_t size) { return "dispatch 0 " + std::string(size, 'n') + " 1\n"; };
	ASSERT_TRUE(parseDispatch(withName(256)));
	EXPECT_EQ(std::string(256, 'n'), parseDispatch(withName(256))->name);
	EXPECT_FALSE(parseDispatch(withName(257)));

	auto const withSize = [](size_t size) { return "dispatch 0 a 1" + std::string(size - 15, ' ') + "\n"; };
	EXPECT_TRUE(parseDispatch(withSize(4096)));
	EXPECT_FALSE(parseDispatch(withSize(4097)));
	EXPECT_EQ("the command is too long", whyNotForQueue(withSize(4097)));
}


TEST(TestQueueCommand, saysWhy) {
	EXPECT_EQ("there is no such command", whyNotForQueue("alloc 1\n"));
	EXPECT_EQ("there have to be one to three sizes, and all have to be numbers", whyNotForQueue("dispatch 0 a 1k\n"));
	EXPECT_EQ("--offset needs as many numbers as there are sizes", whyNotForQueue("dispatch 0 a 1 --offset 1 2\n"));
	EXPECT_EQ("--local needs as many numbers as there are sizes", whyNotForQueue("dispatch 0 a 1 2 --local 1\n"));
	EXPECT_EQ("this can not be the name of a kernel", whyNotForQueue("dispatch 0 a\x01 1\n"));
	EXPECT_EQ("an argument has to be buf:, local:, u32:, u64:, f32: or f64:, and a number of that type",
			  whyNotForQueue("dispatch 0 a 1 --args i32:1\n"));
	EXPECT_TRUE(whyNotForQueue("dispatch\n").starts_with("it has to be: dispatch <pid> <kernel> <gx>"));
}


TEST(TestQueueCommand, agreesWithAnotherParser) {
	constexpr auto Ends = std::to_array<std::string_view>({"1",
														   "42",
														   "0",
														   " 2 3",
														   "x",
														   "--offset 1",
														   "--offset 2 3",
														   "--offset",
														   "--local 1",
														   "--local 4 4 4",
														   "--local",
														   "--args",
														   "--args",
														   "--args buf:1",
														   "buf:2",
														   "u32:7",
														   "u32:4294967296",
														   "u64:4294967296",
														   "local:64",
														   "u32",
														   "i32:1",
														   "-1",
														   "\t",
														   "\n"});

	auto random = std::minstd_rand{1};
	auto pick	= [&](size_t count) { return random() / 7 % count; };
	auto valid	= 0;
	for (auto i = 0; i < 200'000; ++i) {
		auto text = std::string{i % 3 == 0 ? "dispatch 0" : "dispatch 1 name 5"};
		for (auto n = pick(7); n > 0; --n) {
			if (i % 16 == 0) {
				text += static_cast<char>(random() / 7);
			} else {
				text += ' ';
				text += Ends[pick(Ends.size())];
			}
		}
		if (pick(16) != 0) {
			text += '\n';
		}
		auto const expected = parseDispatchSlowly(text);
		ASSERT_EQ(expected, parseDispatch(text)) << '"' << text << '"';
		valid += expected.has_value();
	}
	EXPECT_LT(10'000, valid) << "This did not test enough";
	EXPECT_GT(150'000, valid) << "This did not test enough";
}
