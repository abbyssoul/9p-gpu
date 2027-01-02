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
#include "ctlFile.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <cstring>
#include <string_view>

using namespace Solace;
using namespace gpud;


gpud::Result<BufferId>
CtlFile::perform(Command const& command) {
	if (command.kind == Command::Kind::Allocate) {
		return _context->gpu().allocate(command.number, command.access);
	}
	if (command.kind == Command::Kind::Free) {
		return _context->gpu().free(command.number).then([]() { return BufferId{0}; });
	}
	if (!_context->destroy()) {
		return errorFor(EndReason::Closed);
	}

	return Ok(BufferId{0});
}


gpud::Result<CtlFile::size_type>
CtlFile::write(size_type, MemoryView src) {
	auto const text = StringView{
		reinterpret_cast<char const*>(src.dataAddress()),
		static_cast<StringView::size_type>(std::min(src.size(), MemoryView::size_type{Command::MaxSize + 1}))};
	auto done = parseCommand(text).then([this](Command const& command) { return perform(command); });
	if (!done) {
		auto const& error = done.getError();
		_context->noteError(error);
		if (!_isReadable) {
			return done.moveError();
		}
		reply("error {} {}\n", nameOf(error).data(), error.tag().data());
	} else if (auto const buffer = *done; buffer != 0) {
		reply("ok {}\n", buffer);
	} else {
		reply("ok\n");
	}

	return Ok(size_type{src.size()});
}


template <typename... Args>
void
CtlFile::reply(std::format_string<Args const&...> format, Args const&... args) noexcept {
	auto const lock = std::lock_guard{_mutex};
	auto const end	= std::format_to_n(_reply.data(), _reply.size(), format, args...).out;
	_size			= static_cast<size_t>(end - _reply.data());
	_taken			= 0;
}


CtlFile::size_type
CtlFile::takeReply(MutableMemoryView dest) noexcept {
	auto const lock	 = std::lock_guard{_mutex};
	auto const count = std::min(size_type{dest.size()}, size_type{_size - _taken});
	if (count > 0) {
		std::memcpy(dest.dataAddress(), _reply.data() + _taken, count);
		_taken += count;
	}

	return count;
}


gpud::Result<CtlFile::size_type>
CtlFile::read(size_type, MutableMemoryView dest) {
	return Ok(takeReply(dest));
}


gpud::Result<void>
CtlFile::sync() {
	return Ok();
}
