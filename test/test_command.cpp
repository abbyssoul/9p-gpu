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
 * 9p-gpud unit tests: commands of "ctl"
 *	@file		test/test_command.cpp
 ******************************************************************************/
#include "command.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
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
								   "prog\n",
								   "queue\n",
								   "free-prog 1",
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
