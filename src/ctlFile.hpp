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

#include <kasofs/fs.hpp>

#include <array>
#include <format>
#include <memory>
#include <mutex>


namespace gpud {

/**
 * An open "ctl": each write is a command for its context, and the reply is what this file has to read then. Nothing is
 * allocated for that.
 *
 * Commands can wait for the worker, so writes are not for the thread of the server. Reads are: they never wait for a
 * command. If commands overlap, the reply is that of the one that was done last.
 */
class CtlFile final : public kasofs::SharedContent {
public:
	/// @param isReadable Whether somebody can read replies. If not, a command that fails fails its write.
	CtlFile(std::shared_ptr<Context> context, bool isReadable) noexcept
		: _context{Solace::mv(context)}
		, _isReadable{isReadable} {}

	/// Do a command, whatever the offset.
	auto write(size_type offset, Solace::MemoryView src) -> Result<size_type> override;

	/// Take what was not read of the reply yet, whatever the offset: a shell moves one position by reads and writes.
	auto read(size_type offset, Solace::MutableMemoryView dest) -> Result<size_type> override;
	auto sync() -> Result<void> override;

	/// The same as read.
	size_type takeReply(Solace::MutableMemoryView dest) noexcept;

private:
	/// Most bytes of a reply, with its newline.
	static constexpr size_t MaxReply = 256;

	/// @return Number of the buffer that was made, or 0.
	auto perform(Command const& command) -> Result<BufferId>;

	template <typename... Args>
	void reply(std::format_string<Args const&...> format, Args const&... args) noexcept;

	std::shared_ptr<Context> const _context;
	bool const					   _isReadable;

	/// Nobody waits while holding it.
	std::mutex				   _mutex{};
	std::array<char, MaxReply> _reply{};
	size_t					   _size{0};
	size_t					   _taken{0};
};

}  // End of namespace gpud
#endif  // GPUD_CTLFILE_HPP
