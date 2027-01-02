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
 * lib9pgpu-client: bytes to and from a server
 *	@file		stream.hpp
 ******************************************************************************/
#pragma once
#ifndef NINEPGPU_STREAM_HPP
#define NINEPGPU_STREAM_HPP

#include <solace/error.hpp>
#include <solace/memoryView.hpp>
#include <solace/mutableMemoryView.hpp>
#include <solace/result.hpp>
#include <solace/types.hpp>

#include <memory>
#include <string>


namespace ninepgpu {

using Solace::Error;
template <typename T>
using Result = Solace::Result<T, Error>;

/// Where a server is, and what it needs to let us in.
struct Address {
	static constexpr Solace::uint16 DefaultPort = 5641;

	std::string	   socketPath{};  //!< Of a Unix socket, or empty for TLS over TCP
	std::string	   host{};
	Solace::uint16 port{DefaultPort};
	std::string	   keys{};  //!< A directory with client.crt, client.key and server-ca.crt, as 9p-gpu-keys makes it
};


/**
 * A connection. One thread can receive while others send, one at a time. Nobody waits for ever for a server that is
 * gone: the system tries whether it is there.
 */
class Stream {
public:
	/// Connect, and agree on keys. It gives up after 10 s.
	static auto connect(Address const& address) -> Result<std::unique_ptr<Stream>>;

	virtual ~Stream() = default;

	Stream(Stream const&)			  = delete;
	Stream& operator= (Stream const&) = delete;

	/// Wait for some bytes. @return Their number, or 0 if there will be none.
	virtual size_t receive(Solace::MutableMemoryView dest) noexcept = 0;

	/// Send all. @return False if the connection is broken.
	virtual bool send(Solace::MemoryView data) noexcept = 0;

	/// End both directions. Threads that wait return. Any thread can call this.
	virtual void shutdown() noexcept = 0;

	/// For which account of the server the certificate is, or empty.
	virtual std::string account() const { return {}; }

protected:
	Stream() = default;
};

}  // End of namespace ninepgpu
#endif  // NINEPGPU_STREAM_HPP
