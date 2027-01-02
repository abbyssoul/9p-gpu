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
#include "queueFile.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>

using namespace Solace;
using namespace gpud;


gpud::Result<uint64>
QueueFile::perform(Context& context, QueueCommand const& command) {
	auto& gpu = context.gpu();
	if (auto const reason = gpu.reason(); reason != EndReason::None) {  // That is worse than a broken queue
		return errorFor(reason);
	}
	if (command.kind == QueueCommand::Kind::Reset) {
		context.waits().resetQueue();
		return Ok(gpu.lastCommand() + 1);
	}

	return gpu.run(command.kernel, 0);
}


gpud::Result<QueueFile::size_type>
QueueFile::write(size_type, MemoryView src) {
	auto const context = _context.lock();
	if (!context) {
		return refuse(errorFor(EndReason::Closed), src.size());
	}

	auto const text = StringView{
		reinterpret_cast<char const*>(src.dataAddress()),
		static_cast<StringView::size_type>(std::min(src.size(), MemoryView::size_type{QueueCommand::MaxSize + 1}))};
	auto	   command	= parseQueueCommand(text);
	auto const isReset	= command && (*command).kind == QueueCommand::Kind::Reset;
	auto&	   waits	= context->waits();
	auto const isActive = context->gpu().reason() == EndReason::None;
	if (isActive && !isReset && waits.isQueueBroken()) {  // "last-error" keeps the reason of that
		return refuse(makeError(SystemErrors::CANCELED, "the queue is broken, and needs a reset"), src.size());
	}

	auto done = command.then([&](QueueCommand const& parsed) { return perform(*context, parsed); });
	if (!done) {
		context->noteError(done.getError());
		if (!isReadable()) {
			waits.breakQueue(done.getError().value());
		}
		return refuse(done.moveError(), src.size());
	}
	reply("ok {}\n", *done);

	return Ok(size_type{src.size()});
}
