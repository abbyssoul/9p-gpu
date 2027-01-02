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
 * 9p-gpud: commands of "ctl", for a context and for its queue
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
		MakeProgram,  //!< "prog"
		FreeProgram,  //!< "free-prog <program>"
		MakeQueue,  //!< "queue [in-order|out-of-order]"
		FreeQueue,  //!< "free-queue <queue>"
	};

	/// Most bytes of a command, with its newline.
	static constexpr size_t MaxSize = 256;

	Kind		   kind{Kind::Destroy};
	Solace::uint64 number{0};  //!< Bytes to allocate, or what to free: any number, as the context checks it
	BufferAccess   access{BufferAccess::ReadWrite};
	bool		   isOutOfOrder{false};  //!< Of a queue

	friend bool operator== (Command const&, Command const&) noexcept = default;
};


/**
 * Parse what was written at once: one command, with or without a newline. Nothing is ignored: if there is more than one
 * command, or a word too many, it is an error.
 * @return INVAL otherwise. Its tag says why, in words for people.
 */
auto parseCommand(Solace::StringView text) noexcept -> Result<Command>;


/// A command for a queue.
struct QueueCommand {
	enum class Kind : Solace::byte {
		Dispatch,  //!< "dispatch <pid> <kernel> <sizes> [--offset <numbers>] [--local <numbers>] [--args <specs>]"
		Reset,  //!< "reset"
		Cancel,  //!< "cancel"
	};

	/// Most bytes of a command, with its newline. That is enough for as many arguments as a kernel can have.
	static constexpr size_t MaxSize = 4096;

	Kind	  kind{Kind::Reset};
	KernelRun kernel{};  //!< To run. Only the context knows whether its program, kernel and buffers exist
};


/**
 * The same for "ctl" of a queue, with one more rule: "dispatch" has to end with a newline. Shells and dd divide long
 * text into several writes, and a part can look like a command, with its last number cut off.
 * @return INVAL. The tag says why, in words for people.
 */
auto parseQueueCommand(Solace::StringView text) noexcept -> Result<QueueCommand>;


/// How to build a program: "format=<opencl-c|spirv> [options=<the rest of the line>]".
struct BuildCommand {
	/// Most bytes, with the newline. Options can have 2048 of them.
	static constexpr size_t MaxSize = 2048;

	BuildFormat		   format{BuildFormat::OpenClC};
	Solace::StringView options{};  //!< A view of the text that was parsed
};


/// The same for "build" of a program.
auto parseBuildCommand(Solace::StringView text) noexcept -> Result<BuildCommand>;

}  // End of namespace gpud
#endif  // GPUD_COMMAND_HPP
