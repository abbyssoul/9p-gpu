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
 * 9p-gpud: commands of "ctl"
 *	@file		command.hpp
 *	@brief		What a client can write to "ctl", and how text becomes that.
 ******************************************************************************/
#pragma once
#ifndef GPUD_COMMAND_HPP
#define GPUD_COMMAND_HPP

#include "gpuContext.hpp"

#include <solace/stringView.hpp>
#include <solace/types.hpp>


namespace gpud {

/// A command for a context.
struct Command {
	enum class Kind : Solace::byte {
		Allocate,  //!< "alloc <bytes> [rw|ro|wo]"
		Free,  //!< "free <buffer>"
		Destroy,  //!< "destroy"
	};

	/// Most bytes of a command, with its newline.
	static constexpr size_t MaxSize = 256;

	Kind		   kind{Kind::Destroy};
	Solace::uint64 number{0};  //!< Bytes to allocate, or the buffer to free: any number, as the context checks it
	BufferAccess   access{BufferAccess::ReadWrite};

	friend bool operator== (Command const&, Command const&) noexcept = default;
};


/**
 * Parse what was written at once: one command, with or without a newline. Nothing is ignored: if there is more than one
 * command, or a word too many, it is an error.
 * @return INVAL otherwise. Its tag says why, in words for people.
 */
auto parseCommand(Solace::StringView text) noexcept -> Result<Command>;

}  // End of namespace gpud
#endif  // GPUD_COMMAND_HPP
