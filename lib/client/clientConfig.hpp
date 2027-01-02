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
 * lib9pgpu-client: which GPUs there are
 *	@file		clientConfig.hpp
 ******************************************************************************/
#pragma once
#ifndef NINEPGPU_CLIENTCONFIG_HPP
#define NINEPGPU_CLIENTCONFIG_HPP

#include "stream.hpp"

#include <string>
#include <string_view>
#include <vector>


namespace ninepgpu {

/// A GPU that can be used: a share of a server.
struct RemoteGpu {
	Address		address{};
	std::string share{};
};

/// What a file with settings has, or why it can not be used.
struct ClientConfig {
	std::vector<RemoteGpu> gpus{};
	std::string			   error{};  //!< For people. If there is one, there are no GPUs
};

/**
 * Lines of "gpu: <address> <share> [<directory of keys>]". An address is "unix:<path>", or "tls:<host>[:<port>]", which
 * needs the directory that 9p-gpu-keys has made. '#' begins a comment. Everything else is an error.
 * @param directory Where the file is. That of keys can be relative to it.
 */
ClientConfig parseClientConfig(std::string_view text, std::string const& directory = ".");

/// Read the file that NINEPGPU_CONFIG names, or ~/.config/9p-gpu/client.conf, or /etc/9p-gpu/client.conf. Without any,
/// there are no GPUs and no error.
ClientConfig readClientConfig();

}  // End of namespace ninepgpu
#endif  // NINEPGPU_CLIENTCONFIG_HPP
