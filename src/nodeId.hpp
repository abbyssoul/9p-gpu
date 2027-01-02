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
 * 9p-gpud: numbers of files
 *	@file		nodeId.hpp
 *	@brief		What a file of a share is, as one number: the "fileId" of its inode.
 ******************************************************************************/
#pragma once
#ifndef GPUD_NODEID_HPP
#define GPUD_NODEID_HPP

#include <solace/assert.hpp>
#include <solace/optional.hpp>
#include <solace/types.hpp>


namespace gpud {

/// What a file is. Clients see these numbers in a qid, so they do not change.
enum class NodeKind : Solace::byte {
	ShareRoot = 1,
	Version,
	Info,
	Stats,
	Clone,
	CtxDir,
	CtxRoot,  //!< The first one that belongs to a context
	CtxCtl,
	CtxStatus,
	MemDir,
	MemBuf,
	ProgDir,
	ProgRoot,
	ProgSource,
	ProgBuild,
	ProgLog,
	QueueDir,
	QueueRoot,
	QueueCtl,
	QueueSubmit,
	QueueFence,
	QueueEvents,
	ProgKernels,  //!< Of a program too
};

constexpr bool
isOfProgram(NodeKind kind) noexcept {
	return (kind >= NodeKind::ProgRoot && kind <= NodeKind::ProgLog) || kind == NodeKind::ProgKernels;
}

constexpr bool
isOfQueue(NodeKind kind) noexcept {
	return kind >= NodeKind::QueueRoot && kind <= NodeKind::QueueEvents;
}


/**
 * A file of a share: its kind, the context it belongs to, and its buffer, program or queue. As one number, it has 56
 * bits, as libapsio needs the others, and is never 0, which means "none" there.
 */
struct NodeId {
	static constexpr Solace::uint32 ItemBits	= 25;
	static constexpr Solace::uint32 ContextBits = 26;
	static constexpr Solace::uint32 KindBits	= 5;

	static constexpr Solace::uint32 MaxItem	   = (1U << ItemBits) - 1;
	static constexpr Solace::uint32 MaxContext = (1U << ContextBits) - 1;

	NodeKind	   kind{NodeKind::ShareRoot};
	Solace::uint32 context{0};  //!< From 1, or 0 for files of the share itself
	Solace::uint32 item{0};  //!< Of a buffer or program from 1, of a queue from 0. Otherwise 0

	/// Whether there can be such a file.
	constexpr bool isValid() const noexcept {
		if (kind < NodeKind::ShareRoot || kind > NodeKind::ProgKernels) {
			return false;
		}
		if (kind < NodeKind::CtxRoot) {
			return context == 0 && item == 0;
		}
		if (context == 0 || context > MaxContext) {
			return false;
		}
		if (isOfQueue(kind)) {  // The queue 0 is there from the start
			return item <= MaxItem;
		}
		if (kind == NodeKind::MemBuf || isOfProgram(kind)) {
			return item > 0 && item <= MaxItem;
		}
		return item == 0;
	}

	/// It has to be valid: a number that is too large would be that of another file.
	constexpr Solace::uint64 toFileId() const {
		if (!isValid()) {
			Solace::assertFail("There is no such file");
		}
		return (Solace::uint64{static_cast<Solace::byte>(kind)} << (ContextBits + ItemBits)) |
			   (Solace::uint64{context} << ItemBits) | item;
	}

	/// @return None if no file has this number.
	static constexpr Solace::Optional<NodeId> fromFileId(Solace::uint64 fileId) noexcept {
		if (fileId >> (KindBits + ContextBits + ItemBits) != 0) {
			return Solace::none;
		}
		auto const id = NodeId{
			.kind	 = static_cast<NodeKind>(fileId >> (ContextBits + ItemBits)),
			.context = static_cast<Solace::uint32>((fileId >> ItemBits) & MaxContext),
			.item	 = static_cast<Solace::uint32>(fileId & MaxItem),
		};
		if (!id.isValid()) {
			return Solace::none;
		}

		return id;
	}

	friend constexpr bool operator== (NodeId const&, NodeId const&) noexcept = default;
};

static_assert(NodeId::KindBits + NodeId::ContextBits + NodeId::ItemBits == 56, "libapsio has the other 8 of a qid");
static_assert(static_cast<Solace::uint32>(NodeKind::QueueEvents) < 1U << NodeId::KindBits);

}  // End of namespace gpud
#endif  // GPUD_NODEID_HPP
