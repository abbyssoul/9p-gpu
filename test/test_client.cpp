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
 * lib9pgpu-client: tests with a server, whose settings NINEPGPU_CONFIG has. test/integration/test_client.py starts it
 *	@file		test_client.cpp
 ******************************************************************************/
#include "clientConfig.hpp"
#include "gpu.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <numeric>
#include <random>
#include <thread>

using namespace ninepgpu;
using namespace std::chrono_literals;
namespace command = gpud::command;
using Solace::MemoryView;
using Solace::wrapMemory;


TEST(TestClientConfig, readsGpus) {
	auto const config = parseClientConfig("# My GPUs\n"
										  "gpu: unix:/run/9p-gpu/socket gpu0\n"
										  "\n"
										  "  gpu:\ttls:gpuhost.local gpu1 /home/tester/keys  # the other one\n"
										  "gpu: tls:10.0.0.1:99 a /k\n"
										  "gpu: tls:[fd00::1]:77 a /k\n"
										  "gpu: tls:fd00::1 a /k");
	ASSERT_EQ("", config.error);
	ASSERT_EQ(5U, config.gpus.size());
	EXPECT_EQ("/run/9p-gpu/socket", config.gpus[0].address.socketPath);
	EXPECT_EQ("gpu0", config.gpus[0].share);
	EXPECT_EQ("gpuhost.local", config.gpus[1].address.host);
	EXPECT_EQ(5641, config.gpus[1].address.port);
	EXPECT_EQ("/home/tester/keys", config.gpus[1].address.keys);
	EXPECT_EQ("10.0.0.1", config.gpus[2].address.host);
	EXPECT_EQ(99, config.gpus[2].address.port);
	EXPECT_EQ("fd00::1", config.gpus[3].address.host);
	EXPECT_EQ(77, config.gpus[3].address.port);
	EXPECT_EQ("fd00::1", config.gpus[4].address.host);
}


TEST(TestClientConfig, refusesAllElse) {
	EXPECT_TRUE(parseClientConfig("").error.empty());
	for (auto const* const line :
		 {"gpu unix:/a b", "gpus: unix:/a b", "gpu: unix:/a", "gpu: unix:a b", "gpu: /a b", "gpu: tcp:a b",
		  "gpu: tls: a /k", "gpu: tls:a b", "gpu: tls:a b k", "gpu: tls:a:0 b /k", "gpu: tls:a:x b /k",
		  "gpu: tls:a:65536 b /k", "gpu: tls:[a b /k", "gpu: tls:[a]1 b /k", "gpu: tls::1 b /k", "gpu: unix:/a b /k",
		  "gpu: unix:/a b c d"}) {
		auto const config = parseClientConfig(std::string{"gpu: unix:/x y\n"} + line + "\n");
		EXPECT_TRUE(config.gpus.empty()) << line;
		EXPECT_TRUE(config.error.starts_with("line 2: ")) << line << ": " << config.error;
	}
}


TEST(TestClientText, readsKernels) {
	auto const kernels = parseKernels("kernel: one 256 32 4 8 1 2 3\n"
									  "argument: global none const,restrict a float*\n"
									  "argument: private none none n unsigned int\n"
									  "kernel: broken 1\n"
									  "something: else\n"
									  "kernel: two 1 1 0 0 0 0 0\n");
	ASSERT_EQ(2U, kernels.size());
	EXPECT_EQ("one", kernels[0].name);
	EXPECT_EQ(256U, kernels[0].workGroupSize);
	EXPECT_EQ(3U, kernels[0].requiredSize[2]);
	ASSERT_EQ(2U, kernels[0].arguments.size());
	EXPECT_EQ("const,restrict", kernels[0].arguments[0].qualifiers);
	EXPECT_EQ("unsigned int", kernels[0].arguments[1].type);
	EXPECT_TRUE(kernels[1].arguments.empty());
}


namespace {

template <typename T>
MemoryView
viewOf(std::vector<T> const& values) {
	return wrapMemory(reinterpret_cast<Solace::byte const*>(values.data()), values.size() * sizeof(T));
}

template <typename T>
Solace::MutableMemoryView
spaceOf(std::vector<T>& values) {
	return wrapMemory(reinterpret_cast<Solace::byte*>(values.data()), values.size() * sizeof(T));
}

int
errorOf(auto const& result) {
	return result ? 0 : result.getError().value();
}

std::vector<uint32>
makeRandom(size_t count, unsigned seed = 1) {
	auto random = std::minstd_rand{seed};
	auto values = std::vector<uint32>(count);
	std::generate(values.begin(), values.end(), random);
	return values;
}


class TestClient : public testing::Test {
protected:
	void SetUp() override {
		auto config = readClientConfig();
		ASSERT_EQ("", config.error);
		if (config.gpus.empty()) {
			GTEST_SKIP() << "no server";
		}
		gpu = config.gpus.front();
	}

	std::unique_ptr<RemoteContext> open() {
		auto made = RemoteContext::make(gpu.address, gpu.share);
		EXPECT_TRUE(made) << errorOf(made);
		return made ? made.moveResult() : nullptr;
	}

	/// Submit, and wait. @return The error.
	static int run(RemoteQueue& queue, BatchBuilder& batch) {
		auto waiter = Waiter{};
		queue.submit(batch, [done = waiter.done()](int error, std::vector<Event> const&) { done(error, {}); });
		return waiter.wait();
	}

	RemoteGpu gpu{};
};

}  // anonymous namespace


TEST_F(TestClient, readsInfo) {
	auto const info = readInfo(gpu.address, gpu.share);
	ASSERT_TRUE(info) << errorOf(info);
	EXPECT_EQ("1", (*info).at("schema-version"));
	EXPECT_EQ("mock", (*info).at("backend"));

	EXPECT_EQ(ENOENT, errorOf(readInfo(gpu.address, "nothing")));
	auto wrong = gpu.address;
	if (wrong.socketPath.empty()) {
		wrong.keys += "/nothing";
		EXPECT_EQ(ENOKEY, errorOf(readInfo(wrong, gpu.share)));
	} else {
		wrong.socketPath += "x";
		EXPECT_EQ(ENOENT, errorOf(readInfo(wrong, gpu.share)));
	}
}


TEST_F(TestClient, transfersInBothDirections) {
	auto const context = open();
	ASSERT_TRUE(context);
	for (auto const size : {size_t{1}, size_t{1000}, size_t{262144}, size_t{262145}, size_t{5'000'000}}) {
		auto const buffer = context->allocate(size * 4);
		ASSERT_TRUE(buffer) << size;
		auto const values = makeRandom(size);
		auto	   found  = std::vector<uint32>(size, 1);
		EXPECT_EQ(0, context->read(*buffer, 0, spaceOf(found)));
		EXPECT_EQ(0, std::count_if(found.begin(), found.end(), [](auto value) { return value != 0; }))
			<< "It was cleared";
		EXPECT_EQ(0, context->write(*buffer, 0, viewOf(values)));
		EXPECT_EQ(0, context->read(*buffer, 0, spaceOf(found)));
		EXPECT_TRUE(found == values) << size;
		EXPECT_EQ(0,
				  context->read(*buffer, size * 4 - 4, wrapMemory(reinterpret_cast<Solace::byte*>(found.data()), 4)));
		EXPECT_EQ(values.back(), found[0]);
		EXPECT_EQ(EIO, context->read(*buffer, 4, spaceOf(found))) << "It is too short";
		EXPECT_EQ(EINVAL, context->write(*buffer, size * 4, viewOf(values)));
		EXPECT_EQ(0, context->free(*buffer));
		EXPECT_EQ(ENOENT, context->read(*buffer, 0, spaceOf(found)));
	}
	EXPECT_EQ(EINVAL, errorOf(context->allocate(0)));
	EXPECT_EQ(ENOENT, context->free(99));
}


TEST_F(TestClient, runsBatches) {
	constexpr auto Count   = uint32{1000};
	auto const	   context = open();
	ASSERT_TRUE(context);
	auto const program = context->makeProgram();
	ASSERT_TRUE(program);
	auto const wrong = context->build(*program, "opencl-c", "#error \"no\"", "");
	EXPECT_EQ(EINVAL, wrong.error);
	EXPECT_NE("", wrong.log);
	EXPECT_TRUE(wrong.kernels.empty());
	auto const built = context->build(*program, "opencl-c", "kernel void fill(global uint* x, uint value) {}", "-DA=1");
	EXPECT_EQ(0, built.error);
	ASSERT_EQ(1U, built.kernels.size());
	EXPECT_EQ("fill", built.kernels[0].name);
	EXPECT_EQ(2U, built.kernels[0].arguments.size());

	auto const buffer = context->allocate(Count * 4);
	auto	   queue  = context->makeQueue();
	ASSERT_TRUE(buffer && queue);
	auto& first = **queue;
	EXPECT_EQ("0", first.id());
	auto done  = std::atomic<uint32>{0};
	auto times = std::vector<Event>(1);
	for (auto i = uint32{1}; i <= 200; ++i) {  // None waits for the one before
		auto batch = BatchBuilder{0, i == 200 ? gpud::BatchHeader::Profile : Solace::uint16{0}};
		batch.add(command::BindProgram{*program, "fill"})
			.add(command::SetBuffer{0, *buffer, 0})
			.add(command::SetScalar{1, wrapMemory(reinterpret_cast<Solace::byte const*>(&i), 4)})
			.add(command::Dispatch{1, false, {}, {Count, 0, 0}, {}});
		first.submit(batch, [&, i](int error, std::vector<Event> const& all) {
			EXPECT_EQ(0, error) << i;
			EXPECT_EQ(i, ++done) << "in their order";
			times = all;
		});
	}
	EXPECT_EQ(0, first.finish());
	EXPECT_EQ(200U, done);
	auto found = std::vector<uint32>(Count);
	EXPECT_EQ(0, context->read(*buffer, 0, spaceOf(found)));
	EXPECT_EQ(Count, std::count(found.begin(), found.end(), 200U));
	ASSERT_EQ(2U, times.size());
	EXPECT_EQ(200U, times[0].batch);
	EXPECT_EQ(3U, times[0].command);
	EXPECT_LE(times[0].startNs, times[0].endNs);
	EXPECT_EQ(Event::WholeBatch, times[1].command);
	EXPECT_EQ(0, context->command("cancel\n", "0") ? 0 : 1);
	auto again = BatchBuilder{0};
	EXPECT_EQ(0, run(first, again.add(command::Barrier{})));

	EXPECT_EQ(0, context->freeProgram(*program));
}


TEST_F(TestClient, goesOnAfterErrors) {
	auto const context = open();
	ASSERT_TRUE(context);
	auto const queue = context->makeQueue();
	ASSERT_TRUE(queue);
	auto const makeBatch = [](Solace::StringLiteral kernel) {
		auto batch = BatchBuilder{0};
		batch.add(command::BindProgram{0, kernel}).add(command::Dispatch{1, false, {}, {1, 0, 0}, {}});
		return batch;
	};
	auto failing = makeBatch("fail");
	auto unknown = makeBatch("nothing");
	auto fine	 = BatchBuilder{0};
	fine.add(command::Barrier{});
	EXPECT_EQ(0, run(**queue, fine));
	EXPECT_EQ(EIO, run(**queue, failing));
	EXPECT_EQ(ECANCELED, run(**queue, fine)) << "It is broken";
	EXPECT_EQ(0, (*queue)->reset());
	EXPECT_EQ(0, run(**queue, fine));
	EXPECT_EQ(ENOENT, run(**queue, unknown));
	EXPECT_EQ(0, (*queue)->reset());
	EXPECT_EQ(0, run(**queue, fine));

	auto crash = makeBatch("crash");
	EXPECT_EQ(EIO, run(**queue, crash));
	EXPECT_EQ(EIO, errorOf(context->allocate(1)));
	EXPECT_TRUE(open()) << "Others go on";
}


TEST_F(TestClient, hasSeveralQueues) {
	auto const context = open();
	ASSERT_TRUE(context);
	auto queues = std::vector<std::unique_ptr<RemoteQueue>>{};
	for (auto i = 0; i < 4; ++i) {
		auto made = context->makeQueue(i == 2);
		ASSERT_TRUE(made) << i;
		queues.push_back(made.moveResult());
	}
	EXPECT_EQ(ENOSPC, errorOf(context->makeQueue()));
	queues.pop_back();
	EXPECT_TRUE(context->makeQueue()) << "There is room again";
	auto batch = BatchBuilder{0};
	batch.add(command::Barrier{});
	for (auto& queue : queues) {
		EXPECT_EQ(0, run(*queue, batch));
	}
}


TEST_F(TestClient, isUsedByManyThreads) {
	constexpr auto Count   = size_t{300'000};
	auto const	   context = open();
	ASSERT_TRUE(context);
	auto threads = std::vector<std::jthread>{};
	for (auto t = 0U; t < 6; ++t) {
		threads.emplace_back([&, t]() {
			for (auto round = 0U; round < 20; ++round) {
				auto const buffer = context->allocate(Count * 4);
				if (!buffer) {
					ADD_FAILURE() << errorOf(buffer);
					return;
				}
				auto const values = makeRandom(Count, 1000 * t + round + 1);
				auto	   found  = std::vector<uint32>(Count);
				EXPECT_EQ(0, context->write(*buffer, 0, viewOf(values)));
				EXPECT_EQ(0, context->read(*buffer, 0, spaceOf(found)));
				EXPECT_TRUE(values == found);
				EXPECT_EQ(0, context->free(*buffer));
			}
		});
	}
}


/// Nobody waits for ever for what will not come.
TEST_F(TestClient, endsWhileThreadsWait) {
	for (auto i = 0; i < 20; ++i) {
		auto context = open();
		ASSERT_TRUE(context);
		auto queue = context->makeQueue();
		ASSERT_TRUE(queue);
		auto const buffer = context->allocate(1'000'000);
		ASSERT_TRUE(buffer);
		auto threads = std::vector<std::jthread>{};
		for (auto t = 0; t < 3; ++t) {
			threads.emplace_back([&]() {
				auto values = std::vector<uint32>(250'000);
				auto error	= 0;
				while (error == 0) {
					error = context->read(*buffer, 0, spaceOf(values));
				}
				EXPECT_EQ(ECONNRESET, error);
			});
		}
		auto	   batch = BatchBuilder{0};
		auto const time	 = uint32{5000};
		batch.add(command::BindProgram{0, "sleep_ms"})
			.add(command::SetScalar{0, wrapMemory(reinterpret_cast<Solace::byte const*>(&time), 4)})
			.add(command::Dispatch{1, false, {}, {1, 0, 0}, {}});
		if (i % 2 == 0) {
			std::this_thread::sleep_for(std::chrono::microseconds{i * 300});
			threads.emplace_back([&]() { EXPECT_NE(0, run(**queue, batch)); });
		}
		std::this_thread::sleep_for(std::chrono::microseconds{i * 500});
		context->connection().close();
		threads.clear();
	}
}
