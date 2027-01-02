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
 * 9p-gpud: speed of transfers and commands between the daemon's threads and a worker, without 9P
 *	@file		test/bench/transfers.cpp
 ******************************************************************************/
#include "supervisor.hpp"
#include "workerProcess.hpp"

#include <solace/output_utils.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <memory>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

using namespace Solace;
using namespace gpud;


namespace {

using Clock = std::chrono::steady_clock;
using Bytes = std::vector<byte>;

constexpr auto MiB		   = uint64{1024 * 1024};
constexpr auto MostThreads = 16;
constexpr auto PartSize	   = 16 * MiB;  // Of the buffer, for each thread
constexpr auto TimeOfEach  = std::chrono::milliseconds{300};

[[noreturn]] void
fail(char const* what, Error const& error) {
	std::cerr << what << ": " << error << '\n';
	std::exit(EXIT_FAILURE);
}

/// What belongs to a place of the buffer, so that it is noticed if it gets to another one.
Bytes
makeContent(int thread) {
	auto result = Bytes(PartSize);
	for (auto i = size_t{0}; i < result.size(); i += sizeof(uint64)) {
		auto const value = static_cast<uint64>(thread) << 32 | i;
		std::memcpy(result.data() + i, &value, sizeof(value));
	}

	return result;
}

/// Transfer parts of some size for a while, in several threads.
void
measure(GpuContext& context, BufferId buffer, std::vector<Bytes> const& contents, bool writes, uint64 size,
		int threadCount) {
	auto	   count  = std::atomic<uint64>{0};
	auto	   isOver = std::atomic<bool>{false};
	auto const began  = Clock::now();
	{
		auto threads = std::vector<std::jthread>{};
		for (auto thread = 0; thread < threadCount; ++thread) {
			threads.emplace_back([&, thread]() {
				auto const& content = contents[static_cast<size_t>(thread)];
				auto		data	= Bytes(size);
				auto		offset	= uint64{0};
				auto		done	= uint64{0};
				while (!isOver) {
					auto const place = static_cast<uint64>(thread) * PartSize + offset;
					auto	   moved = writes ? context.write(buffer, place, wrapMemory(content.data() + offset, size))
											  : context.read(buffer, place, wrapMemory(data.data(), size));
					if (!moved) {
						fail("transfer", moved.getError());
					}
					if (!writes && std::memcmp(data.data(), content.data() + offset, size) != 0) {
						std::cerr << "The data is wrong\n";
						std::exit(EXIT_FAILURE);
					}
					++done;
					offset = offset + 2 * size <= PartSize ? offset + size : 0;
				}
				count += done;
			});
		}
		std::this_thread::sleep_for(TimeOfEach);
		isOver = true;
	}
	auto const seconds = std::chrono::duration<double>(Clock::now() - began).count();
	auto const done	   = static_cast<double>(count);
	std::cout << std::format("{:5} {:8} bytes, {:2} threads: {:8.1f} us each, {:7.0f} MiB/s\n",
							 writes ? "write" : "read", size, threadCount, seconds * 1e6 * threadCount / done,
							 done * static_cast<double>(size) / seconds / static_cast<double>(MiB));
}

/// Counts the commands that are under way.
struct Commands final : public ContextObserver {
	void onStarted(GpuContext&) noexcept override {}
	void onFinished(GpuContext&, CommandResult const& result) noexcept override {
		if (result.status != 0) {
			hasFailed = true;
		}
		places.release();
	}

	static constexpr auto Most = std::ptrdiff_t{worker::MaxCommands};

	std::counting_semaphore<Most> places{Most};
	std::atomic<bool>			  hasFailed{false};
};

/// Run a kernel with nearly nothing to do for a while, with some of them under way.
void
measureCommands(GpuContext& context, Commands& commands, KernelRun const& kernel, std::ptrdiff_t atOnce) {
	for (auto i = atOnce; i < Commands::Most; ++i) {
		commands.places.acquire();
	}
	auto	   count = uint64{0};
	auto const began = Clock::now();
	while (Clock::now() - began < TimeOfEach) {
		commands.places.acquire();
		if (auto accepted = context.run(kernel, 0); !accepted) {
			fail("run", accepted.getError());
		}
		++count;
	}
	for (auto i = std::ptrdiff_t{0}; i < atOnce; ++i) {  // Until the last one is done
		commands.places.acquire();
	}
	auto const seconds = std::chrono::duration<double>(Clock::now() - began).count();
	commands.places.release(Commands::Most);
	if (commands.hasFailed) {
		std::cerr << "A command has failed\n";
		std::exit(EXIT_FAILURE);
	}
	std::cout << std::format("kernel, {:2} at once: {:8.1f} us each\n", atOnce,
							 seconds * 1e6 / static_cast<double>(count));
}

}  // anonymous namespace


/// Arguments: name of a backend and number of a device, by default "mock" and 0.
int
main(int argc, char const* argv[]) {
	auto const backend = std::string{argc > 1 ? argv[1] : "mock"};
	auto const device  = static_cast<uint16>(argc > 2 ? std::atoi(argv[2]) : 0);

	auto program = findWorkerProgram().then(openWorkerProgram);
	if (!program) {
		fail("worker", program.getError());
	}
	auto processes	= WorkerProcesses{};
	auto supervisor = Supervisor::make(program.moveResult(), {}, processes, nullptr);
	if (!supervisor) {
		fail("supervisor", supervisor.getError());
	}
	auto const size		= MostThreads * PartSize;
	auto const quota	= std::make_shared<ShareQuota>(1, size);
	auto const commands = std::make_shared<Commands>();
	auto	   made =
		(*supervisor)
			->makeContext({.backend = backend.c_str(), .device = device, .sharedBytes = 32 * MiB, .observer = commands},
						  ShareQuota::takePlace(quota).move());
	if (!made) {
		fail("context", made.getError());
	}
	auto const context = made.moveResult();
	if (auto started = (*supervisor)->start(*context); !started) {
		fail("start", started.getError());
	}
	auto buffer = context->allocate(size);
	if (!buffer) {
		fail("alloc", buffer.getError());
	}
	auto contents = std::vector<Bytes>{};
	for (auto thread = 0; thread < MostThreads; ++thread) {
		auto const& content = contents.emplace_back(makeContent(thread));
		if (auto written = context->write(*buffer, static_cast<uint64>(thread) * PartSize,
										  wrapMemory(content.data(), content.size()));
			!written) {
			fail("write", written.getError());
		}
	}

	for (auto const bytes : {uint64{8}, uint64{4096}, uint64{65536}, MiB}) {
		for (auto const threads : {1, 4, 8, MostThreads}) {
			measure(*context, *buffer, contents, true, bytes, threads);
			measure(*context, *buffer, contents, false, bytes, threads);
		}
	}

	auto fill		  = KernelRun{.nameSize = 4, .argumentCount = 2, .global = {1}, .name = {'f', 'i', 'l', 'l'}};
	fill.arguments[0] = {.kind = KernelArgument::Kind::Buffer, .value = *buffer};
	fill.arguments[1] = {.kind = KernelArgument::Kind::Value, .size = 4, .value = 77};
	for (auto const atOnce : {1, 8, 64}) {
		measureCommands(*context, *commands, fill, atOnce);
	}
	context->end(EndReason::Closed);

	return EXIT_SUCCESS;
}
