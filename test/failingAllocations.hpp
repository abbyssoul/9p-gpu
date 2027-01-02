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
 * 9p-gpud unit tests: a program that can be without memory
 *	@file		test/failingAllocations.hpp
 *	@brief		Replaces operator new, so that only one source file of a program can include this.
 ******************************************************************************/
#pragma once
#ifndef GPUD_TEST_FAILINGALLOCATIONS_HPP
#define GPUD_TEST_FAILINGALLOCATIONS_HPP

#include <atomic>
#include <cstdlib>
#include <new>


namespace gpud::test {

inline std::atomic<bool> failsAllocations{false};
inline std::atomic<int>	 failures{0};

/// Compilers leave out an allocation that nobody uses. Clang even did so with a call through a local volatile pointer.
inline void* volatile kept{nullptr};

/// Whether an allocation fails now.
inline bool
cannotAllocate() {
	try {
		kept = ::operator new (1);
		::operator delete (kept);
		return false;
	} catch (std::bad_alloc const&) { return true; }
}

}  // End of namespace gpud::test


[[gnu::noinline]] void*
operator new (std::size_t size) {
	if (gpud::test::failsAllocations) {
		++gpud::test::failures;
		throw std::bad_alloc{};
	}
	auto* const memory = std::malloc(size ? size : 1);
	if (!memory) {
		throw std::bad_alloc{};
	}
	return memory;
}

[[gnu::noinline]] void
operator delete (void* memory) noexcept {
	std::free(memory);
}

[[gnu::noinline]] void
operator delete (void* memory, std::size_t) noexcept {
	std::free(memory);
}

#endif  // GPUD_TEST_FAILINGALLOCATIONS_HPP
