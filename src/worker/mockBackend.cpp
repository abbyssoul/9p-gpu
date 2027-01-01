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
#include "mockBackend.hpp"

#include <solace/posixErrorDomain.hpp>

#include <cstring>

using namespace Solace;
using namespace gpud::worker;


namespace {

constexpr auto GiB	  = uint64{1024 * 1024 * 1024};
constexpr auto Device = DeviceInfo{.memoryBytes = 8 * GiB, .largestBuffer = 2 * GiB};

}  // anonymous namespace


DeviceInfo
MockBackend::info() {
	return Device;
}


MockBackend::Result
MockBackend::allocate(BufferId buffer, uint64 bytes, BufferAccess) {
	if (bytes > Device.memoryBytes - _usedBytes) {
		return makeError(GenericError::NOMEM, "mock:allocate");
	}

	// Large memory that calloc returns only exists once it is used. So tests can have more than the computer
	auto memory = std::unique_ptr<byte[], Releaser>{static_cast<byte*>(std::calloc(bytes, 1))};
	if (!memory) {
		return makeError(GenericError::NOMEM, "mock:allocate");
	}
	if (!_buffers.try_emplace(buffer, Buffer{mv(memory), bytes}).second) {
		return makeError(GenericError::INVAL, "mock:allocate");
	}
	_usedBytes += bytes;

	return Ok();
}


MockBackend::Result
MockBackend::free(BufferId buffer) {
	auto const found = _buffers.find(buffer);
	if (found == _buffers.end()) {
		return makeError(GenericError::NOENT, "mock:free");
	}
	_usedBytes -= found->second.bytes;
	_buffers.erase(found);

	return Ok();
}


Solace::Result<byte*, Error>
MockBackend::find(BufferId buffer, uint64 offset, uint64 count) {
	auto const found = _buffers.find(buffer);
	if (found == _buffers.end()) {
		return makeError(GenericError::NOENT, "mock:buffer");
	}
	auto const& [memory, bytes] = found->second;
	if (offset > bytes || count > bytes - offset) {
		return makeError(GenericError::INVAL, "mock:buffer");
	}

	return Ok(memory.get() + offset);
}


MockBackend::Result
MockBackend::write(BufferId buffer, uint64 offset, MemoryView data) {
	return find(buffer, offset, data.size()).then([&](byte* to) { std::memcpy(to, data.begin(), data.size()); });
}


MockBackend::Result
MockBackend::read(BufferId buffer, uint64 offset, MutableMemoryView dest) {
	return find(buffer, offset, dest.size()).then([&](byte* from) {
		std::memcpy(dest.dataAddress(), from, dest.size());
	});
}
