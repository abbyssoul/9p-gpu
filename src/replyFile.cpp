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
#include "replyFile.hpp"

#include <algorithm>
#include <cstring>

using namespace Solace;
using namespace gpud;


gpud::Result<ReplyFile::size_type>
ReplyFile::refuse(Error&& error, size_type size) noexcept {
	if (!_isReadable) {
		return mv(error);
	}
	reply("error {} {}\n", nameOf(error).data(), error.tag().data());

	return Ok(size_type{size});
}


ReplyFile::size_type
ReplyFile::takeReply(MutableMemoryView dest) noexcept {
	auto const lock	 = std::lock_guard{_mutex};
	auto const count = std::min(size_type{dest.size()}, size_type{_size - _taken});
	if (count > 0) {
		std::memcpy(dest.dataAddress(), _reply.data() + _taken, count);
		_taken += count;
	}

	return count;
}


gpud::Result<ReplyFile::size_type>
ReplyFile::read(size_type, MutableMemoryView dest) {
	return Ok(takeReply(dest));
}


gpud::Result<void>
ReplyFile::sync() {
	return Ok();
}
