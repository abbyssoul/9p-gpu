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
#include "buildFile.hpp"
#include "queueFile.hpp"

#include "command.hpp"

#include <algorithm>

using namespace Solace;
using namespace gpud;


gpud::Result<BuildFile::size_type>
BuildFile::write(size_type, MemoryView src) {
	auto const context = _context.lock();
	if (!context) {
		return refuse(errorFor(EndReason::Closed), src.size());
	}

	auto const text = StringView{
		reinterpret_cast<char const*>(src.dataAddress()),
		static_cast<StringView::size_type>(std::min(src.size(), MemoryView::size_type{BuildCommand::MaxSize + 1}))};
	auto done = parseBuildCommand(text).then(
		[&](BuildCommand const& command) { return context->gpu().build(_program, command.format, command.options); });
	if (!done) {
		context->noteError(done.getError());
		return refuse(done.moveError(), src.size());
	}
	reply("ok\n");

	return Ok(size_type{src.size()});
}
