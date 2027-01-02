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
#include "gpuFs.hpp"

#include "buildFile.hpp"
#include "context.hpp"
#include "contextWaits.hpp"
#include "ctlFile.hpp"
#include "memFile.hpp"
#include "queueFile.hpp"
#include "shareQuota.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <format>
#include <iterator>
#include <map>
#include <new>
#include <unordered_map>
#include <utility>

#include <time.h>

using namespace Solace;
using namespace gpud;

using kasofs::FilePermissions;
using kasofs::FileWait;
using kasofs::INode;
using kasofs::Permissions;
using kasofs::TreeRequest;
using kasofs::TreeTask;
using kasofs::User;


namespace {

/// The version of docs/filesystem-spec.md.
constexpr StringLiteral VersionText{"9p-gpu 1\n"};

struct Attributes {
	kasofs::NodeKind kind;
	uint32			 permissions;
};

/// All can open them: only one user gets in, whose number means nothing on the computers of clients. The mount there
/// decides who may use it.
Attributes
attributesOf(gpud::NodeKind kind) noexcept {
	using enum gpud::NodeKind;
	if (kind == ShareRoot || kind == CtxDir || kind == CtxRoot || kind == MemDir || kind == ProgDir ||
		kind == ProgRoot || kind == QueueDir || kind == QueueRoot) {
		return {kasofs::NodeKind::Directory, 0555};
	}
	if (kind == Clone || kind == CtxCtl || kind == MemBuf || kind == ProgSource || kind == ProgBuild ||
		kind == QueueCtl) {
		return {kasofs::NodeKind::File, 0666};
	}
	if (kind == QueueSubmit) {
		return {kasofs::NodeKind::File, 0222};
	}

	return {kasofs::NodeKind::File, 0444};
}

struct NamedKind {
	StringLiteral  name;
	gpud::NodeKind kind;
};

/// In this order, they are also listed.
constexpr NamedKind ShareEntries[] = {
	{"version", gpud::NodeKind::Version}, {"info", gpud::NodeKind::Info},  {"stats", gpud::NodeKind::Stats},
	{"clone", gpud::NodeKind::Clone},	  {"ctx", gpud::NodeKind::CtxDir},
};

constexpr NamedKind ContextEntries[] = {
	{"ctl", gpud::NodeKind::CtxCtl},   {"status", gpud::NodeKind::CtxStatus}, {"mem", gpud::NodeKind::MemDir},
	{"prog", gpud::NodeKind::ProgDir}, {"queue", gpud::NodeKind::QueueDir},
};

constexpr NamedKind ProgramEntries[] = {
	{"source", gpud::NodeKind::ProgSource},
	{"build", gpud::NodeKind::ProgBuild},
	{"log", gpud::NodeKind::ProgLog},
};

constexpr bool
isOfProgram(gpud::NodeKind kind) noexcept {
	return kind >= gpud::NodeKind::ProgRoot && kind <= gpud::NodeKind::ProgLog;
}

constexpr NamedKind QueueEntries[] = {
	{"ctl", gpud::NodeKind::QueueCtl},
	{"submit", gpud::NodeKind::QueueSubmit},
	{"fence", gpud::NodeKind::QueueFence},
	{"events", gpud::NodeKind::QueueEvents},
};

constexpr bool
isOfQueue(gpud::NodeKind kind) noexcept {
	return kind >= gpud::NodeKind::QueueRoot && kind <= gpud::NodeKind::QueueEvents;
}


/// A number as it is listed. With zeros before it, it would be another name for the same file.
Optional<uint32>
parseNumber(StringView name) noexcept {
	auto			  number = uint32{0};
	auto const* const end	 = name.data() + name.size();
	auto const [ptr, error]	 = std::from_chars(name.data(), end, number);
	if (error != std::errc{} || ptr != end || name.startsWith('0')) {
		return none;
	}

	return number;
}

/// The name of a context or buffer. It has to exist as long as its view.
class NumberName final {
public:
	explicit NumberName(uint32 number) noexcept
		: _end{std::to_chars(_digits.data(), _digits.data() + _digits.size(), number).ptr} {}

	NumberName(NumberName const&)			  = delete;
	NumberName& operator= (NumberName const&) = delete;

	StringView view() const noexcept {
		return {_digits.data(), static_cast<StringView::size_type>(_end - _digits.data())};
	}

private:
	std::array<char, 10> _digits{};
	char const*			 _end;
};

/// Others would mislead the client, such as EMFILE: it is not the client that has too many files.
Error
asStartError(Error&& error) noexcept {
	auto const isKnown = error == makeError(GenericError::NOMEM, "") || error == makeError(GenericError::AGAIN, "") ||
						 error == makeError(SystemErrors::CANCELED, "");
	return isKnown ? mv(error) : makeError(GenericError::IO, "clone");
}

auto
notSupported(StringLiteral tag) noexcept {
	return makeError(SystemErrors::OPNOTSUPP, tag);
}


/// An open file.
struct OpenFile {
	gpud::NodeId				 id;
	std::shared_ptr<Context>	 context{};  //!< If it keeps one alive
	std::string					 text{};  //!< As of when it was opened
	std::shared_ptr<ReplyFile>	 ctl{};  //!< If it is one, of a context or queue: this has its replies
	std::shared_ptr<MemFile>	 mem{};  //!< If it is a buffer
	std::shared_ptr<SourceFile>	 source{};  //!< If it is one of a program
	std::weak_ptr<Context>		 queue{};  //!< If it is a file of a queue
	std::shared_ptr<SubmitFile>	 submit{};  //!< If it is one
	std::shared_ptr<EventReader> events{};  //!< The same

	/// Whether it keeps the context alive.
	bool isLease() const noexcept { return id.kind == gpud::NodeKind::Clone || id.kind == gpud::NodeKind::CtxCtl; }

	bool isDirectory() const noexcept { return attributesOf(id.kind).kind == kasofs::NodeKind::Directory; }
};

}  // anonymous namespace


/**
 * All that the driver has. Tasks refer to this, as they can outlive the driver. Only the thread of the server uses it,
 * but for what is constant, and the quotas.
 */
struct GpuFS::Tables final {
	Tables(Supervisor& theSupervisor, Settings&& theSettings, std::shared_ptr<ReadyWaits> ready)
		: supervisor{theSupervisor}
		, settings{mv(theSettings)}
		, vramPerContext{settings.vramPerContext != 0 ? settings.vramPerContext : settings.vramLimit}
		, readyWaits{mv(ready)}
		, quota{std::make_shared<ShareQuota>(settings.maxContexts, settings.vramLimit)}
		, leases{std::make_shared<ShareQuota>(settings.maxContexts, 0)}
		, info{std::format("schema-version: 1\n"
						   "backend: {}\n"
						   "{}"
						   "vram-total-bytes: {}\n"
						   "vram-limit-bytes: {}\n"
						   "vram-per-context-bytes: {}\n"
						   "max-alloc-bytes: {}\n"
						   "max-contexts: {}\n"
						   "max-batch-bytes: {}\n"
						   "kernel-timeout-ms: {}\n",
						   settings.backend, settings.deviceText, settings.memory.total, settings.vramLimit,
						   vramPerContext, std::min(settings.memory.largestBuffer, vramPerContext),
						   settings.maxContexts, uint32{BatchReader::MaxBytes}, supervisor.limits().command.count())} {}

	/// @return None if it is gone, or is hidden.
	std::shared_ptr<Context> find(uint32 number) const noexcept {
		auto const found = contexts.find(number);
		return found != contexts.end() && !found->second->isDestroyed() ? found->second : std::shared_ptr<Context>{};
	}

	/// Attributes of a file. One of a context that is gone has no links, and a buffer that was freed neither.
	INode describe(gpud::NodeId id) const noexcept {
		auto const attributes = attributesOf(id.kind);
		auto const context	  = id.context != 0 ? find(id.context) : std::shared_ptr<Context>{};
		auto	   node		  = INode{0, settings.owner, FilePermissions{attributes.permissions}};
		node.kind			  = attributes.kind;
		node.fileId			  = id.toFileId();
		node.nLinks			  = id.context == 0 || context ? 1 : 0;
		node.atime			  = static_cast<uint32>(context ? context->madeAt() : madeAt);
		node.mtime			  = node.atime;
		if (id.kind == gpud::NodeKind::MemBuf) {
			auto const size = context ? context->gpu().bufferSize(id.item) : Optional<uint64>{};
			node.nLinks		= size ? 1 : 0;
			node.dataSize	= size ? *size : 0;
		} else if (isOfProgram(id.kind)) {
			auto const program = context ? context->gpu().programInfo(id.item) : Optional<GpuContext::ProgramInfo>{};
			node.nLinks		   = program ? 1 : 0;
			node.dataSize	   = program && id.kind == gpud::NodeKind::ProgSource ? (*program).sourceSize : 0;
		} else if (isOfQueue(id.kind)) {
			node.nLinks = context && context->gpu().queueInfo(id.item) ? 1 : 0;
		}

		return node;
	}

	/// Content of "stats", now. What is there is counted without contexts that were lost: nothing in them can be used.
	std::string describeStats() const {
		auto active	  = uint32{0};
		auto buffers  = uint64{0};
		auto programs = uint64{0};
		auto queues	  = uint64{0};
		for (auto const& [number, context] : contexts) {
			auto const& gpu = context->gpu();
			if (gpu.reason() == EndReason::None) {
				++active;
				buffers += gpu.bufferCount();
				programs += gpu.programCount();
				queues += gpu.queueCount();
			}
		}

		return std::format("active-contexts: {}\n"
						   "vram-allocated-bytes: {}\n"
						   "vram-limit-bytes: {}\n"
						   "buffers-live: {}\n"
						   "programs-live: {}\n"
						   "queues-live: {}\n"
						   "dispatches-total: {}\n"
						   "bytes-htod-total: {}\n"
						   "bytes-dtoh-total: {}\n"
						   "timeouts-total: {}\n"
						   "contexts-lost-total: {}\n"
						   "workers-stuck: {}\n",
						   active, quota->bytes(), settings.vramLimit, buffers, programs, queues,
						   ShareStats::get(stats->kernels), ShareStats::get(stats->bytesToDevice),
						   ShareStats::get(stats->bytesFromDevice), ShareStats::get(stats->timeouts),
						   ShareStats::get(stats->lostContexts), ShareStats::get(stats->stuckWorkers));
	}

	OpenFile* fileOf(OpenFID fid) noexcept {
		auto const found = files.find(fid);
		return found != files.end() ? &found->second : nullptr;
	}

	/// Keep an open file, and count its lease. @throws std::bad_alloc, and then nothing has changed.
	OpenFID add(OpenFile&& file) {
		do {
			++lastFile;
		} while (lastFile == 0 || files.contains(lastFile));
		auto const isLease = file.isLease();
		auto&	   added   = files.emplace(lastFile, mv(file)).first->second;
		if (isLease) {
			++added.context->leases;
		}

		return lastFile;
	}

	Supervisor&						  supervisor;
	Settings const					  settings;
	uint64 const					  vramPerContext;
	std::shared_ptr<ShareStats> const stats{std::make_shared<ShareStats>()};
	std::shared_ptr<ReadyWaits> const readyWaits;
	std::shared_ptr<ShareQuota> const quota;  //!< Of processes, until they were reaped, and of their buffers
	/// Of contexts that somebody can use. One that was lost has no process, but memory of the host until it is closed.
	std::shared_ptr<ShareQuota> const leases;
	std::string const				  info;
	time_t const					  madeAt{::time(nullptr)};

	std::map<uint32, std::shared_ptr<Context>> contexts{};  // In order, as they are listed
	uint32									   lastContext{0};
	std::unordered_map<OpenFID, OpenFile>	   files{};
	OpenFID									   lastFile{0};
};


namespace {

/// Opens "clone": makes a context.
class CloneTask final : public TreeTask {
public:
	CloneTask(std::shared_ptr<GpuFS::Tables> tables, INode const& node, uint32 number, ShareQuota::Charge&& place,
			  ShareQuota::Charge&& lease) noexcept
		: _tables{mv(tables)}
		, _node{node}
		, _number{number}
		, _place{mv(place)}
		, _lease{mv(lease)} {}

	void run() noexcept override {
		auto const& settings = _tables->settings;
		auto made = Context::make(_tables->supervisor,
								  {
									  .id		  = _number,
									  .backend	  = settings.backend.c_str(),
									  .device	  = settings.device,
									  .maxBytes	  = settings.vramPerContext != 0 ? settings.vramPerContext : ~uint64{0},
									  .maxBuffers = settings.maxBuffers,
									  .maxPrograms = settings.maxPrograms,
									  .maxQueues   = settings.maxQueues,
									  .sharedBytes = settings.sharedBytes,
									  .stats	   = _tables->stats,
								  },
								  _tables->readyWaits, mv(_place), mv(_lease));
		if (made) {
			_context = made.moveResult();
		} else {
			_error = asStartError(made.moveError());
		}
	}

	/// If this is never called, the context ends with this task.
	gpud::Result<Made> take() override {
		if (!_context) {
			return Error{_error};
		}

		try {
			auto file = OpenFile{
				.id		 = {.kind = gpud::NodeKind::Clone},
				.context = _context,
				.text	 = std::to_string(_number) + '\n',
			};
			auto const position = _tables->contexts.emplace(_number, _context).first;
			try {
				return Ok(Made{.node = _node, .fid = _tables->add(mv(file))});
			} catch (std::bad_alloc const&) {
				_tables->contexts.erase(position);
				throw;
			}
		} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "clone"); }
	}

private:
	std::shared_ptr<GpuFS::Tables> const _tables;
	INode const							 _node;
	uint32 const						 _number;
	ShareQuota::Charge					 _place;
	ShareQuota::Charge					 _lease;
	std::shared_ptr<Context>			 _context{};
	Error								 _error{makeError(GenericError::IO, "clone")};
};

}  // anonymous namespace


gpud::Result<std::unique_ptr<GpuFS>>
GpuFS::make(Supervisor& supervisor, Settings settings) {
	auto ready = ReadyWaits::make();
	if (!ready) {
		return ready.moveError();
	}

	return Ok(
		std::make_unique<GpuFS>(PassKey{}, std::make_shared<Tables>(supervisor, mv(settings), ready.moveResult())));
}


GpuFS::GpuFS(PassKey, std::shared_ptr<Tables> tables) noexcept
	: _tables{mv(tables)} {}


GpuFS::~GpuFS() = default;


FilePermissions
GpuFS::defaultFilePermissions(NodeType) const noexcept {
	return FilePermissions{0440};
}


/////////////////////////////////////////////////////////////
/// The tree
/////////////////////////////////////////////////////////////

gpud::Result<INode>
GpuFS::root() {
	return Ok(_tables->describe({.kind = gpud::NodeKind::ShareRoot}));
}


bool
GpuFS::userCan(User user, INode const& node, Permissions op) const noexcept {
	return node.userCan(user, op);
}


/// It does not fail for a file that is gone: somebody can have it open, and then asks for this.
gpud::Result<INode>
GpuFS::stat(INode const& node) noexcept {
	auto const id = NodeId::fromFileId(node.fileId);
	if (!id) {
		return makeError(GenericError::NOENT, "stat");
	}

	return Ok(_tables->describe(*id));
}


gpud::Result<INode>
GpuFS::lookup(INode const& dir, StringView name) {
	auto const maybeDir = NodeId::fromFileId(dir.fileId);
	if (!maybeDir) {
		return makeError(GenericError::NOENT, "lookup");
	}

	auto const inDir  = *maybeDir;
	auto	   found  = Optional<NodeId>{};
	auto const findIn = [&](auto const& entries) {
		auto const entry =
			std::ranges::find_if(entries, [&](auto const& item) noexcept { return name.equals(item.name); });
		if (entry != std::end(entries)) {
			found = NodeId{.kind = entry->kind, .context = inDir.context, .item = inDir.item};
		}
	};
	if (inDir.kind == gpud::NodeKind::ShareRoot) {
		findIn(ShareEntries);
	} else if (inDir.kind == gpud::NodeKind::CtxRoot) {
		findIn(ContextEntries);
	} else if (inDir.kind == gpud::NodeKind::ProgRoot) {
		findIn(ProgramEntries);
	} else if (inDir.kind == gpud::NodeKind::QueueRoot) {
		findIn(QueueEntries);
	} else if (inDir.kind == gpud::NodeKind::CtxDir) {
		if (auto const number = parseNumber(name); number && *number <= NodeId::MaxContext) {
			found = NodeId{.kind = gpud::NodeKind::CtxRoot, .context = *number};
		}
	} else if (inDir.kind == gpud::NodeKind::QueueDir && name.equals("0")) {
		found = NodeId{.kind = gpud::NodeKind::QueueRoot, .context = inDir.context};
	} else if (inDir.kind == gpud::NodeKind::MemDir || inDir.kind == gpud::NodeKind::ProgDir ||
			   inDir.kind == gpud::NodeKind::QueueDir) {
		if (auto const number = parseNumber(name); number && *number <= NodeId::MaxItem) {
			auto const kind = inDir.kind == gpud::NodeKind::MemDir	  ? gpud::NodeKind::MemBuf
							  : inDir.kind == gpud::NodeKind::ProgDir ? gpud::NodeKind::ProgRoot
																	  : gpud::NodeKind::QueueRoot;
			found			= NodeId{.kind = kind, .context = inDir.context, .item = *number};
		}
	} else {
		return makeError(GenericError::NOTDIR, "lookup");
	}

	if (found) {
		if (auto node = _tables->describe(*found); node.nLinks > 0) {
			return Ok(mv(node));
		}
	}

	return makeError(GenericError::NOENT, "lookup");
}


/// Offsets in "ctx", "mem" and "prog" are numbers of what is in them, so that they stay valid when others come and go.
/// In "queue" they are one more, as the first queue is 0.
gpud::Result<void>
GpuFS::readDirectory(INode const& dir, uint64 offset, kasofs::EntryDetail, EntryVisitor const& visitor) {
	auto const maybeDir = NodeId::fromFileId(dir.fileId);
	if (!maybeDir) {
		return makeError(GenericError::NOENT, "readDirectory");
	}

	auto const inDir = *maybeDir;
	auto const list	 = [&](auto const& entries) {
		for (auto i = offset; i < std::size(entries); ++i) {
			auto const& entry = entries[i];
			if (!visitor(entry.name,
						 _tables->describe({.kind = entry.kind, .context = inDir.context, .item = inDir.item}),
						 i + 1)) {
				return;
			}
		}
	};
	if (inDir.kind == gpud::NodeKind::ShareRoot) {
		list(ShareEntries);
	} else if (inDir.kind == gpud::NodeKind::CtxRoot || inDir.kind == gpud::NodeKind::QueueRoot ||
			   inDir.kind == gpud::NodeKind::ProgRoot) {
		if (!_tables->find(inDir.context)) {
			return makeError(GenericError::NOENT, "readDirectory");
		}
		if (inDir.kind == gpud::NodeKind::CtxRoot) {
			list(ContextEntries);
		} else if (inDir.kind == gpud::NodeKind::ProgRoot) {
			list(ProgramEntries);
		} else {
			list(QueueEntries);
		}
	} else if (inDir.kind == gpud::NodeKind::CtxDir) {
		if (offset >= NodeId::MaxContext) {
			return Ok();
		}
		auto const& contexts = _tables->contexts;
		for (auto i = contexts.upper_bound(static_cast<uint32>(offset)); i != contexts.end(); ++i) {
			auto const number = i->first;
			if (i->second->isDestroyed()) {
				continue;
			}
			if (!visitor(NumberName{number}.view(),
						 _tables->describe({.kind = gpud::NodeKind::CtxRoot, .context = number}), number)) {
				break;
			}
		}
	} else if (inDir.kind == gpud::NodeKind::MemDir) {
		auto const context = _tables->find(inDir.context);
		if (!context) {
			return makeError(GenericError::NOENT, "readDirectory");
		}
		for (auto buffer = context->gpu().nextBuffer(offset); buffer;
			 buffer		 = context->gpu().nextBuffer((*buffer).id)) {
			auto const number = static_cast<uint32>((*buffer).id);
			auto const node =
				_tables->describe({.kind = gpud::NodeKind::MemBuf, .context = inDir.context, .item = number});
			if (node.nLinks > 0 && !visitor(NumberName{number}.view(), node, number)) {  // It can just have been freed
				break;
			}
		}
	} else if (inDir.kind == gpud::NodeKind::ProgDir) {
		auto const context = _tables->find(inDir.context);
		if (!context) {
			return makeError(GenericError::NOENT, "readDirectory");
		}
		for (auto program = context->gpu().nextProgram(offset); program;
			 program	  = context->gpu().nextProgram((*program).id)) {
			auto const number = static_cast<uint32>((*program).id);
			auto const node =
				_tables->describe({.kind = gpud::NodeKind::ProgRoot, .context = inDir.context, .item = number});
			if (node.nLinks > 0 && !visitor(NumberName{number}.view(), node, number)) {
				break;
			}
		}
	} else if (inDir.kind == gpud::NodeKind::QueueDir) {
		auto const context = _tables->find(inDir.context);
		if (!context) {
			return makeError(GenericError::NOENT, "readDirectory");
		}
		for (auto queue = context->gpu().nextQueue(offset); queue; queue = context->gpu().nextQueue((*queue).id + 1)) {
			auto const number = static_cast<uint32>((*queue).id);
			auto const node =
				_tables->describe({.kind = gpud::NodeKind::QueueRoot, .context = inDir.context, .item = number});
			if (node.nLinks > 0 && !visitor(NumberName{number}.view(), node, uint64{number} + 1)) {
				break;
			}
		}
	} else {
		return makeError(GenericError::NOTDIR, "readDirectory");
	}

	return Ok();
}


/// Shells set the times with '>'. That has to succeed, and means nothing here.
gpud::Result<void>
GpuFS::setAttributes(INode const& node, INode const& wanted) {
	// Not EOPNOTSUPP: chmod(1) takes that for a symbolic link, and says nothing
	if (!(wanted.owner == node.owner) || !(wanted.permissions == node.permissions)) {
		return makeError(GenericError::PERM, "setAttributes");
	}

	return Ok();
}


gpud::Result<kasofs::TreeFilesystem::Space>
GpuFS::space(INode const&) {
	return Ok(Space{});
}


/////////////////////////////////////////////////////////////
/// Open files
/////////////////////////////////////////////////////////////

gpud::Result<std::unique_ptr<TreeTask>>
GpuFS::prepare(TreeRequest const& request) {
	auto const id = NodeId::fromFileId(request.node.fileId);
	if (request.kind != TreeRequest::Kind::Open || !id || (*id).kind != gpud::NodeKind::Clone) {
		return Ok(std::unique_ptr<TreeTask>{});
	}

	auto& tables = *_tables;
	if (tables.lastContext >= tables.settings.lastContext) {
		return makeError(GenericError::NOSPC, "clone:number");
	}
	auto lease = ShareQuota::takePlace(tables.leases);
	auto place = ShareQuota::takePlace(tables.quota);
	if (!lease || !place) {
		return makeError(GenericError::NOSPC, "clone:max-contexts");
	}
	try {
		auto task =
			std::make_unique<CloneTask>(_tables, request.node, tables.lastContext + 1, place.move(), lease.move());
		++tables.lastContext;
		return Ok(std::unique_ptr<TreeTask>{mv(task)});
	} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "clone"); }
}


gpud::Result<GpuFS::OpenFID>
GpuFS::open(INode& node, Permissions op) {
	auto const maybeId = NodeId::fromFileId(node.fileId);
	if (!maybeId) {
		return makeError(GenericError::NOENT, "open");
	}

	auto const id	   = *maybeId;
	auto const context = id.context != 0 ? _tables->find(id.context) : std::shared_ptr<Context>{};
	if (id.context != 0 && !context) {
		return makeError(GenericError::NOENT, "open");
	}
	try {
		auto file = OpenFile{.id = id};
		if (id.kind == gpud::NodeKind::Version) {
			file.text = VersionText.data();
		} else if (id.kind == gpud::NodeKind::Info) {
			file.text = _tables->info;
		} else if (id.kind == gpud::NodeKind::Stats) {
			file.text = _tables->describeStats();
		} else if (id.kind == gpud::NodeKind::CtxStatus) {
			file.text = context->describe();
		} else if (id.kind == gpud::NodeKind::Clone) {  // To make a context takes a task. This is to change its size
			return notSupported("open:clone");
		} else if (id.kind == gpud::NodeKind::CtxCtl) {
			file.ctl	 = std::make_shared<CtlFile>(context, op.isReadable());
			file.context = context;
		} else if (id.kind == gpud::NodeKind::MemBuf) {
			file.mem = std::make_shared<MemFile>(context, id.item);
		} else if (isOfProgram(id.kind)) {
			if (!context->gpu().programInfo(id.item)) {
				return makeError(GenericError::NOENT, "open");
			}
			if (id.kind == gpud::NodeKind::ProgSource) {
				file.source = std::make_shared<SourceFile>(context, id.item);
			} else if (id.kind == gpud::NodeKind::ProgBuild) {
				file.ctl  = std::make_shared<BuildFile>(context, id.item, op.isReadable());
				file.text = context->gpu().describeBuild(id.item);
			} else if (id.kind == gpud::NodeKind::ProgLog) {
				file.text = context->gpu().buildLog(id.item);
			}
		} else if (isOfQueue(id.kind)) {
			if (!context->gpu().queueInfo(id.item)) {
				return makeError(GenericError::NOENT, "open");
			}
			file.queue = context;
			if (id.kind == gpud::NodeKind::QueueCtl) {
				file.ctl = std::make_shared<QueueFile>(context, id.item, op.isReadable());
			} else if (id.kind == gpud::NodeKind::QueueSubmit) {
				file.submit = std::make_shared<SubmitFile>(context, id.item);
			} else if (id.kind == gpud::NodeKind::QueueEvents) {
				file.events = context->waits().openEvents(id.item);
				if (!file.events) {
					return makeError(GenericError::NOENT, "open");
				}
			}
		}  // All others are directories. The server lists them by their nodes

		return Ok(_tables->add(mv(file)));
	} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "open"); }
}


/// It neither waits nor allocates, whatever the context is doing.
gpud::Result<void>
GpuFS::close(OpenFID fid, INode&) {
	auto const found = _tables->files.find(fid);
	if (found == _tables->files.end()) {
		return makeError(GenericError::BADF, "close");
	}

	auto const file = mv(found->second);
	_tables->files.erase(found);
	if (file.isLease() && --file.context->leases == 0) {
		_tables->contexts.erase(file.context->number());
		file.context->destroy();  // Others can still have a reference, such as a thread that works for it
	}

	return Ok();
}


gpud::Result<Optional<GpuFS::size_type>>
GpuFS::readAtOnce(OpenFID fid, size_type offset, MutableMemoryView dest) {
	auto* const file = _tables->fileOf(fid);
	if (!file) {
		return makeError(GenericError::BADF, "read");
	}
	if (file->events) {
		return file->events->read(offset, dest);
	}
	if (file->id.kind == gpud::NodeKind::QueueFence && offset == 0) {  // It tells the news without being opened again
		auto const context = file->queue.lock();
		try {
			file->text = std::to_string(context ? context->waits().lastFinished(file->id.item) : 0) + '\n';
		} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "read"); }
	}
	if (file->id.kind == gpud::NodeKind::Clone) {
		auto const& gpu = file->context->gpu();
		if (gpu.state() == ContextState::Starting) {
			return Ok(Optional<size_type>{});
		}
		if (gpu.deviceMemory().total == 0) {  // It has never been active. If it was, its number can still be read
			return errorFor(gpu.reason());
		}
	}

	if (file->isDirectory()) {
		return makeError(GenericError::ISDIR, "read");
	}
	if (file->mem || file->source) {  // It takes a thread, and waits for the worker
		return Ok(Optional<size_type>{});
	}
	if (file->ctl && (file->id.kind != gpud::NodeKind::ProgBuild || file->ctl->hasReplied())) {
		return Ok(Optional<size_type>{file->ctl->takeReply(dest)});
	}

	auto const from	 = std::min(offset, size_type{file->text.size()});
	auto const count = std::min(size_type{dest.size()}, file->text.size() - from);
	if (count > 0) {
		std::memcpy(dest.dataAddress(), file->text.data() + from, count);
	}

	return Ok(Optional<size_type>{count});
}


/// The server only asks this if readAtOnce had nothing, and it can not wait.
gpud::Result<GpuFS::size_type>
GpuFS::read(OpenFID fid, INode&, size_type offset, MutableMemoryView dest) {
	auto maybeRead = readAtOnce(fid, offset, dest);
	if (!maybeRead) {
		return maybeRead.moveError();
	}
	auto const& count = *maybeRead;
	if (!count) {
		return makeError(GenericError::AGAIN, "read");
	}

	return Ok(size_type{*count});
}


/// Only commands, batches, buffers and sources need another thread. All else is read at once, and can not be written.
gpud::Result<std::shared_ptr<kasofs::SharedContent>>
GpuFS::share(OpenFID fid) {
	auto const* const file = _tables->fileOf(fid);
	if (!file) {
		return makeError(GenericError::BADF, "share");
	}

	if (file->mem) {
		return Ok(std::shared_ptr<kasofs::SharedContent>{file->mem});
	}
	if (file->submit) {
		return Ok(std::shared_ptr<kasofs::SharedContent>{file->submit});
	}

	return Ok(file->source ? std::shared_ptr<kasofs::SharedContent>{file->source}
						   : std::shared_ptr<kasofs::SharedContent>{file->ctl});
}


/// The server only asks this for what it can not share. A command would have to wait here.
gpud::Result<GpuFS::size_type>
GpuFS::write(OpenFID, INode&, size_type, MemoryView) {
	return notSupported("write");
}


gpud::Result<GpuFS::size_type>
GpuFS::seek(OpenFID, INode&, size_type offset, SeekDirection) {
	return Ok(size_type{offset});
}


/// Programs make a file empty before they write it. For a buffer that means nothing, as for a disk: it keeps its
/// content. A source is empty then.
gpud::Result<void>
GpuFS::truncate(OpenFID fid, INode&, size_type size) {
	auto const* const file = _tables->fileOf(fid);
	if (!file) {
		return makeError(GenericError::BADF, "truncate");
	}
	if (size != 0 && !(file->mem && size == _tables->describe(file->id).dataSize)) {
		return notSupported("truncate");
	}

	return file->source ? file->source->clear() : Ok();
}


gpud::Result<void>
GpuFS::sync(OpenFID, INode&) {
	return Ok();
}


gpud::Result<std::unique_ptr<FileWait>>
GpuFS::wait(OpenFID fid, kasofs::WaitKind kind) {
	auto const* const file = _tables->fileOf(fid);
	if (!file) {
		return makeError(GenericError::BADF, "wait");
	}

	auto const isQueue = file->id.kind == gpud::NodeKind::QueueCtl || file->id.kind == gpud::NodeKind::QueueSubmit;
	try {
		if (kind == kasofs::WaitKind::Data && file->id.kind == gpud::NodeKind::Clone) {
			return Ok(std::unique_ptr<FileWait>{std::make_unique<StartWait>(file->context)});
		}
		if (kind == kasofs::WaitKind::Sync && isQueue) {
			auto context = file->queue.lock();
			if (!context) {
				return errorFor(EndReason::Closed);
			}
			return Ok(std::unique_ptr<FileWait>{std::make_unique<BatchWait>(mv(context), file->id.item)});
		}
		if (kind == kasofs::WaitKind::Data && file->events) {
			if (file->events->isWaiting()) {
				return makeError(GenericError::BUSY, "another read of this file waits already");
			}
			auto context = file->queue.lock();
			if (!context) {
				return errorFor(EndReason::Closed);
			}
			return Ok(std::unique_ptr<FileWait>{std::make_unique<EventWait>(mv(context), file->events)});
		}

		return Ok(std::unique_ptr<FileWait>{});
	} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "wait"); }
}


void
GpuFS::takeReady() noexcept {
	_tables->readyWaits->take();
}


int
GpuFS::readyDescriptor() const noexcept {
	return _tables->readyWaits->descriptor();
}


gpud::Result<void>
GpuFS::watch(INode const& node) {
	auto const id = NodeId::fromFileId(node.fileId);
	if (!id || (*id).kind != gpud::NodeKind::QueueFence) {
		return notSupported("watch");
	}

	try {
		auto const context = _tables->find((*id).context);
		return context && context->waits().watchFence((*id).item, node.fileId)
				   ? gpud::Result<void>{Ok()}
				   : makeError(GenericError::NOENT, "watch");
	} catch (std::bad_alloc const&) { return makeError(GenericError::NOMEM, "watch"); }
}


void
GpuFS::unwatch(INode const& node) noexcept {
	_tables->readyWaits->unwatch(node.fileId);
}


void
GpuFS::takeChanges(ChangeVisitor const& visitor) {
	_tables->readyWaits->takeNews([&](uint64 fileId) { visitor(kasofs::ChangeKind::Content, fileId, {}); });
}


int
GpuFS::changesDescriptor() const noexcept {
	return _tables->readyWaits->newsDescriptor();
}


/////////////////////////////////////////////////////////////
/// What there is not
/////////////////////////////////////////////////////////////

gpud::Result<INode>
GpuFS::createNode(NodeType, User, FilePermissions) {
	return notSupported("createNode");
}


gpud::Result<void>
GpuFS::destroyNode(INode&) {  // Nothing is kept for a node
	return Ok();
}


gpud::Result<kasofs::TreeFilesystem::NewFile>
GpuFS::createFile(INode const&, StringView, FilePermissions, Permissions) {
	return notSupported("createFile");
}


gpud::Result<INode>
GpuFS::createDirectory(INode const&, StringView, FilePermissions) {
	return notSupported("createDirectory");
}


gpud::Result<INode>
GpuFS::createSymlink(INode const&, StringView, StringView) {
	return notSupported("createSymlink");
}


gpud::Result<GpuFS::size_type>
GpuFS::readSymlink(INode const&, MutableMemoryView) {
	return notSupported("readSymlink");
}


gpud::Result<void>
GpuFS::link(INode const&, StringView, INode const&) {
	return notSupported("link");
}


gpud::Result<void>
GpuFS::remove(INode const&, StringView) {
	return notSupported("remove");
}


gpud::Result<void>
GpuFS::rename(INode const&, StringView, INode const&, StringView, bool) {
	return notSupported("rename");
}
