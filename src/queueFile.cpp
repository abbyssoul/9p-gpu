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
QueueFile::perform(Context& context, QueueCommand const& command) const {
	auto& gpu = context.gpu();
	if (command.kind == QueueCommand::Kind::Reset) {
		return gpu.resetQueue(_queue);
	}
	if (command.kind == QueueCommand::Kind::Dispatch) {
		return gpu.run(command.kernel, 0, _queue);
	}
	if (auto const reason = gpu.reason(); reason != EndReason::None) {
		return errorFor(reason);
	}
	if (!gpu.queueInfo(_queue)) {
		return makeError(GenericError::NOENT, "there is no such queue");
	}
	context.waits().cancel(_queue);

	return Ok(uint64{0});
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
	auto&	   gpu		= context->gpu();
	auto	   command	= parseQueueCommand(text);
	auto const isRun	= !command || (*command).kind == QueueCommand::Kind::Dispatch;
	auto const isActive = gpu.reason() == EndReason::None;
	auto const before	= gpu.queueInfo(_queue);
	if (isActive && isRun && before && (*before).error != 0) {  // "last-error" keeps the reason of that
		return refuse(makeError(SystemErrors::CANCELED, "the queue is broken, and needs a reset"), src.size());
	}

	auto done = command.then([&](QueueCommand const& parsed) { return perform(*context, parsed); });
	if (!done) {
		context->noteError(done.getError());
		if (!isReadable()) {
			gpu.breakQueue(_queue, done.getError().value());
		}
		return refuse(done.moveError(), src.size());
	}
	if (auto const number = *done; number != 0) {
		reply("ok {}\n", number);
	} else {
		reply("ok\n");
	}

	return Ok(size_type{src.size()});
}


gpud::Result<SubmitFile::size_type>
SubmitFile::read(size_type, MutableMemoryView) {
	return makeError(SystemErrors::OPNOTSUPP, "submit");
}


gpud::Result<SubmitFile::size_type>
SubmitFile::write(size_type, MemoryView src) {
	auto const context = _context.lock();
	if (!context) {
		return errorFor(EndReason::Closed);
	}

	auto const before	= context->gpu().queueInfo(_queue);
	auto	   accepted = context->gpu().submit(_queue, src, 0);
	if (!accepted) {
		if (!before || (*before).error == 0) {  // "last-error" keeps why the queue was broken
			context->noteError(accepted.getError());
		}
		return accepted.moveError();
	}

	return Ok(size_type{src.size()});
}


gpud::Result<void>
SubmitFile::sync() {
	return Ok();
}
