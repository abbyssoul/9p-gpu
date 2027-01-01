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
#include "sharedMemory.hpp"

#include <solace/posixErrorDomain.hpp>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace Solace;
using namespace gpud;


Solace::Result<SharedMemory, Error>
SharedMemory::make(uint64 bytes) {
	auto file = Descriptor{::memfd_create("9p-gpu", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
	if (!file.isOpen() || ::ftruncate(file.get(), static_cast<off_t>(bytes)) != 0 ||
		::fcntl(file.get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
		return makeErrno("sharedMemory:make");
	}

	return open(mv(file));
}


Solace::Result<SharedMemory, Error>
SharedMemory::open(Descriptor&& file) {
	struct stat status;
	if (::fstat(file.get(), &status) != 0) {
		return makeErrno("sharedMemory:open");
	}

	auto const size	   = static_cast<uint64>(status.st_size);
	auto*	   address = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, file.get(), 0);
	if (address == MAP_FAILED) {
		return makeErrno("sharedMemory:open");
	}

	return Ok(SharedMemory{mv(file), static_cast<byte*>(address), size});
}


SharedMemory::~SharedMemory() {
	if (_address) {
		::munmap(_address, _size);
	}
}
