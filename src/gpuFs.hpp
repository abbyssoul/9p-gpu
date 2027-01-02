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
 * 9p-gpud: the files of a share
 *	@file		gpuFs.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_GPUFS_HPP
#define GPUD_GPUFS_HPP

#include "gpuContext.hpp"
#include "nodeId.hpp"
#include "supervisor.hpp"

#include <kasofs/treeFilesystem.hpp>

#include <memory>
#include <string>


namespace gpud {

/**
 * The tree of a share: a GPU as files, see docs/filesystem-spec.md. All functions are for the thread of the server, and
 * only look at tables in memory. What can wait for a worker is a TreeTask or SharedContent, for other threads, or a
 * FileWait, for none.
 */
class GpuFS final : public kasofs::TreeFilesystem {
	struct PassKey {
		explicit PassKey() = default;
	};

public:
	struct Settings {
		std::string	   backend{};
		Solace::uint16 device{0};
		DeviceMemory   memory{};  //!< What a worker has told of the device
		std::string	   deviceText{};  //!< More of that, see GpuContext::deviceText
		Solace::uint64 vramLimit{0};  //!< For the buffers of all contexts
		Solace::uint64 vramPerContext{0};  //!< For those of each context, or 0 if only the other limit counts
		Solace::uint32 maxContexts{16};
		Solace::uint32 maxBuffers{256};  //!< Of each context
		Solace::uint32 maxPrograms{64};  //!< The same
		Solace::uint32 maxQueues{4};
		Solace::uint64 sharedBytes{worker::PlaceSize};  //!< Of each context
		kasofs::User   owner{0, 0};
		Solace::uint32 lastContext{NodeId::MaxContext};  //!< After it, no more can be made, as files have such numbers
	};

	/// @param supervisor Has to outlive the driver, and all that was opened with it.
	static auto make(Supervisor& supervisor, Settings settings) -> Result<std::unique_ptr<GpuFS>>;

	struct Tables;

	GpuFS(PassKey, std::shared_ptr<Tables> tables) noexcept;
	~GpuFS() override;

	kasofs::FilePermissions defaultFilePermissions(NodeType type) const noexcept override;

	auto createNode(NodeType type, kasofs::User owner, kasofs::FilePermissions perms) -> Result<kasofs::INode> override;
	auto destroyNode(kasofs::INode& node) -> Result<void> override;

	auto open(kasofs::INode& node, kasofs::Permissions op) -> Result<OpenFID> override;
	auto read(OpenFID fid, kasofs::INode& node, size_type offset, Solace::MutableMemoryView dest)
		-> Result<size_type> override;
	auto write(OpenFID fid, kasofs::INode& node, size_type offset, Solace::MemoryView src)
		-> Result<size_type> override;
	auto seek(OpenFID fid, kasofs::INode& node, size_type offset, SeekDirection direction)
		-> Result<size_type> override;
	auto close(OpenFID fid, kasofs::INode& node) -> Result<void> override;
	auto truncate(OpenFID fid, kasofs::INode& node, size_type size) -> Result<void> override;
	auto sync(OpenFID fid, kasofs::INode& node) -> Result<void> override;
	auto readAtOnce(OpenFID fid, size_type offset, Solace::MutableMemoryView dest)
		-> Result<Solace::Optional<size_type>> override;

	auto share(OpenFID fid) -> Result<std::shared_ptr<kasofs::SharedContent>> override;

	auto wait(OpenFID fid, kasofs::WaitKind kind) -> Result<std::unique_ptr<kasofs::FileWait>> override;
	void takeReady() noexcept override;
	int	 readyDescriptor() const noexcept override;

	/// Only "fence" can be watched: others do not notice what changes them.
	auto watch(kasofs::INode const& node) -> Result<void> override;
	void unwatch(kasofs::INode const& node) noexcept override;
	void takeChanges(ChangeVisitor const& visitor) override;
	int	 changesDescriptor() const noexcept override;

	auto root() -> Result<kasofs::INode> override;
	bool userCan(kasofs::User user, kasofs::INode const& node, kasofs::Permissions op) const noexcept override;
	auto stat(kasofs::INode const& node) noexcept -> Result<kasofs::INode> override;
	auto lookup(kasofs::INode const& dir, Solace::StringView name) -> Result<kasofs::INode> override;
	auto readDirectory(kasofs::INode const& dir, Solace::uint64 offset, kasofs::EntryDetail detail,
					   EntryVisitor const& visitor) -> Result<void> override;
	auto setAttributes(kasofs::INode const& node, kasofs::INode const& wanted) -> Result<void> override;
	auto space(kasofs::INode const& node) -> Result<Space> override;
	auto prepare(kasofs::TreeRequest const& request) -> Result<std::unique_ptr<kasofs::TreeTask>> override;

	auto createFile(kasofs::INode const& dir, Solace::StringView name, kasofs::FilePermissions perms,
					kasofs::Permissions op) -> Result<NewFile> override;
	auto createDirectory(kasofs::INode const& dir, Solace::StringView name, kasofs::FilePermissions perms)
		-> Result<kasofs::INode> override;
	auto createSymlink(kasofs::INode const& dir, Solace::StringView name, Solace::StringView target)
		-> Result<kasofs::INode> override;
	auto readSymlink(kasofs::INode const& node, Solace::MutableMemoryView dest) -> Result<size_type> override;
	auto link(kasofs::INode const& dir, Solace::StringView name, kasofs::INode const& target) -> Result<void> override;
	auto remove(kasofs::INode const& dir, Solace::StringView name) -> Result<void> override;
	auto rename(kasofs::INode const& fromDir, Solace::StringView from, kasofs::INode const& toDir,
				Solace::StringView to, bool replaces) -> Result<void> override;

private:
	std::shared_ptr<Tables> const _tables;
};

}  // End of namespace gpud
#endif  // GPUD_GPUFS_HPP
