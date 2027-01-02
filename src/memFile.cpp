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
#include "memFile.hpp"

using namespace Solace;
using namespace gpud;


gpud::Result<MemFile::size_type>
MemFile::read(size_type offset, MutableMemoryView dest) {
	auto const context = _context.lock();

	return context ? context->gpu().read(_buffer, offset, dest) : errorFor(EndReason::Closed);
}


gpud::Result<MemFile::size_type>
MemFile::write(size_type offset, MemoryView src) {
	auto const context = _context.lock();

	return context ? context->gpu().write(_buffer, offset, src) : errorFor(EndReason::Closed);
}


gpud::Result<void>
MemFile::sync() {
	return Ok();
}


gpud::Result<SourceFile::size_type>
SourceFile::read(size_type offset, MutableMemoryView dest) {
	auto const context = _context.lock();

	return context ? context->gpu().readSource(_program, offset, dest) : errorFor(EndReason::Closed);
}


gpud::Result<SourceFile::size_type>
SourceFile::write(size_type offset, MemoryView src) {
	auto const context = _context.lock();

	return context ? context->gpu().writeSource(_program, offset, src) : errorFor(EndReason::Closed);
}


gpud::Result<void>
SourceFile::sync() {
	return Ok();
}


gpud::Result<void>
SourceFile::clear() noexcept {
	auto const context = _context.lock();

	return context ? context->gpu().emptySource(_program) : errorFor(EndReason::Closed);
}
