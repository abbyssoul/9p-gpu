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
 * 9p-gpud: commands for a queue
 *	@file		queueFile.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_QUEUEFILE_HPP
#define GPUD_QUEUEFILE_HPP

#include "command.hpp"
#include "context.hpp"
#include "replyFile.hpp"

#include <memory>


namespace gpud {

/**
 * An open "ctl" of the queue. "dispatch" waits until the worker has accepted the kernel, and not until it has run.
 *
 * If a command fails and nobody can read the reply, the queue is broken: the program may not have noticed, and what it
 * does next can need the results. Any command counts, as one that is not understood can have been a "dispatch".
 *
 * Like MemFile, this does not keep the context alive.
 */
class QueueFile final : public ReplyFile {
public:
	/// @param isReadable Whether somebody can read replies.
	QueueFile(std::weak_ptr<Context> context, bool isReadable) noexcept
		: ReplyFile{isReadable}
		, _context{Solace::mv(context)} {}

	/// Do a command, whatever the offset.
	auto write(size_type offset, Solace::MemoryView src) -> Result<size_type> override;

private:
	/// @return Number of the command that was accepted, or that the next one will have.
	static auto perform(Context& context, QueueCommand const& command) -> Result<Solace::uint64>;

	std::weak_ptr<Context> const _context;
};

}  // End of namespace gpud
#endif  // GPUD_QUEUEFILE_HPP
