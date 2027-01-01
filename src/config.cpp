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
#include "config.hpp"

#include <apsio/server.hpp>
#include <kvic/kvic.hpp>

#include <solace/output_utils.hpp>

#include <algorithm>
#include <charconv>
#include <concepts>
#include <ostream>

using namespace Solace;
using namespace gpud;


namespace {

constexpr StringLiteral Comment{"#"};

/// Largest amount of memory for messages, 1 TiB: a larger number is a mistake.
constexpr uint32 MaxMemoryMiB = 1024 * 1024;

/// A client that sends large messages needs up to this much, so less memory is of no use.
constexpr uint32 MinMemoryMiB = 16;

/// Most worker threads.
constexpr uint16 MaxThreads = 256;


struct LevelName {
	StringLiteral	name;
	apsio::LogLevel level;
};

constexpr LevelName LogLevels[] = {
	{"error", apsio::LogLevel::Failure},
	{"warning", apsio::LogLevel::Warning},
	{"info", apsio::LogLevel::Info},
	{"debug", apsio::LogLevel::Debug},
};


uint32
countLines(char const* from, char const* to) noexcept {
	return static_cast<uint32>(std::ranges::count(from, to, '\n'));
}

constexpr bool
isBlank(char c) noexcept {
	return c == ' ' || c == '\t';
}

/// The first line that begins with the separator. A parser that skips it would hide a mistake.
Optional<uint32>
findEmptyKey(StringView text) noexcept {
	auto isLineStart = true;
	for (auto const& c : text) {
		if (isLineStart && c == ':') {
			return 1 + countLines(text.begin(), &c);
		}
		isLineStart = c == '\n' || (isLineStart && (isBlank(c) || c == '\r'));
	}

	return none;
}

/// Whether a value was cut by a comment that begins in the middle of a word, such as in "/run/a#b".
constexpr bool
isCutShort(StringView text, StringView value) noexcept {
	auto const end = value.data() + value.size();

	return !value.empty() && end != text.data() + text.size() && *end == Comment[0];
}

constexpr bool
isAbsolutePath(StringView path) noexcept {
	return path.startsWith('/');
}

/// Whether a name can be that of a file in the root directory.
constexpr bool
isFileName(StringView name) noexcept {
	return !name.empty() && !name.contains('/') && !name.equals(".") && !name.equals("..");
}


struct Reader {
	StringLiteral read(StringView key, StringView value) noexcept {
		if (key.equals("listen")) {
			return readEndpoint(value);
		}
		if (key.equals("share")) {
			return readShare(value);
		}
		if (key.equals("auth")) {
			return readAuth(value);
		}
		if (key.equals("max-clients")) {
			return readNumber(value, uint32{1}, Config::MostClients, config.maxClients);
		}
		if (key.equals("memory-mib")) {
			return readNumber(value, MinMemoryMiB, MaxMemoryMiB, config.memoryMiB);
		}
		if (key.equals("gpu-threads")) {
			return readNumber(value, uint16{0}, MaxThreads, config.gpuThreads);
		}
		if (key.equals("log-level")) {
			return readLevel(value);
		}

		return "there is no such setting";
	}

	StringLiteral readEndpoint(StringView value) noexcept {
		auto const endpoint = tryParseDialString(value);
		if (!endpoint || (*endpoint).address.empty()) {
			return "it has to be unix:<path>";
		}

		auto const protocol = (*endpoint).protocol;
		if (protocol == kProtocolTCP) {
			return "tcp has no encryption";
		}
		if (protocol != kProtocolUnix) {
			return "only unix:<path> endpoints are supported yet";
		}
		if (!isAbsolutePath((*endpoint).address)) {
			return "the path of a socket has to be absolute";
		}

		return config.endpoints.push_back(*endpoint) ? StringLiteral{} : StringLiteral{"there are too many"};
	}

	StringLiteral readShare(StringView value) noexcept {
		auto const nameEnd	= std::ranges::find_if(value, isBlank);
		auto const nameSize = static_cast<StringView::size_type>(nameEnd - value.begin());
		auto const name		= value.substring(0, nameSize);
		auto const device	= value.substring(nameSize).trim();

		if (!isFileName(name)) {
			return "it has to begin with a name, which can not have a '/'";
		}
		if (device.empty() || std::ranges::any_of(device, isBlank)) {
			return "it has to be a name and mock:<selector>";
		}

		auto const colon = device.indexOf(':');
		if (!colon) {
			return "it has to be a name and mock:<selector>";
		}

		auto const backend	= device.substring(0, *colon);
		auto const selector = device.substring(*colon + 1);
		if (selector.empty()) {
			return "the device selector is missing";
		}
		if (!backend.equals("mock")) {
			return "only the 'mock' backend is supported yet";
		}
		if (std::ranges::contains(config.shares, name, &Share::name)) {
			return "another one has the same name";
		}
		if (std::ranges::contains(config.shares, device, &Share::device)) {
			return "another one uses the same device";
		}

		return config.shares.push_back(Share{name, backend, selector, device}) ? StringLiteral{}
																			   : StringLiteral{"there are too many"};
	}

	StringLiteral readAuth(StringView value) noexcept {
		if (!value.equals("local")) {
			return "only 'local' is supported yet";
		}
		config.acceptsLocalUsers = true;
		return {};
	}

	StringLiteral readLevel(StringView value) noexcept {
		for (auto const& level : LogLevels) {
			if (value.equals(level.name)) {
				config.logLevel = level.level;
				return {};
			}
		}

		return "it has to be error, warning, info or debug";
	}

	template <std::unsigned_integral T, typename Dest>
	static StringLiteral readNumber(StringView value, T min, T max, Dest& dest) noexcept {
		T				  number = 0;
		auto const* const end	 = value.data() + value.size();
		auto const [ptr, ec]	 = std::from_chars(value.data(), end, number);
		if (ec != std::errc{} || ptr != end || number < min || number > max) {
			return "it is not a number in the valid range";
		}
		dest = number;

		return {};
	}

	Config config{};
};


bool
canRepeat(StringView key) noexcept {
	return key.equals("listen") || key.equals("share");
}


Optional<Problem>
findMismatch(Config const& config) noexcept {
	if (config.endpoints.empty()) {
		return Problem{.key = "listen", .reason = "it is missing: there is no default"};
	}
	if (config.shares.empty()) {
		return Problem{.key = "share", .reason = "it is missing: there is nothing to serve"};
	}
	if (!config.acceptsLocalUsers) {
		return Problem{.key = "auth", .reason = "it is missing: there is no default"};
	}

	return none;
}

}  // anonymous namespace


std::ostream&
gpud::operator<< (std::ostream& out, Problem const& problem) {
	if (problem.line != 0) {
		out << "line " << problem.line << ": ";
	}
	if (!problem.key.empty()) {
		out << '\'' << problem.key << "': ";
	}

	return out << problem.reason;
}


Result<Config, Problem>
gpud::parseConfig(StringView text) noexcept {
	if (text.contains('\0')) {
		return Problem{0, {}, "it is not a text file"};
	}
	if (auto const line = findEmptyKey(text)) {
		return Problem{*line, {}, "there is no name before the ':'"};
	}

	auto parsed = kvic::parseConfigDetailed(text, kvic::Syntax{":", "\n", Comment});
	if (!parsed) {
		auto const& position = parsed.getError().position;
		return Problem{position ? (*position).recordIndex + 1 : 0, {}, "it has to be <name>: <value>"};
	}

	auto		reader = Reader{};
	auto const* cursor = text.begin();
	auto		line   = uint32{1};
	for (auto entry = (*parsed).begin(); entry != (*parsed).end(); ++entry) {
		auto const [key, value] = *entry;
		line += countLines(cursor, key.data());
		cursor = key.data();
		if (value.empty()) {
			return Problem{line, key, "it has no value"};
		}
		if (isCutShort(text, value)) {
			return Problem{line, key, "a comment needs a space before the '#', and a value can not have one"};
		}

		if (!canRepeat(key)) {
			for (auto earlier = (*parsed).begin(); earlier != entry; ++earlier) {
				if ((*earlier).key.equals(key)) {
					return Problem{line, key, "it is given twice"};
				}
			}
		}

		auto const reason = reader.read(key, value);
		if (!reason.empty()) {
			return Problem{line, key, reason};
		}
	}

	if (auto mismatch = findMismatch(reader.config)) {
		return mv(*mismatch);
	}

	return Ok(mv(reader.config));
}
