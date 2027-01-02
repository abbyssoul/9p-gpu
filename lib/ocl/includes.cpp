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
 * lib9pgpu-ocl: files that a program includes, which only this computer has
 *	@file		includes.cpp
 ******************************************************************************/
#include "includes.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string_view>

using namespace ninepgpu::ocl;


namespace {

/// As much as the server takes. Files can include each other in ways that never end.
constexpr auto LargestSource = size_t{16} << 20;
constexpr auto MostDepth	 = size_t{64};

constexpr bool
isSpace(char c) noexcept {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

constexpr bool
isInName(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

std::string_view
trimmed(std::string_view text) noexcept {
	while (!text.empty() && isSpace(text.front())) {
		text.remove_prefix(1);
	}
	while (!text.empty() && isSpace(text.back())) {
		text.remove_suffix(1);
	}
	return text;
}

std::optional<std::string>
readFile(std::string const& path) {
	auto error = std::error_code{};
	if (!std::filesystem::is_regular_file(path, error)) {  // To read a directory throws
		return std::nullopt;
	}
	auto file = std::ifstream{path, std::ios::binary};
	return file ? std::optional{std::string{std::istreambuf_iterator<char>{file}, {}}} : std::nullopt;
}

/// Follow comments from a line to the next. @return Whether one is open at the end of it.
bool
isInCommentAfter(std::string_view line, bool isInComment) noexcept {
	for (auto i = size_t{0}; i < line.size(); ++i) {
		auto const two = line.substr(i, 2);
		if (isInComment) {
			if (two == "*/") {
				isInComment = false;
				++i;
			}
		} else if (two == "//") {
			return false;
		} else if (two == "/*") {
			isInComment = true;
			++i;
		} else if (line[i] == '"') {
			for (++i; i < line.size() && line[i] != '"'; ++i) {
				i += line[i] == '\\' ? 1 : 0;
			}
		}
	}
	return isInComment;
}


class Reader final {
public:
	Reader(BuildOptions const& options, Headers const& headers)
		: _options{options}
		, _headers{headers} {}

	void add(std::string_view source, std::string const& name, std::string const& directory) {
		auto isInComment = false;
		for (auto number = 1; !source.empty(); ++number) {
			auto const end	= std::min(source.find('\n'), source.size());
			auto const line = source.substr(0, end);
			source.remove_prefix(std::min(end + 1, source.size()));
			if (isInComment || !include(line, directory)) {
				_result.append(line);
			} else {
				_result += "#line " + std::to_string(number + 1) + " \"" + name + '"';
			}
			_result += '\n';
			isInComment = isInCommentAfter(line, isInComment);
		}
	}

	std::string take() noexcept { return std::move(_result); }

private:
	struct Found {
		std::string path;
		std::string text;
	};

	/// @return Whether the line was one, and its file is there now.
	bool include(std::string_view line, std::string const& directory) {
		line = trimmed(line);
		if (!line.starts_with('#')) {
			return false;
		}
		line = trimmed(line.substr(1));
		if (!line.starts_with("include") || line.size() < 8 || isInName(line[7])) {
			return false;
		}
		auto const found = find(nameIn(trimmed(line.substr(7))), directory);
		if (!found || _open.size() >= MostDepth || _result.size() + found->text.size() > LargestSource) {
			return false;
		}
		// With a guard, it would be empty the second time
		if (std::ranges::find(_open, found->path) != _open.end()) {
			return true;
		}

		auto const isOnce = found->text.find("#pragma once") != std::string::npos;
		auto const guard =
			"NINEPGPU_ONCE_" + std::to_string(_numbers.try_emplace(found->path, _numbers.size()).first->second);
		if (isOnce) {
			_result += "#ifndef " + guard + "\n#define " + guard + '\n';
		}
		_result += "#line 1 \"" + found->path + "\"\n";
		_open.push_back(found->path);
		add(found->text, found->path, found->path.substr(0, found->path.rfind('/') + 1));
		_open.pop_back();
		if (isOnce) {
			_result += "#endif\n";
		}
		return true;
	}

	/// What is between quotes, or what macros make of it. Empty if it is not understood.
	std::string nameIn(std::string_view text) const {
		if (text.size() > 2 && (text[0] == '"' || text[0] == '<')) {
			auto const end = text.find(text[0] == '"' ? '"' : '>', 1);
			return std::string{end == std::string_view::npos ? std::string_view{} : text.substr(1, end - 1)};
		}
		auto const begin = text.find('(');
		auto const end	 = text.rfind(')');
		if (begin == std::string_view::npos || end == std::string_view::npos || end < begin) {
			auto const macro = _options.macros.find(std::string{text});
			return macro == _options.macros.end() || !macro->second.starts_with('"') ? std::string{}
																					 : nameIn(macro->second);
		}
		// Something that makes a string of its argument, in which words can be macros too
		auto result = std::string{};
		auto inside = trimmed(text.substr(begin + 1, end - begin - 1));
		while (!inside.empty()) {
			auto const size	 = static_cast<size_t>(std::ranges::find_if_not(inside, isInName) - inside.begin());
			auto const word	 = std::string{inside.substr(0, std::max(size, size_t{1}))};
			auto const macro = _options.macros.find(word);
			result += macro == _options.macros.end() ? word : macro->second;
			inside.remove_prefix(word.size());
		}
		return result;
	}

	std::optional<Found> find(std::string const& name, std::string const& directory) const {
		if (name.empty()) {
			return std::nullopt;
		}
		if (auto const given = _headers.find(name); given != _headers.end()) {
			return Found{name, given->second};
		}
		if (name.starts_with('/')) {
			auto text = readFile(name);
			return text ? std::optional{Found{name, *std::move(text)}} : std::nullopt;
		}
		auto places = std::vector<std::string>{directory};
		for (auto const& each : _options.directories) {
			places.push_back(each + '/');
		}
		places.emplace_back();  // Where the program was started, as drivers do it
		for (auto const& place : places) {
			if (auto text = readFile(place + name)) {
				return Found{place + name, *std::move(text)};
			}
		}
		return std::nullopt;
	}

	BuildOptions const&			  _options;
	Headers const&				  _headers;
	std::string					  _result{};
	std::vector<std::string>	  _open{};  //!< Files within which we are
	std::map<std::string, size_t> _numbers{};
};

}  // namespace


BuildOptions
ninepgpu::ocl::readOptions(std::string const& options) {
	struct Word {
		std::string text{};  //!< Without quotes
		std::string raw{};
	};
	auto words = std::vector<Word>{};
	for (auto i = size_t{0}; i < options.size();) {
		if (isSpace(options[i])) {
			++i;
			continue;
		}
		auto	   word	 = Word{};
		auto	   quote = '\0';
		auto const begin = i;
		for (; i < options.size() && (quote != '\0' || !isSpace(options[i])); ++i) {
			auto const c = options[i];
			if (c == '\\' && i + 1 < options.size()) {
				word.text += options[++i];
			} else if (quote != '\0' ? c == quote : c == '"' || c == '\'') {
				quote = quote != '\0' ? '\0' : c;
			} else {
				word.text += c;
			}
		}
		word.raw = options.substr(begin, i - begin);
		words.push_back(std::move(word));
	}

	auto	   result = BuildOptions{};
	auto const keep	  = [&result](Word const& word) { result.rest += (result.rest.empty() ? "" : " ") + word.raw; };
	for (auto i = size_t{0}; i < words.size(); ++i) {
		auto const& word	= words[i];
		auto const	kind	= std::string_view{word.text}.substr(0, 2);
		auto const	isPair	= word.text.size() == 2 && i + 1 < words.size();
		auto const	valueOf = [&]() { return isPair ? words[i + 1].text : word.text.substr(2); };
		if (kind == "-I") {
			result.directories.push_back(valueOf());
			i += isPair ? 1 : 0;
			continue;
		}
		keep(word);
		if (kind == "-D") {
			auto const value = valueOf();
			auto const end	 = std::min(value.find('='), value.size());
			result.macros.insert_or_assign(value.substr(0, end), end < value.size() ? value.substr(end + 1) : "1");
			if (isPair) {
				keep(words[++i]);
			}
		}
	}

	return result;
}


std::string
ninepgpu::ocl::withIncludes(std::string const& source, BuildOptions const& options, Headers const& headers) {
	auto reader = Reader{options, headers};
	reader.add(source, "<program>", "");

	return reader.take();
}
