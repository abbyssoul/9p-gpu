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
 * 9p-gpud unit tests: to end a context takes no memory
 *	@file		test/test_workersAllocation.cpp
 ******************************************************************************/
#include "supervisor.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <thread>
#include <vector>

using namespace Solace;
using namespace gpud;


namespace {

std::atomic<bool> failsAllocations{false};
std::atomic<int>  failures{0};

}  // anonymous namespace


[[gnu::noinline]] void*
operator new (std::size_t size) {
	if (failsAllocations) {
		++failures;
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


/// All threads are without memory while contexts end: whoever ends them, and the supervisor until they were reaped.
int
main() {
	constexpr auto Count = 20;

	auto program = findWorkerProgram().then(openWorkerProgram);
	if (!program) {
		std::cerr << "There is no worker to test with\n";
		return 1;
	}

	auto processes	= WorkerProcesses{};
	auto supervisor = Supervisor::make(program.moveResult(), {}, processes, nullptr);
	auto quota		= std::make_shared<ShareQuota>(Count);
	auto contexts	= std::vector<std::shared_ptr<GpuContext>>{};
	for (uint32 i = 0; i < Count; ++i) {
		auto context = (*supervisor)
						   ->makeContext({.id = i, .backend = "mock", .device = 0, .sharedBytes = 4096},
										 ShareQuota::takePlace(quota).move());
		if (!context || !(*supervisor)->start(**context)) {
			std::cerr << "A worker did not start\n";
			return 1;
		}
		contexts.push_back(context.moveResult());
	}

	failsAllocations  = true;
	auto const canNot = []() {  // Or this would test nothing
		try {
			::operator delete (::operator new (1));  // A new expression could be optimized away
			return false;
		} catch (std::bad_alloc const&) { return true; }
	}();
	failures		 = 0;
	auto const began = std::chrono::steady_clock::now();
	for (auto const& context : contexts) {
		context->end(EndReason::Closed);
	}
	auto const took = std::chrono::steady_clock::now() - began;
	while (quota->contexts() > 0 && std::chrono::steady_clock::now() - began < std::chrono::seconds{5}) {
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}
	contexts.clear();
	failsAllocations = false;

	std::cout << "To end a context took " << std::chrono::duration<double, std::micro>{took}.count() / Count << " us\n";
	if (!canNot || failures != 0 || quota->contexts() != 0) {
		std::cerr << "Fails allocations: " << canNot << ", tried: " << failures
				  << ", contexts left: " << quota->contexts() << '\n';
		return 1;
	}

	return 0;
}
