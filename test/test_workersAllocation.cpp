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
 * 9p-gpud unit tests: to transfer data, run commands, and end and free a context takes no memory
 *	@file		test/test_workersAllocation.cpp
 ******************************************************************************/
#include "supervisor.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <semaphore>
#include <string_view>
#include <thread>
#include <vector>

#include <signal.h>

using namespace Solace;
using namespace gpud;


namespace {

std::atomic<bool> failsAllocations{false};
std::atomic<int>  failures{0};
std::atomic<int>  finished{0};
std::atomic<int>  started{0};

struct Observer final : public ContextObserver {
	void onStarted(GpuContext&) noexcept override { ++started; }
	void onFinished(GpuContext&, CommandResult const&) noexcept override { ++finished; }
};

/// Compilers leave out an allocation that nobody uses. Clang even did so with a call through a local volatile pointer.
void* volatile kept{nullptr};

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


/// All threads are without memory: those that transfer data, that wait for a worker, and that end contexts, and the
/// supervisor until all were reaped.
int
main() {
	constexpr auto Count = 20;
	constexpr auto Size	 = size_t{3'000'000};

	auto program = findWorkerProgram().then(openWorkerProgram);
	if (!program) {
		std::cerr << "There is no worker to test with\n";
		return 1;
	}

	auto observer	= std::make_shared<Observer>();
	auto processes	= WorkerProcesses{};
	auto supervisor = Supervisor::make(program.moveResult(), {}, processes, nullptr);
	auto quota		= std::make_shared<ShareQuota>(Count + 1, uint64{1} << 30);
	auto contexts	= std::vector<std::shared_ptr<GpuContext>>{};
	auto buffers	= std::vector<BufferId>{};
	for (uint32 i = 0; i < Count; ++i) {
		auto context =
			(*supervisor)
				->makeContext({.id = i, .backend = "mock", .observer = observer}, ShareQuota::takePlace(quota).move());
		if (!context || !(*supervisor)->start(**context)) {
			std::cerr << "A worker did not start\n";
			return 1;
		}
		contexts.push_back(context.moveResult());
		buffers.push_back(contexts.back()->allocate(Size).moveResult());
	}

	auto neverStarted =
		(*supervisor)
			->makeContext({.id = Count, .backend = "mock", .observer = observer}, ShareQuota::takePlace(quota).move())
			.moveResult();

	auto const data		 = std::vector<byte>(Size, byte{7});
	auto	   found	 = std::vector<byte>(Size);
	auto	   areToWait = std::counting_semaphore<Count>{0};
	auto	   canceled	 = std::atomic<int>{0};
	auto	   waiting	 = std::vector<std::jthread>{};
	for (auto i = size_t{0}; i < Count; ++i) {
		waiting.emplace_back([&, i]() {
			areToWait.acquire();
			::kill(contexts[i]->processId(), SIGSTOP);
			canceled += !contexts[i]->write(buffers[i], 0, wrapMemory(data.data(), Size));
		});
	}

	failsAllocations  = true;
	auto const canNot = []() {  // Or this would test nothing
		try {
			kept = ::operator new (1);
			::operator delete (kept);
			return false;
		} catch (std::bad_alloc const&) { return true; }
	}();
	failures = 0;

	auto const wasCopied = contexts[0]->write(buffers[0], 0, wrapMemory(data.data(), Size)).isOk() &&
						   contexts[0]->read(buffers[0], 0, wrapMemory(found.data(), Size)).isOk() && found == data;
	// One command that finishes, and one for each context that is left when it ends
	auto hang = KernelRun{.nameSize = 4, .global = {1}, .name = {'h', 'a', 'n', 'g'}};
	auto nap  = KernelRun{.nameSize = 8, .argumentCount = 1, .global = {1}};
	std::ranges::copy(std::string_view{"sleep_ms"}, nap.name.begin());
	nap.arguments[0]  = {.size = 4, .value = 1};
	auto const wasRun = contexts[0]->run(nap, 1).isOk();
	while (wasRun && finished == 0) {
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}
	auto accepted = 0;
	for (auto const& context : contexts) {
		accepted += context->run(hang, 1).isOk();
	}
	areToWait.release(Count);
	std::this_thread::sleep_for(std::chrono::milliseconds{100});

	auto const began = std::chrono::steady_clock::now();
	for (auto i = size_t{0}; i < Count / 2; ++i) {
		contexts[i]->end(EndReason::Closed);
	}
	auto const took		 = std::chrono::steady_clock::now() - began;
	auto const waitUntil = [began](auto const& isTrue) {
		while (!isTrue() && std::chrono::steady_clock::now() - began < std::chrono::seconds{5}) {
			std::this_thread::sleep_for(std::chrono::milliseconds{1});
		}
	};
	(*supervisor)->stop();  // The others
	waitUntil([&]() { return quota->contexts() == 0 && canceled == Count; });
	waiting.clear();
	for (auto& context : contexts) {
		(*supervisor)->drop(mv(context));
	}
	(*supervisor)->drop(mv(neverStarted));
	waitUntil([&]() { return observer.use_count() == 1; });  // Each context has a reference
	failsAllocations = false;

	std::cout << "To end a context took " << std::chrono::duration<double, std::micro>{took}.count() / (Count / 2)
			  << " us\n";
	if (!canNot || !wasCopied || canceled != Count || accepted != Count || finished != Count + 1 || failures != 0 ||
		started != Count + 1 || observer.use_count() != 1 || quota->contexts() != 0) {
		std::cerr << "Fails allocations: " << canNot << ", tried: " << failures << ", copied: " << wasCopied
				  << ", canceled: " << canceled << ", finished: " << finished << ", started: " << started
				  << ", references: " << observer.use_count() << ", contexts left: " << quota->contexts() << '\n';
		return 1;
	}

	return 0;
}
