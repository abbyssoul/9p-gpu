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
#include "stream.hpp"

#include "descriptor.hpp"

#include <solace/posixErrorDomain.hpp>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/tls1.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace Solace;
using namespace ninepgpu;


namespace {

using Clock = std::chrono::steady_clock;

constexpr auto ConnectTime = std::chrono::seconds{10};

Error
errorOf(int number, StringLiteral tag) noexcept {
	return makeSystemError(number != 0 ? number : EIO, tag);
}


class Socket final {
public:
	explicit Socket(int descriptor) noexcept
		: _descriptor{descriptor} {}

	int	 get() const noexcept { return _descriptor.get(); }
	bool isOpen() const noexcept { return _descriptor.isOpen(); }

	/// @return False after an error, or at the end of the time, if there is one.
	bool wait(int16 events, int milliseconds = -1) const noexcept {
		auto item = pollfd{.fd = get(), .events = events, .revents = 0};
		while (true) {
			auto const count = ::poll(&item, 1, milliseconds);
			if (count >= 0 || errno != EINTR) {
				return count > 0;
			}
		}
	}

private:
	gpud::Descriptor _descriptor;
};


int
millisecondsUntil(Clock::time_point end) noexcept {
	auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
	return left > 0 ? static_cast<int>(left) : 0;
}


/// @return An open socket, or one that is not, with errno.
Socket
connectTo(sockaddr const* address, socklen_t size, Clock::time_point end) noexcept {
	auto socket = Socket{::socket(address->sa_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
	if (!socket.isOpen()) {
		return socket;
	}
	if (::connect(socket.get(), address, size) != 0) {
		auto error = errno;
		if (error == EINPROGRESS) {
			auto length = socklen_t{sizeof(error)};
			error		= ETIMEDOUT;
			if (socket.wait(POLLOUT, millisecondsUntil(end))) {
				::getsockopt(socket.get(), SOL_SOCKET, SO_ERROR, &error, &length);
			}
		}
		if (error != 0) {
			errno = error;
			return Socket{-1};
		}
	}

	return socket;
}


class PlainStream final : public Stream {
public:
	explicit PlainStream(Socket&& socket) noexcept
		: _socket{mv(socket)} {}

	size_t receive(MutableMemoryView dest) noexcept override {
		while (true) {
			auto const count = ::recv(_socket.get(), dest.dataAddress(), dest.size(), 0);
			if (count >= 0) {
				return static_cast<size_t>(count);
			}
			if (errno != EINTR && (errno != EAGAIN || !_socket.wait(POLLIN))) {
				return 0;
			}
		}
	}

	bool send(MemoryView data) noexcept override {
		auto const* from = data.begin();
		for (auto left = static_cast<size_t>(data.size()); left > 0;) {
			auto const count = ::send(_socket.get(), from, left, MSG_NOSIGNAL);
			if (count >= 0) {
				from += count;
				left -= static_cast<size_t>(count);
			} else if (errno != EINTR && (errno != EAGAIN || !_socket.wait(POLLOUT))) {
				return false;
			}
		}
		return true;
	}

	void shutdown() noexcept override { ::shutdown(_socket.get(), SHUT_RDWR); }

private:
	Socket _socket;
};


/// The socket for OpenSSL. Its own writes without MSG_NOSIGNAL, and so the end of a server would end this program too.
namespace quiet {

int
descriptorOf(BIO* bio) noexcept {
	return static_cast<Socket const*>(BIO_get_data(bio))->get();
}

int
write(BIO* bio, char const* data, int size) noexcept {
	auto const count = ::send(descriptorOf(bio), data, static_cast<size_t>(size), MSG_NOSIGNAL);
	BIO_clear_retry_flags(bio);
	if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
		BIO_set_retry_write(bio);
	}
	return static_cast<int>(count);
}

int
read(BIO* bio, char* dest, int size) noexcept {
	auto const count = ::recv(descriptorOf(bio), dest, static_cast<size_t>(size), 0);
	BIO_clear_retry_flags(bio);
	if (count < 0 && (errno == EAGAIN || errno == EINTR)) {
		BIO_set_retry_read(bio);
	}
	return static_cast<int>(count);
}

long  // NOLINT(runtime/int): as OpenSSL wants
control(BIO*, int what, long, void*) noexcept {  // NOLINT(runtime/int)
	return what == BIO_CTRL_FLUSH ? 1 : 0;  // Nothing is kept here
}

/// @return Nullptr without memory. It exists once, and for as long as the program.
BIO_METHOD const*
method() noexcept {
	static auto const* const made = []() -> BIO_METHOD* {
		auto* const own = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "socket without signals");
		if (own) {
			BIO_meth_set_write(own, &write);
			BIO_meth_set_read(own, &read);
			BIO_meth_set_ctrl(own, &control);
		}
		return own;
	}();
	return made;
}

}  // namespace quiet


struct FreeSsl {
	void operator() (SSL* ssl) const noexcept { SSL_free(ssl); }
	void operator() (SSL_CTX* context) const noexcept { SSL_CTX_free(context); }
};

/// OpenSSL allows one thread at a time for a connection. So none of them waits in it, but for the socket.
class TlsStream final : public Stream {
public:
	TlsStream(Socket&& socket, std::unique_ptr<SSL_CTX, FreeSsl> context, std::unique_ptr<SSL, FreeSsl> ssl) noexcept
		: _socket{mv(socket)}
		, _context{mv(context)}
		, _ssl{mv(ssl)} {}

	size_t receive(MutableMemoryView dest) noexcept override {
		auto count = size_t{0};
		auto isOk  = repeat([&]() { return SSL_read_ex(_ssl.get(), dest.dataAddress(), dest.size(), &count); }, {});
		return isOk ? count : 0;
	}

	bool send(MemoryView data) noexcept override {
		auto const* from = data.begin();
		for (auto left = static_cast<size_t>(data.size()); left > 0;) {
			auto count = size_t{0};
			if (!repeat([&]() { return SSL_write_ex(_ssl.get(), from, std::min(left, MostAtOnce), &count); }, {})) {
				return false;
			}
			from += count;
			left -= count;
		}
		return true;
	}

	void shutdown() noexcept override { ::shutdown(_socket.get(), SHUT_RDWR); }

	/// The socket belongs to this, so its place is only known now.
	void use(BIO& bio) noexcept {
		BIO_set_data(&bio, &_socket);
		BIO_set_init(&bio, 1);
	}

	bool agree(Clock::time_point end) noexcept {
		return repeat([&]() { return SSL_connect(_ssl.get()); }, end);
	}

	/// The account is the first part of an address in the certificate, as for mount.9ps.
	std::string account() const override {
		auto const* const certificate = SSL_get_certificate(_ssl.get());
		auto			  result	  = std::string{};
		if (!certificate) {
			return result;
		}
		auto* const names = X509_get1_email(const_cast<X509*>(certificate));
		if (names && sk_OPENSSL_STRING_num(names) > 0) {
			result = sk_OPENSSL_STRING_value(names, 0);
			result.resize(std::min(result.find('@'), result.size()));
		}
		X509_email_free(names);
		return result;
	}

private:
	/// So that whoever receives need not wait for long for the other.
	static constexpr size_t MostAtOnce = 64 * 1024;

	template <typename F>
	bool repeat(F&& f, Optional<Clock::time_point> end) noexcept {
		while (true) {
			auto wanted = 0;
			{
				auto const lock = std::lock_guard{_mutex};
				ERR_clear_error();
				auto const result = f();
				if (result == 1) {
					return true;
				}
				auto const error = SSL_get_error(_ssl.get(), result);
				wanted			 = error == SSL_ERROR_WANT_READ ? POLLIN : error == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
			}
			if (wanted == 0 || !_socket.wait(wanted, end ? millisecondsUntil(*end) : -1)) {
				return false;
			}
		}
	}

	Socket							  _socket;
	std::unique_ptr<SSL_CTX, FreeSsl> _context;
	std::unique_ptr<SSL, FreeSsl>	  _ssl;
	std::mutex						  _mutex{};
};


ninepgpu::Result<std::unique_ptr<Stream>>
connectUnix(std::string const& path) {
	auto address = sockaddr_un{.sun_family = AF_UNIX, .sun_path = {}};
	if (path.size() >= sizeof(address.sun_path)) {
		return errorOf(ENAMETOOLONG, "connect");
	}
	std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
	auto socket = connectTo(reinterpret_cast<sockaddr const*>(&address), sizeof(address), Clock::now() + ConnectTime);
	if (!socket.isOpen()) {
		return errorOf(errno, "connect");
	}

	return Ok(std::unique_ptr<Stream>{std::make_unique<PlainStream>(mv(socket))});
}


ninepgpu::Result<std::unique_ptr<Stream>>
connectTls(Address const& address) {
	auto const end = Clock::now() + ConnectTime;
	// Threads can still be at work when a program ends, and it may be in a library that nobody asks
	OPENSSL_init_ssl(OPENSSL_INIT_NO_ATEXIT, nullptr);
	auto context = std::unique_ptr<SSL_CTX, FreeSsl>{SSL_CTX_new(TLS_client_method())};
	if (!context) {
		return errorOf(ENOMEM, "tls");
	}
	auto const file = [&](char const* name) { return address.keys + '/' + name; };
	SSL_CTX_set_min_proto_version(context.get(), TLS1_3_VERSION);
	SSL_CTX_set_mode(context.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
	SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
	if (SSL_CTX_use_certificate_chain_file(context.get(), file("client.crt").c_str()) != 1 ||
		SSL_CTX_use_PrivateKey_file(context.get(), file("client.key").c_str(), SSL_FILETYPE_PEM) != 1) {
		return errorOf(ENOKEY, "client.crt or client.key");
	}
	if (SSL_CTX_load_verify_locations(context.get(), file("server-ca.crt").c_str(), nullptr) != 1) {
		return errorOf(ENOKEY, "server-ca.crt");
	}

	auto ssl	  = std::unique_ptr<SSL, FreeSsl>{SSL_new(context.get())};
	auto numbers  = in6_addr{};
	auto isNumber = ::inet_pton(AF_INET, address.host.c_str(), &numbers) == 1 ||
					::inet_pton(AF_INET6, address.host.c_str(), &numbers) == 1;
	if (!ssl || (isNumber ? X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl.get()), address.host.c_str()) != 1
						  : SSL_set1_host(ssl.get(), address.host.c_str()) != 1 ||
								SSL_ctrl(ssl.get(), SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name,
										 const_cast<char*>(address.host.c_str())) != 1)) {
		return errorOf(EINVAL, "host");
	}

	auto	  hints	  = addrinfo{};
	addrinfo* found	  = nullptr;
	hints.ai_socktype = SOCK_STREAM;
	if (::getaddrinfo(address.host.c_str(), std::to_string(uint32{address.port}).c_str(), &hints, &found) != 0) {
		return errorOf(EHOSTUNREACH, "host");
	}
	auto socket = Socket{-1};
	auto error	= EHOSTUNREACH;
	for (auto const* each = found; each && !socket.isOpen(); each = each->ai_next) {
		socket = connectTo(each->ai_addr, each->ai_addrlen, end);
		error  = errno;
	}
	::freeaddrinfo(found);
	if (!socket.isOpen()) {
		return errorOf(error, "connect");
	}

	// Requests are small, and wait for answers. And nobody else notices that a server has lost its power
	auto const set = [&](int level, int option, int value) {
		::setsockopt(socket.get(), level, option, &value, sizeof(value));
	};
	set(IPPROTO_TCP, TCP_NODELAY, 1);
	set(SOL_SOCKET, SO_KEEPALIVE, 1);
	set(IPPROTO_TCP, TCP_KEEPIDLE, 30);
	set(IPPROTO_TCP, TCP_KEEPINTVL, 10);
	set(IPPROTO_TCP, TCP_KEEPCNT, 3);

	auto* const bio = quiet::method() ? BIO_new(quiet::method()) : nullptr;
	if (!bio) {
		return errorOf(ENOMEM, "tls");
	}
	SSL_set_bio(ssl.get(), bio, bio);
	auto stream = std::make_unique<TlsStream>(mv(socket), mv(context), mv(ssl));
	stream->use(*bio);
	if (!stream->agree(end)) {
		return errorOf(EACCES, "tls");
	}

	return Ok(std::unique_ptr<Stream>{mv(stream)});
}

}  // anonymous namespace


ninepgpu::Result<std::unique_ptr<Stream>>
Stream::connect(Address const& address) {
	return address.socketPath.empty() ? connectTls(address) : connectUnix(address.socketPath);
}
