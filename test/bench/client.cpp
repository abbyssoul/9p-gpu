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
 * lib9pgpu-client: speed of transfers, batches, and small requests beside them
 *	@file		test/bench/client.cpp
 *	@brief		For the first GPU of client.conf, or that of NINEPGPU_CONFIG. Data is compared, as errors can be fast
 * too.
 ******************************************************************************/
#include "clientConfig.hpp"
#include "gpu.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace ninepgpu;
namespace command = gpud::command;


namespace {

using Clock = std::chrono::steady_clock;

constexpr auto BufferBytes	= size_t{64} << 20;
constexpr auto TimeOfEach	= std::chrono::seconds{2};
constexpr auto SmallBytes	= size_t{16};
constexpr auto FewestValues = size_t{20};

void
check(int error, char const* what) {
	if (error != 0) {
		std::cerr << what << ": " << std::strerror(error) << '\n';
		std::exit(EXIT_FAILURE);
	}
}

template <typename T>
T
orFail(Result<T>&& result, char const* what) {
	if (!result) {
		std::cerr << what << ": " << result.getError().tag().data() << '\n';
		std::exit(EXIT_FAILURE);
	}
	return result.moveResult();
}

double
millisecondsSince(Clock::time_point start) {
	return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// Do something again and again. @return The middle time, and that of the slowest hundredth.
template <typename F>
std::string
timesOf(F&& work) {
	auto	   times = std::vector<double>{};
	auto const end	 = Clock::now() + TimeOfEach;
	while (times.size() < FewestValues || Clock::now() < end) {
		auto const start = Clock::now();
		work();
		times.push_back(millisecondsSince(start));
	}
	std::ranges::sort(times);
	return std::format("{:9.3f} ms, 99% within {:.3f} ms, of {}", times[times.size() / 2],
					   times[times.size() * 99 / 100], times.size());
}

template <typename F>
std::string
speedOf(F&& work) {
	auto	   count = 0;
	auto const start = Clock::now();
	while (Clock::now() - start < TimeOfEach) {
		work();
		++count;
	}
	return std::format("{:9.0f} MB/s", static_cast<double>(BufferBytes) * count / 1e3 / millisecondsSince(start));
}

}  // namespace


int
main() {
	auto const config = readClientConfig();
	if (config.gpus.empty()) {
		std::cerr << (config.error.empty() ? "There is no GPU in client.conf" : config.error) << '\n';
		return EXIT_FAILURE;
	}
	auto const& gpu		= config.gpus.front();
	auto const	context = orFail(RemoteContext::make(gpu.address, gpu.share), "context");
	auto const	other	= orFail(RemoteContext::make(gpu.address, gpu.share), "second context");
	std::cout << "GPU: " << readInfo(gpu.address, gpu.share).then([](auto&& info) { return info["name"]; }).moveResult()
			  << '\n';

	auto const buffer = orFail(context->allocate(BufferBytes), "buffer");
	auto const small  = orFail(other->allocate(SmallBytes), "small buffer");
	auto	   data	  = std::vector<Solace::byte>(BufferBytes);
	auto	   found  = std::vector<Solace::byte>(BufferBytes);
	for (auto i = size_t{0}; i < data.size(); ++i) {
		data[i] = static_cast<Solace::byte>(i * 7 + (i >> 12));
	}
	auto const write = [&]() {
		check(context->write(buffer, 0, Solace::wrapMemory(data.data(), data.size())), "write");
	};
	auto const read = [&]() {
		check(context->read(buffer, 0, Solace::wrapMemory(found.data(), found.size())), "read");
	};
	auto const readSmall = [&]() {
		auto bytes = std::array<Solace::byte, SmallBytes>{};
		check(other->read(small, 0, Solace::wrapMemory(bytes.data(), bytes.size())), "small read");
	};

	std::cout << "write 64 MiB:       " << speedOf(write) << '\n';
	std::cout << "read 64 MiB:        " << speedOf(read) << '\n';
	check(found == data ? 0 : EIO, "what was read is not what was written");

	std::cout << "read 16 bytes:      " << timesOf(readSmall) << '\n';
	std::cout << "only the server:    " << timesOf([&]() { other->readText({"stats"}); }) << '\n';
	for (auto const isWrite : {true, false}) {
		auto	   isOver = std::atomic<bool>{false};
		auto	   heavy  = std::thread{[&]() {
			while (!isOver) {
				isWrite ? write() : read();
			}
		}};
		auto const name	  = isWrite ? "beside writes:      " : "beside reads:       ";
		std::cout << name << timesOf(readSmall) << '\n';
		std::cout << "  only the server:  " << timesOf([&]() { other->readText({"stats"}); }) << '\n';
		isOver = true;
		heavy.join();
	}

	auto const program = orFail(context->makeProgram(), "program");
	auto const build   = context->build(
		program, "opencl-c", "kernel void fill(global uint* out, uint value) { out[get_global_id(0)] = value; }\n", {});
	check(build.error, build.log.c_str());
	auto const queue = orFail(context->makeQueue(), "queue");
	auto	   value = uint32{0};
	for (auto const count : {1U, 10U, 100U, 1000U}) {
		auto const times = timesOf([&]() {
			auto batch = BatchBuilder{0};
			for (auto i = 0U; i < count; ++i) {
				++value;
				batch.add(command::BindProgram{program, "fill"})
					.add(command::SetBuffer{0, buffer, 0})
					.add(command::SetScalar{1, Solace::wrapMemory(reinterpret_cast<Solace::byte const*>(&value), 4)})
					.add(command::Dispatch{1, false, {}, {1024, 0, 0}, {}});
			}
			queue->submit(batch, [](int, std::vector<Event> const&) noexcept {});
			check(queue->finish(), "batch");
		});
		std::cout << std::format("{:4} kernels:       {}\n", count, times);
	}
	auto last = uint32{0};
	check(context->read(buffer, 1023 * 4, Solace::wrapMemory(reinterpret_cast<Solace::byte*>(&last), 4)), "read");
	check(last == value ? 0 : EIO, "the last kernel");

	return EXIT_SUCCESS;
}
