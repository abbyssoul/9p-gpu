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
 * 9p-gpud: an open buffer
 *	@file		memFile.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_MEMFILE_HPP
#define GPUD_MEMFILE_HPP

#include "context.hpp"

#include <kasofs/fs.hpp>

#include <memory>


namespace gpud {

/**
 * An open "mem/<bid>": its bytes are those of a buffer on the GPU. Nothing is allocated for a transfer.
 *
 * Transfers wait for the worker, so they are not for the thread of the server.
 *
 * This does not keep the context alive: otherwise a program that forgets such a file would keep a place for it. Once
 * nobody else has the context, and after "destroy", transfers fail with ECANCELED.
 */
class MemFile final : public kasofs::SharedContent {
public:
	MemFile(std::weak_ptr<Context> context, BufferId buffer) noexcept
		: _context{Solace::mv(context)}
		, _buffer{buffer} {}

	auto read(size_type offset, Solace::MutableMemoryView dest) -> Result<size_type> override;
	auto write(size_type offset, Solace::MemoryView src) -> Result<size_type> override;

	/// A write is done when it is answered, so there is nothing left to do.
	auto sync() -> Result<void> override;

private:
	std::weak_ptr<Context> const _context;
	BufferId const				 _buffer;
};


/// An open "prog/<pid>/source": the worker has its bytes too. All that is said of MemFile holds.
class SourceFile final : public kasofs::SharedContent {
public:
	SourceFile(std::weak_ptr<Context> context, ProgramId program) noexcept
		: _context{Solace::mv(context)}
		, _program{program} {}

	auto read(size_type offset, Solace::MutableMemoryView dest) -> Result<size_type> override;
	auto write(size_type offset, Solace::MemoryView src) -> Result<size_type> override;
	auto sync() -> Result<void> override;

	/// Make it empty. This does not wait, so the thread of the server can do it.
	auto clear() noexcept -> Result<void>;

private:
	std::weak_ptr<Context> const _context;
	ProgramId const				 _program;
};

}  // End of namespace gpud
#endif  // GPUD_MEMFILE_HPP
