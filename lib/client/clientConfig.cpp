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
#include "clientConfig.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>

using namespace ninepgpu;


namespace {

std::optional<Address>
parseAddress(std::string_view text) {
	auto const colon = text.find(':');
	if (colon == std::string_view::npos || colon + 1 == text.size()) {
		return std::nullopt;
	}
	auto const protocol = text.substr(0, colon);
	auto	   rest		= text.substr(colon + 1);
	auto	   result	= Address{};
	if (protocol == "unix") {
		result.socketPath = rest;
		return rest.starts_with('/') ? std::optional{result} : std::nullopt;
	}
	if (protocol != "tls") {
		return std::nullopt;
	}

	// An address of IPv6 is in brackets, if there is a port
	auto port = std::string_view{};
	if (rest.starts_with('[')) {
		auto const end = rest.find(']');
		if (end == std::string_view::npos) {
			return std::nullopt;
		}
		port = rest.substr(end + 1);
		rest = rest.substr(1, end - 1);
		if (!port.empty() && !port.starts_with(':')) {
			return std::nullopt;
		}
	} else if (std::ranges::count(rest, ':') == 1) {
		port = rest.substr(rest.find(':'));
		rest = rest.substr(0, rest.find(':'));
	}
	if (!port.empty()) {
		port.remove_prefix(1);
		auto const [end, error] = std::from_chars(port.data(), port.data() + port.size(), result.port);
		if (error != std::errc{} || end != port.data() + port.size() || result.port == 0) {
			return std::nullopt;
		}
	}
	result.host = rest;

	return rest.empty() ? std::nullopt : std::optional{result};
}


std::optional<std::string>
readFile(std::string const& path) {
	auto error = std::error_code{};
	if (!std::filesystem::is_regular_file(path, error)) {  // To read a directory throws
		return std::nullopt;
	}
	auto file = std::ifstream{path};
	if (!file) {
		return std::nullopt;
	}
	return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

}  // anonymous namespace


ClientConfig
ninepgpu::parseClientConfig(std::string_view text, std::string const& directory) {
	auto result = ClientConfig{};
	auto lines	= std::istringstream{std::string{text}};
	auto line	= std::string{};
	for (auto number = 1; std::getline(lines, line); ++number) {
		auto const fail = [&](std::string const& why) {
			result.gpus.clear();
			result.error = "line " + std::to_string(number) + ": " + why;
		};
		line.resize(std::min(line.find('#'), line.size()));
		auto	   words = std::istringstream{line};
		auto const found = std::vector<std::string>{std::istream_iterator<std::string>{words}, {}};
		if (found.empty()) {
			continue;
		}
		if (found[0] != "gpu:") {
			fail("'" + found[0] + "' is not known. There is only 'gpu:'");
			return result;
		}
		if (found.size() < 3 || found.size() > 4) {
			fail("expected 'gpu: <address> <share> [<directory of keys>]'");
			return result;
		}
		auto address = parseAddress(found[1]);
		if (!address) {
			fail("'" + found[1] + "' is neither unix:<path> nor tls:<host>[:<port>]");
			return result;
		}
		if (address->socketPath.empty() != (found.size() == 4)) {
			fail(found.size() == 4 ? "a Unix socket needs no keys" : "tls needs a directory of keys");
			return result;
		}
		if (found.size() == 4) {
			address->keys = found[3];
			if (!address->keys.starts_with('/')) {
				address->keys = directory + '/' + address->keys;
			}
		}
		result.gpus.push_back({*address, found[2]});
	}

	return result;
}


ClientConfig
ninepgpu::readClientConfig() {
	auto paths = std::vector<std::string>{};
	if (auto const* const given = std::getenv("NINEPGPU_CONFIG")) {
		paths.emplace_back(given);
	} else {
		if (auto const* const home = std::getenv("XDG_CONFIG_HOME"); home && *home != '\0') {
			paths.push_back(std::string{home} + "/9p-gpu/client.conf");
		} else if (auto const* const user = std::getenv("HOME"); user && *user != '\0') {
			paths.push_back(std::string{user} + "/.config/9p-gpu/client.conf");
		}
		paths.emplace_back("/etc/9p-gpu/client.conf");
	}
	for (auto const& path : paths) {
		if (auto const text = readFile(path)) {
			auto result = parseClientConfig(*text, path.substr(0, path.rfind('/')));
			if (!result.error.empty()) {
				result.error = path + ", " + result.error;
			}
			return result;
		}
	}

	return {};
}
