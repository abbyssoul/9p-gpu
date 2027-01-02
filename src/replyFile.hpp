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
 * 9p-gpud: what both files "ctl" have in common
 *	@file		replyFile.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_REPLYFILE_HPP
#define GPUD_REPLYFILE_HPP

#include "gpuContext.hpp"

#include <kasofs/fs.hpp>

#include <array>
#include <format>
#include <mutex>


namespace gpud {

/**
 * An open file for commands: each write is one, and the reply is what this file has to read then. Nothing is allocated
 * for that.
 *
 * Commands can wait for the worker, so writes are not for the thread of the server. Reads are: they never wait for a
 * command. If commands overlap, the reply is that of the one that was done last.
 */
class ReplyFile : public kasofs::SharedContent {
public:
	/// Take what was not read of the reply yet, whatever the offset: a shell moves one position by reads and writes.
	auto read(size_type offset, Solace::MutableMemoryView dest) -> Result<size_type> final;
	auto sync() -> Result<void> final;

	/// The same as read.
	size_type takeReply(Solace::MutableMemoryView dest) noexcept;

	/// Whether there was a command.
	bool hasReplied() noexcept {
		auto const lock = std::lock_guard{_mutex};
		return _size > 0;
	}

protected:
	/// @param isReadable Whether somebody can read replies.
	explicit ReplyFile(bool isReadable) noexcept
		: _isReadable{isReadable} {}

	bool isReadable() const noexcept { return _isReadable; }

	template <typename... Args>
	void reply(std::format_string<Args const&...> format, Args const&... args) noexcept {
		auto const lock = std::lock_guard{_mutex};
		auto const end	= std::format_to_n(_reply.data(), _reply.size(), format, args...).out;
		_size			= static_cast<size_t>(end - _reply.data());
		_taken			= 0;
	}

	/// Tell why a command of this size has failed: with the reply, or by failing its write if nobody can read that.
	auto refuse(Solace::Error&& error, size_type size) noexcept -> Result<size_type>;

private:
	/// Most bytes of a reply, with its newline.
	static constexpr size_t MaxReply = 256;

	bool const _isReadable;

	/// Nobody waits while holding it.
	std::mutex				   _mutex{};
	std::array<char, MaxReply> _reply{};
	size_t					   _size{0};
	size_t					   _taken{0};
};

}  // End of namespace gpud
#endif  // GPUD_REPLYFILE_HPP
