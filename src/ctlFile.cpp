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

using namespace Solace;
using namespace gpud;


gpud::Result<uint64>
CtlFile::perform(Command const& command) {
	if (command.kind == Command::Kind::Allocate) {
		return _context->gpu().allocate(command.number, command.access);
	}
	if (command.kind == Command::Kind::Free) {
		return _context->gpu().free(command.number).then([]() { return uint64{0}; });
	}
	if (command.kind == Command::Kind::MakeProgram) {
		return _context->gpu().makeProgram();
	}
	if (command.kind == Command::Kind::FreeProgram) {
		return _context->gpu().freeProgram(command.number).then([]() { return uint64{0}; });
	}
	if (command.kind == Command::Kind::MakeQueue) {
		return _context->gpu().makeQueue(command.isOutOfOrder);
	}
	if (command.kind == Command::Kind::FreeQueue) {
		return _context->gpu().freeQueue(command.number).then([]() { return uint64{0}; });
	}
	if (!_context->destroy()) {
		return errorFor(EndReason::Closed);
	}

	return Ok(uint64{0});
}


gpud::Result<CtlFile::size_type>
CtlFile::write(size_type, MemoryView src) {
	auto const text = StringView{
		reinterpret_cast<char const*>(src.dataAddress()),
		static_cast<StringView::size_type>(std::min(src.size(), MemoryView::size_type{Command::MaxSize + 1}))};
	auto done = parseCommand(text).then([this](Command const& command) { return perform(command); });
	if (!done) {
		_context->noteError(done.getError());
		return refuse(done.moveError(), src.size());
	}
	if (auto const number = *done; number != 0) {
		reply("ok {}\n", number);
	} else {
		reply("ok\n");
	}

	return Ok(size_type{src.size()});
}
