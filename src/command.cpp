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
#include "command.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <charconv>

using namespace Solace;
using namespace gpud;


namespace {

constexpr bool
isBlank(char c) noexcept {
	return c == ' ' || c == '\t';
}

/// Takes one word after another from a line.
class Words final {
public:
	explicit Words(StringView line) noexcept
		: _rest{line} {}

	/// @return Empty if there are no more.
	StringView next() noexcept {
		auto const* const begin = std::ranges::find_if_not(_rest, isBlank);
		auto const* const end	= std::ranges::find_if(begin, _rest.end(), isBlank);
		auto const		  word	= StringView{begin, static_cast<StringView::size_type>(end - begin)};
		_rest					= StringView{end, static_cast<StringView::size_type>(_rest.end() - end)};

		return word;
	}

private:
	StringView _rest;
};


/// Only digits: std::from_chars takes no '+' or blanks, and no '-' for a number without a sign.
Optional<uint64>
parseNumber(StringView word) noexcept {
	auto			  number = uint64{0};
	auto const* const end	 = word.data() + word.size();
	auto const [ptr, error]	 = std::from_chars(word.data(), end, number);
	if (error != std::errc{} || ptr != end) {
		return none;
	}

	return number;
}

Optional<BufferAccess>
parseAccess(StringView word) noexcept {
	if (word.empty() || word.equals("rw")) {
		return BufferAccess::ReadWrite;
	}
	if (word.equals("ro")) {
		return BufferAccess::ReadOnly;
	}
	if (word.equals("wo")) {
		return BufferAccess::WriteOnly;
	}

	return none;
}

auto
refuse(StringLiteral reason) noexcept {
	return makeError(GenericError::INVAL, reason);
}

}  // anonymous namespace


gpud::Result<Command>
gpud::parseCommand(StringView text) noexcept {
	if (text.size() > Command::MaxSize) {
		return refuse("the command is too long");
	}
	auto const line = text.endsWith('\n') ? text.substring(0, text.size() - 1) : text;
	if (line.contains('\n')) {
		return refuse("only one command can be written at once");
	}

	auto	   words = Words{line};
	auto const name	 = words.next();
	if (name.empty()) {
		return refuse("there is no command");
	}
	if (name.equals("alloc")) {
		auto const bytes  = parseNumber(words.next());
		auto const access = parseAccess(words.next());
		if (!bytes || !access || !words.next().empty()) {
			return refuse("it has to be: alloc <bytes> [rw|ro|wo]");
		}
		return Ok(Command{.kind = Command::Kind::Allocate, .number = *bytes, .access = *access});
	}
	if (name.equals("free")) {
		auto const buffer = parseNumber(words.next());
		if (!buffer || !words.next().empty()) {
			return refuse("it has to be: free <buffer>");
		}
		return Ok(Command{.kind = Command::Kind::Free, .number = *buffer});
	}
	if (name.equals("destroy")) {
		if (!words.next().empty()) {
			return refuse("it has to be: destroy");
		}
		return Ok(Command{.kind = Command::Kind::Destroy});
	}

	return refuse("there is no such command");
}
