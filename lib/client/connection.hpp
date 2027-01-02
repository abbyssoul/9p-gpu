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
 * lib9pgpu-client: requests of 9P2000.L
 *	@file		connection.hpp
 ******************************************************************************/
#pragma once
#ifndef NINEPGPU_CONNECTION_HPP
#define NINEPGPU_CONNECTION_HPP

#include "stream.hpp"

#include <solace/stringView.hpp>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>


namespace ninepgpu {

/**
 * A session with a server. Any thread can use it, and requests are sent in the order of the calls. A thread of its own
 * takes the answers.
 *
 * It never connects again: what belongs to a session does not survive it, and the caller has to know.
 */
class Connection final : public std::enable_shared_from_this<Connection> {
	struct PassKey {
		explicit PassKey() = default;
	};

public:
	/// What came of a request: 0, or an errno. And the answer, which is only valid during the call.
	using Done = std::function<void(int error, Solace::MemoryView answer)>;
	using Fid  = Solace::uint32;

	/// The root of the share, which is always there.
	static constexpr Fid Root = 0;

	/// Largest message that is asked for. Parts of large transfers have this size.
	static constexpr Solace::uint32 MaxMessage = 1024 * 1024;

	/// Connect, and attach to a share.
	static auto open(Address const& address, std::string const& share) -> Result<std::shared_ptr<Connection>>;

	Connection(PassKey, std::unique_ptr<Stream>&& stream) noexcept
		: _stream{Solace::mv(stream)} {}

	/// It waits for no answer. Not for the thread that takes them.
	~Connection();

	/// End it. All requests that have no answer get ECONNRESET.
	void close() noexcept { _stream->shutdown(); }

	/**
	 * Send a request, and go on. What is to be called when there is an answer runs on the thread that takes them. So
	 * it must not wait, and not send anything: the server can wait until its answers are taken before it takes more. It
	 * must not have the last reference to this either. If the connection is broken, it is called at once.
	 */
	///@{
	void open(Fid fid, std::initializer_list<std::string_view> names, int flags, Done done);

	/// Also if it fails, the fid is free.
	void clunk(Fid fid);

	/// @param dest Gets what was read. The answer is the part of it that has something. It has to fit into a message.
	void read(Fid fid, Solace::uint64 offset, Solace::MutableMemoryView dest, Done done);

	/// @param data It was sent when this returns. It has to fit into a message.
	void write(Fid fid, Solace::uint64 offset, Solace::MemoryView data, Done done);
	void sync(Fid fid, Done done);
	///@}

	/// A number that no open file has.
	Fid makeFid() noexcept { return ++_lastFid; }

	/// Most bytes of a single read or write.
	Solace::uint32 maxData() const noexcept { return _maxMessage - 24; }

	/// Wait for what the others do. @return 0, or an errno.
	int openAndWait(Fid fid, std::initializer_list<std::string_view> names, int flags);

private:
	static constexpr size_t MaxRequests = 1024;  //!< Under way at once. Others wait to be sent

	struct Request {
		bool					  isUsed{false};
		Solace::byte			  kind{0};
		Solace::MutableMemoryView dest{};
		Done					  done{};
	};

	/// A message that is being made, with room for its header.
	class Message;

	auto start(std::string const& share) -> Result<void>;
	void send(Message& message, Solace::MutableMemoryView dest, Done done, Solace::MemoryView data = {});
	void receiveAll() noexcept;
	bool receiveOne();
	bool take(void* dest, size_t count) noexcept;
	void finish(size_t tag, int error, Solace::MemoryView answer);
	void failAll() noexcept;

	std::unique_ptr<Stream> const _stream;
	Solace::uint32				  _maxMessage{MaxMessage};
	std::atomic<Fid>			  _lastFid{Root};

	std::mutex _sending{};  //!< For whoever sends

	std::mutex				_mutex{};
	std::condition_variable _hasRoom{};
	std::vector<Request>	_requests{MaxRequests};
	std::vector<size_t>		_free{};
	bool					_isBroken{false};

	// Only for the thread that takes answers
	std::vector<Solace::byte> _buffer{};
	size_t					  _begin{0};
	size_t					  _end{0};
	std::vector<Solace::byte> _answer{};

	std::thread _receiver{};
};


/// Something that is done when others say so.
class Waiter final {
public:
	/// @return What can be given to a request. It keeps the error, and the answer of up to 64 KiB.
	Connection::Done done();

	/// @return 0, or the errno.
	int wait();

	std::vector<Solace::byte> const& answer() const noexcept { return _answer; }

private:
	std::mutex				  _mutex{};
	std::condition_variable	  _isOver{};
	bool					  _hasEnded{false};
	int						  _error{0};
	std::vector<Solace::byte> _answer{};
};

}  // End of namespace ninepgpu
#endif  // NINEPGPU_CONNECTION_HPP
