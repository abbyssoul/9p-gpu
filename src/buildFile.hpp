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
 * 9p-gpud: the file that builds a program
 *	@file		buildFile.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_BUILDFILE_HPP
#define GPUD_BUILDFILE_HPP

#include "context.hpp"
#include "replyFile.hpp"

#include <memory>


namespace gpud {

/**
 * An open "build": each write is one line that says how to build, and waits until that is done. If nobody can read the
 * reply, a write fails if the compiler has refused the source.
 *
 * Like MemFile, this does not keep the context alive.
 */
class BuildFile final : public ReplyFile {
public:
	/// @param isReadable Whether somebody can read replies.
	BuildFile(std::weak_ptr<Context> context, ProgramId program, bool isReadable) noexcept
		: ReplyFile{isReadable}
		, _context{Solace::mv(context)}
		, _program{program} {}

	/// Build, whatever the offset.
	auto write(size_type offset, Solace::MemoryView src) -> Result<size_type> override;

private:
	std::weak_ptr<Context> const _context;
	ProgramId const				 _program;
};

}  // End of namespace gpud
#endif  // GPUD_BUILDFILE_HPP
