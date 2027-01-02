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
#include "connection.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <utility>

#include <pwd.h>
#include <unistd.h>

using namespace Solace;
using namespace ninepgpu;


namespace {

// 9P2000.L. An answer has the next number
constexpr byte ErrorAnswer = 7;  // Rlerror
constexpr byte Open		   = 12;
constexpr byte Sync		   = 50;
constexpr byte Version	   = 100;
constexpr byte Attach	   = 104;
constexpr byte Walk		   = 110;
constexpr byte Read		   = 116;
constexpr byte Write	   = 118;
constexpr byte Clunk	   = 120;

constexpr auto	 NoTag		= uint16{0xFFFF};
constexpr auto	 NoFid		= ~uint32{0};
constexpr size_t HeaderSize = 7;
constexpr size_t BufferSize = 64 * 1024;
constexpr auto	 Dialect	= std::string_view{"9P2000.L+ordered"};

template <typename T>
T
valueAt(byte const* from) noexcept {
	auto value = T{};
	std::memcpy(&value, from, sizeof(value));
	return value;
}

std::string
localUser() {
	auto const* const entry = ::getpwuid(::geteuid());
	return entry ? entry->pw_name : std::to_string(::geteuid());
}

}  // anonymous namespace


class Connection::Message final {
public:
	explicit Message(byte kind, uint16 tag = 0) {
		add(uint32{0});
		add(kind);
		add(tag);
	}

	template <typename T>
		requires std::is_integral_v<T>
	Message& add(T value) {
		auto const size = _bytes.size();
		_bytes.resize(size + sizeof(value));
		std::memcpy(_bytes.data() + size, &value, sizeof(value));
		return *this;
	}

	Message& add(std::string_view text) {
		add(static_cast<uint16>(text.size()));
		_bytes.insert(_bytes.end(), text.begin(), text.end());
		return *this;
	}

	/// @param more Bytes that follow.
	void setSize(size_t more) noexcept {
		auto const size = static_cast<uint32>(_bytes.size() + more);
		std::memcpy(_bytes.data(), &size, sizeof(size));
	}
	void setTag(uint16 tag) noexcept { std::memcpy(_bytes.data() + 5, &tag, sizeof(tag)); }

	byte	   kind() const noexcept { return _bytes[4]; }
	MemoryView bytes() const noexcept { return wrapMemory(_bytes.data(), _bytes.size()); }

private:
	std::vector<byte> _bytes{};
};


ninepgpu::Result<std::shared_ptr<Connection>>
Connection::open(Address const& address, std::string const& share) {
	auto stream = Stream::connect(address);
	if (!stream) {
		return stream.moveError();
	}
	auto made = std::make_shared<Connection>(PassKey{}, stream.moveResult());
	if (auto started = made->start(share); !started) {
		return started.moveError();
	}

	return Ok(mv(made));
}


Connection::~Connection() {
	close();
	if (_receiver.joinable()) {
		_receiver.join();
	}
}


/// The first two requests, before there is a thread for answers.
ninepgpu::Result<void>
Connection::start(std::string const& share) {
	for (auto i = MaxRequests; i > 0; --i) {
		_free.push_back(i - 1);
	}
	_buffer.resize(BufferSize);

	auto version = Message{Version, NoTag};
	version.add(MaxMessage).add(Dialect);
	version.setSize(0);
	auto const user	  = _stream->account();
	auto	   attach = Message{Attach};
	attach.add(Root).add(NoFid).add(std::string_view{user.empty() ? localUser() : user}).add(std::string_view{share});
	attach.add(user.empty() ? static_cast<uint32>(::geteuid()) : NoFid);  // Accounts of the server have other numbers
	attach.setSize(0);

	for (auto const* const request : {&version, &attach}) {
		auto header = std::array<byte, HeaderSize>{};
		if (!_stream->send(request->bytes()) || !take(header.data(), header.size())) {
			return makeSystemError(ECONNRESET, "the server has closed the connection");
		}
		auto const size = valueAt<uint32>(header.data());
		if (size < HeaderSize || size > BufferSize) {
			return makeSystemError(EPROTO, "version");
		}
		auto body = std::vector<byte>(size - HeaderSize);
		if (!take(body.data(), body.size())) {
			return makeSystemError(ECONNRESET, "version");
		}
		if (header[4] == ErrorAnswer && body.size() == 4) {
			return makeSystemError(static_cast<int>(valueAt<uint32>(body.data())), "attach");
		}
		if (header[4] != request->kind() + 1) {
			return makeSystemError(EPROTO, "version");
		}
		if (request == &version) {
			auto const isOurs =
				body.size() == 6 + Dialect.size() && std::memcmp(body.data() + 6, Dialect.data(), Dialect.size()) == 0;
			_maxMessage = isOurs ? valueAt<uint32>(body.data()) : 0;
			if (_maxMessage < 4096 || _maxMessage > MaxMessage) {
				return makeSystemError(EPROTONOSUPPORT, "the server speaks no 9P2000.L+ordered");
			}
		}
	}
	_receiver = std::thread{[this]() noexcept { receiveAll(); }};

	return Ok();
}


/////////////////////////////////////////////////////////////
/// Requests
/////////////////////////////////////////////////////////////

void
Connection::send(Message& message, MutableMemoryView dest, Done done, MemoryView data) {
	auto tag = size_t{0};
	{
		auto lock = std::unique_lock{_mutex};
		_hasRoom.wait(lock, [this]() noexcept { return _isBroken || !_free.empty(); });
		if (!_isBroken) {
			tag = _free.back();
			_free.pop_back();
			_requests[tag] = Request{true, message.kind(), dest, mv(done)};
		}
	}
	if (done) {  // It is broken
		done(ECONNRESET, {});
		return;
	}

	message.setTag(static_cast<uint16>(tag));
	message.setSize(data.size());
	auto const lock = std::lock_guard{_sending};
	if (!_stream->send(message.bytes()) || (!data.empty() && !_stream->send(data))) {
		_stream->shutdown();  // Whoever takes answers fails all
	}
}


/// Both are sent together: with +ordered, the second one comes after the first. If that fails, so does this.
void
Connection::open(Fid fid, std::initializer_list<std::string_view> names, int flags, Done done) {
	auto walk = Message{Walk};
	walk.add(Root).add(fid).add(static_cast<uint16>(names.size()));
	for (auto const name : names) {
		walk.add(name);
	}
	auto const count = names.size();
	auto const error = std::make_shared<int>(0);  // Of the walk. Only the thread for answers uses it
	send(walk, {}, [error, count](int failed, MemoryView answer) noexcept {
		*error = failed != 0 ? failed : answer.size() < 2 || valueAt<uint16>(answer.begin()) != count ? ENOENT : 0;
	});
	auto opening = Message{Open};
	opening.add(fid).add(static_cast<uint32>(flags));
	send(opening, {},
		 [error, done = mv(done)](int failed, MemoryView answer) { done(*error != 0 ? *error : failed, answer); });
}


int
Connection::openAndWait(Fid fid, std::initializer_list<std::string_view> names, int flags) {
	auto waiter = Waiter{};
	open(fid, names, flags, waiter.done());

	return waiter.wait();
}


void
Connection::clunk(Fid fid) {
	auto request = Message{Clunk};
	request.add(fid);
	send(request, {}, [](int, MemoryView) noexcept {});
}


void
Connection::read(Fid fid, uint64 offset, MutableMemoryView dest, Done done) {
	auto request = Message{Read};
	request.add(fid).add(offset).add(static_cast<uint32>(dest.size()));
	send(request, dest, mv(done));
}


void
Connection::write(Fid fid, uint64 offset, MemoryView data, Done done) {
	auto request = Message{Write};
	request.add(fid).add(offset).add(static_cast<uint32>(data.size()));
	send(request, {}, mv(done), data);
}


void
Connection::sync(Fid fid, Done done) {
	auto request = Message{Sync};
	request.add(fid).add(uint32{0});
	send(request, {}, mv(done));
}


/////////////////////////////////////////////////////////////
/// Answers
/////////////////////////////////////////////////////////////

/// Large parts go where they belong, and small ones are taken many at once.
bool
Connection::take(void* dest, size_t count) noexcept {
	auto* to = static_cast<byte*>(dest);
	while (count > 0) {
		if (_begin == _end) {
			if (count >= BufferSize) {
				auto const received = _stream->receive(wrapMemory(to, count));
				if (received == 0) {
					return false;
				}
				to += received;
				count -= received;
				continue;
			}
			_begin = 0;
			_end   = _stream->receive(wrapMemory(_buffer.data(), _buffer.size()));
			if (_end == 0) {
				return false;
			}
		}
		auto const part = std::min(count, _end - _begin);
		std::memcpy(to, _buffer.data() + _begin, part);
		_begin += part;
		to += part;
		count -= part;
	}

	return true;
}


void
Connection::finish(size_t tag, int error, MemoryView answer) {
	auto done = Done{};
	{
		auto const lock = std::lock_guard{_mutex};
		done			= mv(_requests[tag].done);
		_requests[tag]	= Request{};
		_free.push_back(tag);
	}
	_hasRoom.notify_one();
	done(error, answer);
}


bool
Connection::receiveOne() {
	auto header = std::array<byte, HeaderSize>{};
	if (!take(header.data(), header.size())) {
		return false;
	}
	auto const size	   = valueAt<uint32>(header.data());
	auto const kind	   = header[4];
	auto const tag	   = size_t{valueAt<uint16>(header.data() + 5)};
	auto	   request = Request{};
	{
		auto const lock = std::lock_guard{_mutex};
		if (tag >= _requests.size() || !_requests[tag].isUsed) {
			return false;
		}
		request.kind = _requests[tag].kind;
		request.dest = _requests[tag].dest;
	}
	if (size < HeaderSize || size > _maxMessage || (kind != request.kind + 1 && kind != ErrorAnswer)) {
		return false;
	}

	auto left = size - HeaderSize;
	if (kind == Read + 1) {
		auto count = uint32{0};
		if (left < sizeof(count) || !take(&count, sizeof(count)) || count != left - sizeof(count) ||
			count > request.dest.size() || !take(request.dest.dataAddress(), count)) {
			return false;
		}
		finish(tag, 0, wrapMemory(static_cast<byte const*>(request.dest.dataAddress()), count));
		return true;
	}

	_answer.resize(left);
	if (!take(_answer.data(), left) || (kind == ErrorAnswer && left != sizeof(uint32))) {
		return false;
	}
	if (kind == ErrorAnswer) {
		auto const error = static_cast<int>(valueAt<uint32>(_answer.data()));
		finish(tag, error > 0 ? error : EIO, {});
	} else {
		finish(tag, 0, wrapMemory(_answer.data(), left));
	}

	return true;
}


void
Connection::receiveAll() noexcept {
	while (receiveOne()) {}
	_stream->shutdown();
	failAll();
}


void
Connection::failAll() noexcept {
	auto failed = std::vector<Request>{};
	{
		auto const lock = std::lock_guard{_mutex};
		_isBroken		= true;
		failed.swap(_requests);
	}
	_hasRoom.notify_all();
	for (auto& request : failed) {
		if (request.isUsed) {
			request.done(ECONNRESET, {});
		}
	}
}


Connection::Done
Waiter::done() {
	return [this](int error, MemoryView answer) {
		// It is told with the mutex, as whoever waits can destroy this at once
		auto const lock = std::lock_guard{_mutex};
		_error			= error;
		_hasEnded		= true;
		if (answer.size() <= 64 * 1024) {
			_answer.assign(answer.begin(), answer.end());
		}
		_isOver.notify_one();
	};
}


int
Waiter::wait() {
	auto lock = std::unique_lock{_mutex};
	_isOver.wait(lock, [this]() noexcept { return _hasEnded; });

	return _error;
}
