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

#include <sys/un.h>

using namespace Solace;
using namespace gpud;


namespace {

constexpr StringLiteral Comment{"#"};

/// Largest amount of memory for messages, 1 TiB: a larger number is a mistake.
constexpr uint32 MaxMemoryMiB = 1024 * 1024;

/// A client that sends large messages needs up to this much, so less memory is of no use.
constexpr uint32 MinMemoryMiB = 16;

/// Largest limit for the memory of a device, 16 TiB: a larger number is a mistake. Whether the device has as much is
/// only known when a worker has asked it.
constexpr uint32 MaxVramMiB = 16 * 1024 * 1024;

/// Each context is a process that takes 30 to 100 MiB of the host.
constexpr uint32 MaxContexts = 1024;

/// What the context needs to know of them is allocated with it.
constexpr uint32 MaxBuffers	 = 65536;
constexpr uint32 MaxPrograms = 1024;
constexpr uint32 MaxQueues	 = 64;  //!< Each is a thread of the worker

/// Memory that one context shares with its worker.
constexpr uint32 MaxStagingMiB = 1024;

/// The supervisor looks at the time every 50 ms. With less than this, a busy computer could cost a context.
constexpr uint32 MinKernelTimeoutMs = 100;

/// One hour. A kernel that never ends can stop all others for as long.
constexpr uint32 MaxKernelTimeoutMs = 60 * 60 * 1000;

/// Most worker threads.
constexpr uint16 MaxThreads = 256;

/// Largest number of a device. No computer has so many: a larger one is a mistake.
constexpr uint16 MaxDevice = 255;

/// Longest path of a Unix socket, without the zero at its end.
constexpr size_t MaxSocketPath = sizeof(sockaddr_un::sun_path) - 1;
static_assert(MaxSocketPath == 107, "A message below has this number");


/// Setting of one text.
struct TextSetting {
	StringLiteral key;
	StringView TlsFiles::* member{nullptr};
	bool				   isPath{true};
};

constexpr TextSetting TlsSettings[] = {
	{"tls-certificate", &TlsFiles::certificate, true}, {"tls-key", &TlsFiles::key, true},
	{"tls-user-ca", &TlsFiles::userAuthorities, true}, {"tls-user-domain", &TlsFiles::userDomain, false},
	{"tls-revoked", &TlsFiles::revoked, true},		   {"tls-pinned-keys", &TlsFiles::pinnedKeys, true},
};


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
		if (key.equals("reserve-mib")) {
			return readNumber(value, uint32{0}, MaxMemoryMiB, config.reserveMiB);
		}
		if (key.equals("send-threads")) {
			return readNumber(value, uint16{0}, MaxThreads, config.sendThreads);
		}
		if (key.equals("gpu-threads")) {
			return readNumber(value, Config::MinGpuThreads, MaxThreads, config.gpuThreads);
		}
		if (key.equals("vram-mib")) {
			return readNumber(value, uint32{1}, MaxVramMiB, config.vramMiB);
		}
		if (key.equals("vram-per-context-mib")) {
			return readNumber(value, uint32{1}, MaxVramMiB, config.vramPerContextMiB);
		}
		if (key.equals("max-contexts")) {
			return readNumber(value, uint32{1}, MaxContexts, config.maxContexts);
		}
		if (key.equals("max-buffers-per-context")) {
			return readNumber(value, uint32{1}, MaxBuffers, config.maxBuffers);
		}
		if (key.equals("max-programs-per-context")) {
			return readNumber(value, uint32{1}, MaxPrograms, config.maxPrograms);
		}
		if (key.equals("max-queues-per-context")) {
			return readNumber(value, uint32{1}, MaxQueues, config.maxQueues);
		}
		if (key.equals("build-timeout-ms")) {
			return readNumber(value, MinKernelTimeoutMs, MaxKernelTimeoutMs, config.buildTimeoutMs);
		}
		if (key.equals("staging-mib")) {
			return readNumber(value, uint32{1}, MaxStagingMiB, config.stagingMiB);
		}
		if (key.equals("kernel-timeout-ms")) {
			return readNumber(value, MinKernelTimeoutMs, MaxKernelTimeoutMs, config.kernelTimeoutMs);
		}
		if (key.equals("log-level")) {
			return readLevel(value);
		}
		if (key.equals("tls-kernel")) {
			return readYesOrNo(value, config.usesKernelTls);
		}
		if (key.equals("worker-confinement")) {
			return readYesOrNo(value, config.confinesWorkers);
		}

		for (auto const& setting : TlsSettings) {
			if (key.equals(setting.key)) {
				if (setting.isPath && !isAbsolutePath(value)) {
					return "it has to be an absolute path";
				}
				config.tls.*setting.member = value;
				return {};
			}
		}

		return "there is no such setting";
	}

	StringLiteral readEndpoint(StringView value) noexcept {
		auto const endpoint = tryParseDialString(value);
		if (!endpoint || (*endpoint).address.empty()) {
			return "it has to be tls:<address>:<port> or unix:<path>";
		}

		auto const protocol = (*endpoint).protocol;
		if (protocol == kProtocolTCP) {
			return "tcp has no encryption: use tls";
		}
		if (protocol == apsio::kProtocolTLS) {
			if ((*endpoint).service.empty()) {
				return "the port is missing";
			}
		} else if (protocol != kProtocolUnix) {
			return "it has to be tls:<address>:<port> or unix:<path>";
		} else if (!isAbsolutePath((*endpoint).address)) {
			return "the path of a socket has to be absolute";
		} else if ((*endpoint).address.size() > MaxSocketPath) {
			return "the path of a socket is too long: the system allows 107 bytes";
		}
		auto const isSame = [&](DialString const& other) noexcept {
			return other.protocol == protocol && other.address.equals((*endpoint).address) &&
				   other.service.equals((*endpoint).service);
		};
		if (std::ranges::any_of(config.endpoints, isSame)) {
			return "it is given twice";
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
			return "it has to be a name, and opencl:<number> or mock:<number>";
		}

		auto const colon = device.indexOf(':');
		if (!colon) {
			return "it has to be a name, and opencl:<number> or mock:<number>";
		}

		auto const backend = device.substring(0, *colon);
		if (!backend.equals("mock") && !backend.equals("opencl")) {
			return "the backends are: opencl, mock";
		}
		auto number = uint16{0};
		if (auto const reason = readNumber(device.substring(*colon + 1), uint16{0}, MaxDevice, number);
			!reason.empty()) {
			return "the device has to be a number from 0 to 255";
		}
		if (std::ranges::contains(config.shares, name, &Share::name)) {
			return "another one has the same name";
		}
		auto const isSame = [&](Share const& other) noexcept {
			return other.backend.equals(backend) && other.device == number;
		};
		if (std::ranges::any_of(config.shares, isSame)) {
			return "another one uses the same device";
		}

		return config.shares.push_back(Share{name, backend, number}) ? StringLiteral{}
																	 : StringLiteral{"there are too many"};
	}

	StringLiteral readAuth(StringView value) noexcept {
		auto problem = StringLiteral{};
		value.split(',', [&](StringView item) {
			auto const mechanism = item.trim();
			if (mechanism.equals("certificate")) {
				config.acceptsCertificates = true;
			} else if (mechanism.equals("local")) {
				config.acceptsLocalUsers = true;
			} else {
				problem = "the mechanisms are: certificate, local";
			}
		});

		return problem;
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

	template <typename Dest>
	static StringLiteral readYesOrNo(StringView value, Dest& dest) noexcept {
		auto const isYes = value.equals("yes");
		if (!isYes && !value.equals("no")) {
			return "it has to be yes or no";
		}
		dest = isYes;

		return {};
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


/// Check that the files for TLS fit to each other.
Optional<Problem>
findMismatch(TlsFiles const& tls) noexcept {
	if (tls.certificate.empty()) {
		return Problem{.key = "tls-certificate", .reason = "a tls endpoint needs it"};
	}
	if (tls.key.empty()) {
		return Problem{.key = "tls-key", .reason = "a tls endpoint needs it"};
	}
	if (tls.userAuthorities.empty() && tls.pinnedKeys.empty()) {
		return Problem{.key = "tls-user-ca", .reason = "a tls endpoint needs it, or tls-pinned-keys"};
	}
	if (tls.userAuthorities.empty() != tls.userDomain.empty()) {
		return Problem{.key = "tls-user-domain", .reason = "it and tls-user-ca need each other"};
	}
	if (tls.userAuthorities.empty() && !tls.revoked.empty()) {
		return Problem{.key = "tls-revoked", .reason = "it has no effect without tls-user-ca"};
	}

	return none;
}


/// Check that settings fit to each other. @return What does not, or none.
Optional<Problem>
findMismatch(Config const& config) noexcept {
	auto const isTls   = [](DialString const& endpoint) noexcept { return endpoint.protocol == apsio::kProtocolTLS; };
	auto const hasTls  = std::ranges::any_of(config.endpoints, isTls);
	auto const hasUnix = !std::ranges::all_of(config.endpoints, isTls);
	if (config.endpoints.empty()) {
		return Problem{.key = "listen", .reason = "it is missing: there is no default"};
	}
	if (config.shares.empty()) {
		return Problem{.key = "share", .reason = "it is missing: there is nothing to serve"};
	}
	if (!config.acceptsCertificates && !config.acceptsLocalUsers) {
		return Problem{.key = "auth", .reason = "it is missing: there is no default"};
	}
	if (hasTls != config.acceptsCertificates) {
		return Problem{.key	   = "auth",
					   .reason = hasTls ? StringLiteral{"a tls endpoint needs 'certificate'"}
										: StringLiteral{"'certificate' needs a tls endpoint"}};
	}
	if (hasUnix != config.acceptsLocalUsers) {
		return Problem{.key	   = "auth",
					   .reason = hasUnix ? StringLiteral{"a unix endpoint needs 'local'"}
										 : StringLiteral{"'local' needs a unix endpoint"}};
	}

	if (hasTls) {
		return findMismatch(config.tls);
	}
	for (auto const& setting : TlsSettings) {
		if (!(config.tls.*setting.member).empty()) {
			return Problem{.key = setting.key, .reason = "it has no effect without a tls endpoint"};
		}
	}
	if (config.usesKernelTls) {
		return Problem{.key = "tls-kernel", .reason = "it has no effect without a tls endpoint"};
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
