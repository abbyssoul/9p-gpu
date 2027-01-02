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
 * 9p-gpud: an open "ctl"
 *	@file		ctlFile.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_CTLFILE_HPP
#define GPUD_CTLFILE_HPP

#include "command.hpp"
#include "context.hpp"
#include "replyFile.hpp"

#include <memory>


namespace gpud {

/// An open "ctl" of a context.
class CtlFile final : public ReplyFile {
public:
	/// @param isReadable Whether somebody can read replies. If not, a command that fails fails its write.
	CtlFile(std::shared_ptr<Context> context, bool isReadable) noexcept
		: ReplyFile{isReadable}
		, _context{Solace::mv(context)} {}

	/// Do a command, whatever the offset.
	auto write(size_type offset, Solace::MemoryView src) -> Result<size_type> override;

private:
	/// @return Number of the buffer or program that was made, or 0.
	auto perform(Command const& command) -> Result<Solace::uint64>;

	std::shared_ptr<Context> const _context;
};

}  // End of namespace gpud
#endif  // GPUD_CTLFILE_HPP
