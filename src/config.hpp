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
 * 9p-gpud: configuration file
 *	@file		config.hpp
 *	@brief		Settings accepted by 9p-gpud and how text becomes that.
 ******************************************************************************/
#pragma once
#ifndef GPUD_CONFIG_HPP
#define GPUD_CONFIG_HPP

#include <apsio/log.hpp>

#include <solace/dialstring.hpp>
#include <solace/inplaceVector.hpp>
#include <solace/optional.hpp>
#include <solace/result.hpp>
#include <solace/stringView.hpp>

#include <iosfwd>


namespace gpud {

/// A GPU, and the name that clients attach to, such as "gpu0 mock:0".
struct Share {
	Solace::StringView name;
	Solace::StringView backend;
	Solace::uint16	   device{0};  //!< Its number, as the backend counts them
};


/// Files of TLS endpoints, as absolute paths. Those that are not set are empty.
struct TlsFiles {
	Solace::StringView certificate;
	Solace::StringView key;
	Solace::StringView userAuthorities;
	Solace::StringView userDomain;  //!< Not a file: domain of the email addresses in certificates
	Solace::StringView revoked;
	Solace::StringView pinnedKeys;
};


/**
 * Settings of the daemon. All text is a view of what was parsed, and lives as long as that.
 * Only settings implemented by the current phase are accepted; any others fail startup.
 */
struct Config {
	static constexpr Solace::uint32 MaxEndpoints = 8;
	static constexpr Solace::uint32 MaxShares	 = 64;
	static constexpr Solace::uint32 MostClients	 = 16 * 1024 * 1024;  //!< Largest value for "max-clients"

	/// "gpu-threads": at least one, as the server's own thread would wait for workers otherwise.
	static constexpr Solace::uint16 MinGpuThreads	  = 1;
	static constexpr Solace::uint16 DefaultGpuThreads = 16;

	/// "send-threads": they encrypt and send what is large, so that others need not wait for it.
	static constexpr Solace::uint16 DefaultSendThreads = 2;

	Solace::InplaceVector<Solace::DialString, MaxEndpoints> endpoints;
	Solace::InplaceVector<Share, MaxShares>					shares;

	bool	 acceptsCertificates{false};  //!< "auth: certificate"
	bool	 acceptsLocalUsers{false};  //!< "auth: local"
	TlsFiles tls;

	Solace::Optional<bool> usesKernelTls;  //!< "tls-kernel": yes if it is not given

	Solace::uint32					 maxClients{16};
	Solace::uint32					 memoryMiB{512};
	Solace::Optional<Solace::uint32> reserveMiB;  //!< "reserve-mib": MemoryGuard::defaultReserve if omitted
	Solace::Optional<Solace::uint16> gpuThreads;  //!< "gpu-threads": DefaultGpuThreads if omitted
	Solace::Optional<Solace::uint16> sendThreads;  //!< "send-threads": DefaultSendThreads if omitted

	// For each share
	Solace::Optional<Solace::uint32> vramMiB;  //!< "vram-mib": if omitted, all that the device has
	Solace::uint32					 maxContexts{16};

	// For each context
	Solace::Optional<Solace::uint32> vramPerContextMiB;  //!< "vram-per-context-mib": if omitted, that of the share
	Solace::uint32					 maxBuffers{256};  //!< "max-buffers-per-context"
	Solace::uint32					 maxPrograms{64};  //!< "max-programs-per-context"
	Solace::uint32					 maxQueues{4};  //!< "max-queues-per-context"
	Solace::uint32					 stagingMiB{32};
	Solace::uint32					 kernelTimeoutMs{10000};  //!< "kernel-timeout-ms", for each command of a queue
	Solace::uint32					 buildTimeoutMs{60000};  //!< "build-timeout-ms"

	bool confinesWorkers{true};  //!< "worker-confinement"

	apsio::LogLevel logLevel{apsio::LogLevel::Info};
};


/// Why a text is not a valid configuration.
struct Problem {
	Solace::uint32		  line{0};  //!< From 1, or 0 if it is not about one line
	Solace::StringView	  key;  //!< Setting it is about, or empty
	Solace::StringLiteral reason;
};

std::ostream& operator<< (std::ostream& out, Problem const& problem);


/**
 * Parse and check a configuration. Everything that would leave a server less protected than its administrator thinks is
 * a problem: an unknown setting, one that has no effect, one that is given twice, or a missing one.
 * @param text Text of a configuration file. The result refers to it.
 */
[[nodiscard]]
Solace::Result<Config, Problem> parseConfig(Solace::StringView text) noexcept;

}  // End of namespace gpud
#endif  // GPUD_CONFIG_HPP
