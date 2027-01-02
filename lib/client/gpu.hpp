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
 * lib9pgpu-client: a GPU of another computer
 *	@file		gpu.hpp
 *	@brief		The files of docs/filesystem-spec.md as objects.
 ******************************************************************************/
#pragma once
#ifndef NINEPGPU_GPU_HPP
#define NINEPGPU_GPU_HPP

#include "batch.hpp"
#include "connection.hpp"

#include <array>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>


namespace ninepgpu {

using gpud::BatchBuilder;
using Solace::uint32;
using Solace::uint64;

/// Lines of "name: value", such as the file "info" has.
using Properties = std::map<std::string, std::string, std::less<>>;

/// What only the compiler knows of a kernel.
struct KernelInfo {
	struct Argument {
		std::string addressSpace{};  //!< "global", "constant", "local", "private", or "none" if nobody knows
		std::string access{};
		std::string qualifiers{};  //!< With commas between them, or "none"
		std::string name{};
		std::string type{};
	};

	std::string			  name{};
	uint64				  workGroupSize{0};
	uint64				  preferredMultiple{0};
	uint64				  localBytes{0};
	uint64				  privateBytes{0};
	std::array<uint64, 3> requiredSize{};
	std::vector<Argument> arguments{};
};

/// What came of a build.
struct Build {
	int						error{0};  //!< 0, EINVAL if the compiler has refused it, or another errno
	std::string				log{};
	std::vector<KernelInfo> kernels{};
};

/// A record of "events".
struct Event {
	static constexpr uint32 WholeBatch = ~uint32{0};

	uint64 batch{0};
	uint32 command{WholeBatch};
	uint32 status{0};
	uint64 submittedNs{0};
	uint64 startNs{0};
	uint64 endNs{0};
};
static_assert(sizeof(Event) == 40);


class RemoteContext;

/**
 * A queue for batches. Many can be under way, as a thread of its own learns when each of them is done. One thread at a
 * time may submit.
 */
class RemoteQueue final {
public:
	/// What came of a batch: 0, or an errno. And the times of its commands, and last its own, if it was asked for.
	using Done = std::function<void(int error, std::vector<Event> const& times)>;

	/// As many batches can be under way. Others wait.
	static constexpr uint64 MaxPending = 12;

	static auto make(RemoteContext& context, std::string id) -> Result<std::unique_ptr<RemoteQueue>>;

	RemoteQueue(RemoteContext& context, std::string id, Connection::Fid submit, Connection::Fid events);

	/// Batches that are not done end with an error.
	~RemoteQueue();

	RemoteQueue(RemoteQueue const&)				= delete;
	RemoteQueue& operator= (RemoteQueue const&) = delete;

	/**
	 * Send a batch. It gets the next number. It can be used again when this returns.
	 * @param done Is called once, in the order of the batches, and by another thread. It must not wait for this queue.
	 */
	void submit(BatchBuilder& batch, Done done);

	/// Wait until everything is done. @return 0, or the first error since the last reset.
	int finish();

	/// Make it usable again after an error, once everything is done. @return 0, or an errno.
	int reset();

	std::string const& id() const noexcept { return _id; }

private:
	struct Pending {
		Done			   done{};
		std::vector<Event> times{};
		int				   error{0};
		bool			   isOver{false};
	};

	void learn() noexcept;
	void finish(uint64 number, int error);
	void tell();

	RemoteContext&		  _context;
	std::string const	  _id;
	Connection::Fid const _submit;
	Connection::Fid const _events;

	std::mutex				  _mutex{};
	std::condition_variable	  _isLess{};
	std::map<uint64, Pending> _pending{};
	uint64					  _last{0};  //!< Number of the last batch
	int						  _error{0};
	bool					  _isOver{false};  //!< There will be no more news
	bool					  _isTelling{false};  //!< A thread does it, so that the order is kept

	std::thread _learner{};
};


/**
 * A context on the GPU. It ends with this object, or with the connection, which belongs to it alone: so transfers of
 * others do not hold it up. Any thread can use it. All functions wait for the answer, if nothing else is said.
 *
 * Errors are errno values. After EIO, the context is lost.
 */
class RemoteContext final {
public:
	static auto make(Address const& address, std::string const& share) -> Result<std::unique_ptr<RemoteContext>>;

	explicit RemoteContext(std::shared_ptr<Connection> connection, std::string number) noexcept
		: _connection{Solace::mv(connection)}
		, _number{Solace::mv(number)} {}

	/// A buffer of zeros. Errors: ENOMEM, ENOSPC, EINVAL.
	auto allocate(uint64 bytes, std::string_view access = "rw") -> Result<uint64>;
	int	 free(uint64 buffer);

	/// Many parts are under way at once. @return 0, or the first error.
	int write(uint64 buffer, uint64 offset, Solace::MemoryView data);
	int read(uint64 buffer, uint64 offset, Solace::MutableMemoryView dest);

	auto makeProgram() -> Result<uint64>;
	int	 freeProgram(uint64 program);

	/// @param format "opencl-c" or "spirv".
	Build build(uint64 program, std::string_view format, std::string_view source, std::string const& options);

	/// Queues end before the context. The first one is always there, and others are limited: ENOSPC.
	auto makeQueue(bool isOutOfOrder = false) -> Result<std::unique_ptr<RemoteQueue>>;

	/// All of a small text file of the share. Empty if it can not be read.
	std::string readText(std::initializer_list<std::string_view> names);

	/// Do a command of "ctl", or of that of a queue. @return Its reply without "ok", or the error.
	auto command(std::string const& text, std::string const& queue = {}) -> Result<std::string>;

	Connection&		   connection() noexcept { return *_connection; }
	std::string const& number() const noexcept { return _number; }

private:
	struct OpenFile {
		Connection::Fid fid;
		int				error;
	};

	OpenFile fileOf(uint64 buffer);
	auto	 commandAt(Connection::Fid fid, std::string const& text) -> Result<std::string>;

	template <typename F>
	int transfer(uint64 size, F&& begin);

	std::shared_ptr<Connection> const _connection;
	std::string const				  _number;

	std::mutex							   _commandMutex{};  //!< A reply belongs to the open file
	Connection::Fid						   _ctl{Connection::Root};
	std::map<std::string, Connection::Fid> _queueCtls{};
	bool								   _hasFirstQueue{false};

	std::mutex						  _filesMutex{};
	std::map<uint64, Connection::Fid> _buffers{};  //!< Files that are open
};


/// What the share says about its GPU.
auto readInfo(Address const& address, std::string const& share) -> Result<Properties>;

/// Lines of "name: value". Others are left out.
Properties parseProperties(std::string_view text);

/// The file "kernels". Lines that are not known are left out.
std::vector<KernelInfo> parseKernels(std::string_view text);

}  // End of namespace ninepgpu
#endif  // NINEPGPU_GPU_HPP
