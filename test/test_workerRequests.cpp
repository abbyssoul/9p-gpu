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
 * 9p-gpud unit tests: buffers and transfers, with real worker processes
 *	@file		test/test_workerRequests.cpp
 ******************************************************************************/
#include "workersFixture.hpp"

#include <algorithm>
#include <cerrno>
#include <functional>
#include <random>
#include <vector>

#include <signal.h>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;


namespace {

constexpr auto MiB = uint64{1024 * 1024};
constexpr auto GiB = 1024 * MiB;

using Bytes = std::vector<byte>;

Bytes
makeRandom(size_t size, uint32 seed) {
	auto random = std::minstd_rand{seed + 1};
	auto result = Bytes(size);
	std::ranges::generate(result, [&]() { return static_cast<byte>(random() >> 8); });

	return result;
}

MemoryView
viewOf(Bytes const& bytes) {
	return wrapMemory(bytes.data(), bytes.size());
}

/// Number of the error, or 0.
template <typename T>
int
errorOf(gpud::Result<T> const& result) {
	return result ? 0 : result.getError().value();
}


class TestWorkerRequests : public TestWorkers {
protected:
	using Settings = GpuContext::Settings;

	/// Read, and compare. What is to be read starts with something else.
	static ::testing::AssertionResult contains(Context const& context, BufferId buffer, uint64 offset,
											   Bytes const& expected) {
		auto	   found = Bytes(expected.size(), 0xA5);
		auto const count = context->read(buffer, offset, wrapMemory(found.data(), found.size()));
		if (!count || *count != expected.size()) {
			return ::testing::AssertionFailure() << "error " << errorOf(count);
		}
		auto const difference = std::ranges::mismatch(found, expected).in1 - found.begin();
		return found == expected ? ::testing::AssertionSuccess()
								 : ::testing::AssertionFailure() << "another byte at " << difference;
	}

	/// The worker does not answer any more, until it goes on or is killed.
	static void hold(Context const& context) { ASSERT_EQ(0, ::kill(context->processId(), SIGSTOP)); }
	static void release(Context const& context) { ASSERT_EQ(0, ::kill(context->processId(), SIGCONT)); }

	/// Run it in many threads. They start before this returns.
	static std::vector<std::jthread> runMany(int count, std::function<void(int)> const& work) {
		auto threads = std::vector<std::jthread>{};
		for (auto i = 0; i < count; ++i) {
			threads.emplace_back(work, i);
		}
		return threads;
	}
};

}  // anonymous namespace


TEST_F(TestWorkerRequests, writesAndReads) {
	beginHonest();
	auto const context = start("mock", {.sharedBytes = 2 * MiB});
	ASSERT_TRUE(context);
	auto const size	  = 5 * MiB + 3;
	auto const buffer = context->allocate(size);
	ASSERT_TRUE(buffer);
	EXPECT_EQ(size, *context->bufferSize(*buffer));
	EXPECT_TRUE(contains(context, *buffer, 0, Bytes(size))) << "It has to be clear";

	auto expected = Bytes(size);
	for (auto const& [offset, count] : std::vector<std::pair<uint64, uint64>>{{0, size},
																			  {0, 1},
																			  {size - 1, 1},
																			  {MiB - 1, 2},
																			  {7, MiB},
																			  {3, MiB + 1},
																			  {MiB, 2 * MiB},
																			  {size - MiB - 5, MiB + 5},
																			  {100, 0}}) {
		SCOPED_TRACE(std::to_string(count) + " at " + std::to_string(offset));
		auto const data	   = makeRandom(count, static_cast<uint32>(offset + count));
		auto const written = context->write(*buffer, offset, viewOf(data));
		ASSERT_TRUE(written);
		EXPECT_EQ(count, *written);
		std::ranges::copy(data, expected.begin() + static_cast<ptrdiff_t>(offset));
		EXPECT_TRUE(contains(context, *buffer, offset, data));
	}
	EXPECT_TRUE(contains(context, *buffer, 0, expected)) << "Only that may have changed";
}


TEST_F(TestWorkerRequests, endsReadsWithTheBuffer) {
	beginHonest();
	auto const context = start();
	ASSERT_TRUE(context);
	auto const buffer = context->allocate(100);
	ASSERT_TRUE(buffer);

	auto dest = Bytes(50, 7);
	EXPECT_EQ(50U, *context->read(*buffer, 50, wrapMemory(dest.data(), dest.size())));
	EXPECT_EQ(Bytes(50), dest);
	dest = Bytes(50, 7);
	EXPECT_EQ(10U, *context->read(*buffer, 90, wrapMemory(dest.data(), dest.size())));
	EXPECT_EQ(7, dest[10]) << "It wrote more than it has read";
	EXPECT_EQ(0U, *context->read(*buffer, 100, wrapMemory(dest.data(), dest.size())));
	EXPECT_EQ(0U, *context->read(*buffer, ~uint64{0}, wrapMemory(dest.data(), dest.size())));
}


TEST_F(TestWorkerRequests, refusesWhatIsWrong) {
	beginHonest();
	auto const context = make("mock", {.maxBuffers = 2});
	ASSERT_TRUE(context);
	EXPECT_EQ(EAGAIN, errorOf(context->allocate(10))) << "It was not started";
	ASSERT_TRUE(supervisor->start(*context));

	EXPECT_EQ(EINVAL, errorOf(context->allocate(0)));
	EXPECT_EQ(EINVAL, errorOf(context->allocate(context->deviceMemory().largestBuffer + 1)));
	EXPECT_EQ(EINVAL, errorOf(context->allocate(~uint64{0})));

	auto const buffer = context->allocate(10);
	ASSERT_TRUE(buffer);
	auto const data = makeRandom(11, 1);
	EXPECT_EQ(EFBIG, errorOf(context->write(*buffer, 0, viewOf(data))));
	EXPECT_EQ(EFBIG, errorOf(context->write(*buffer, 9, viewOf(makeRandom(2, 1)))));
	EXPECT_EQ(EINVAL, errorOf(context->write(*buffer, 10, viewOf(data))));
	EXPECT_EQ(EINVAL, errorOf(context->write(*buffer, ~uint64{0}, viewOf(data))));
	EXPECT_TRUE(contains(context, *buffer, 0, Bytes(10)));

	auto dest = Bytes(10);
	for (auto const other : {BufferId{0}, *buffer + 1, ~BufferId{0}}) {
		EXPECT_EQ(ENOENT, errorOf(context->write(other, 0, viewOf(data))));
		EXPECT_EQ(ENOENT, errorOf(context->read(other, 0, wrapMemory(dest.data(), dest.size()))));
		EXPECT_EQ(ENOENT, errorOf(context->free(other)));
		EXPECT_FALSE(context->bufferSize(other));
	}

	EXPECT_TRUE(context->allocate(1));
	EXPECT_EQ(ENOSPC, errorOf(context->allocate(1)));
	EXPECT_TRUE(context->free(*buffer));
	EXPECT_EQ(ENOENT, errorOf(context->free(*buffer)));
	EXPECT_EQ(ENOENT, errorOf(context->write(*buffer, 0, viewOf(data))));
	auto const next = context->allocate(1);
	ASSERT_TRUE(next);
	EXPECT_NE(*buffer, *next) << "Numbers are not used again";

	EXPECT_EQ(ContextState::Active, context->state());
	context->end(EndReason::Closed);
	EXPECT_EQ(ECANCELED, errorOf(context->allocate(1)));
	EXPECT_EQ(ECANCELED, errorOf(context->write(*next, 0, viewOf(data))));
	EXPECT_EQ(ECANCELED, errorOf(context->read(*next, 1, wrapMemory(dest.data(), dest.size())))) << "Not the end";
	EXPECT_EQ(ECANCELED, errorOf(context->free(*next)));
	EXPECT_EQ("", log.lines);
}


TEST_F(TestWorkerRequests, refusesOtherSizesOfSharedMemory) {
	beginHonest();
	for (auto const size : {uint64{0}, uint64{4096}, MiB + 4096}) {
		EXPECT_FALSE(make("mock", {.sharedBytes = size}));
		EXPECT_EQ(0U, quota->contexts());
	}
}


TEST_F(TestWorkerRequests, countsBytes) {
	quota = std::make_shared<ShareQuota>(4, 1000);
	beginHonest({.reap = 200ms});
	auto const first  = start();
	auto const second = start();
	ASSERT_TRUE(first && second);

	auto const buffer = first->allocate(600);
	ASSERT_TRUE(buffer);
	EXPECT_EQ(600U, first->chargedBytes());
	EXPECT_EQ(ENOMEM, errorOf(second->allocate(401)));
	EXPECT_TRUE(second->allocate(400));
	EXPECT_EQ(1000U, quota->bytes());
	EXPECT_EQ(ENOMEM, errorOf(first->allocate(1)));

	EXPECT_TRUE(first->free(*buffer));
	EXPECT_EQ(400U, quota->bytes());
	EXPECT_TRUE(first->allocate(500));

	// A process that was killed still has its memory, until it is gone
	processes.areStuck = true;
	first->end(EndReason::Closed);
	EXPECT_TRUE(becomesTrue([&]() { return supervisor->stuckCount() == 1; }));
	EXPECT_EQ(900U, quota->bytes());
	EXPECT_EQ(ENOMEM, errorOf(second->allocate(101)));
	processes.areStuck = false;
	EXPECT_TRUE(isGone(first));
	EXPECT_EQ(400U, quota->bytes());
	EXPECT_EQ(0U, first->chargedBytes());
	EXPECT_TRUE(second->allocate(600));
}


TEST_F(TestWorkerRequests, givesBackWhatTheDeviceDoesNotHave) {
	beginHonest();
	auto const context = start();
	ASSERT_TRUE(context);
	auto const memory = context->deviceMemory();
	ASSERT_EQ(8 * GiB, memory.total);
	for (auto i = 0; i < 4; ++i) {
		ASSERT_TRUE(context->allocate(memory.largestBuffer));
	}
	EXPECT_EQ(ENOMEM, errorOf(context->allocate(1)));
	EXPECT_EQ(8 * GiB, quota->bytes());
	EXPECT_EQ(ContextState::Active, context->state());
}


TEST_F(TestWorkerRequests, keepsContextsApart) {
	beginHonest();
	auto const first  = start();
	auto const second = start();
	ASSERT_TRUE(first && second);
	auto const ofFirst = first->allocate(3 * MiB);
	auto const own	   = second->allocate(3 * MiB);
	ASSERT_TRUE(ofFirst && own);
	ASSERT_EQ(*ofFirst, *own) << "The same number, for another buffer";

	auto const data = makeRandom(3 * MiB, 5);
	ASSERT_TRUE(first->write(*ofFirst, 0, viewOf(data)));
	EXPECT_TRUE(contains(second, *own, 0, Bytes(3 * MiB)));
	first->end(EndReason::Protocol);
	EXPECT_TRUE(contains(second, *own, 0, Bytes(3 * MiB)));
}


/// More threads than places, and than requests.
TEST_F(TestWorkerRequests, transfersAtTheSameTime) {
	beginHonest();
	for (auto const& [threadCount, size, places] :
		 {std::tuple{16, 2 * MiB + 11, uint64{3}}, {200, uint64{5000}, 200}}) {
		SCOPED_TRACE(threadCount);
		auto const context = start("mock", {.sharedBytes = places * MiB});
		ASSERT_TRUE(context);
		auto const buffer = context->allocate(size * static_cast<uint64>(threadCount));
		ASSERT_TRUE(buffer);

		auto failures = std::atomic<int>{0};
		hold(context);  // So that all of them are there at once
		{
			auto const threads = runMany(threadCount, [&](int t) {
				auto const offset = static_cast<uint64>(t) * size;
				for (auto round = 0; round < 4; ++round) {
					auto const data = makeRandom(size, static_cast<uint32>(t * 10 + round));
					failures +=
						!context->write(*buffer, offset, viewOf(data)) || !contains(context, *buffer, offset, data);
				}
			});
			std::this_thread::sleep_for(100ms);
			release(context);
		}
		EXPECT_EQ(0, failures);
		EXPECT_EQ(ContextState::Active, context->state());
	}
}


TEST_F(TestWorkerRequests, allocatesAtTheSameTime) {
	beginHonest();
	auto const context = start();
	ASSERT_TRUE(context);
	auto failures = std::atomic<int>{0};
	runMany(16, [&](int t) {
		for (auto i = 0; i < 20; ++i) {
			auto const size	  = static_cast<uint64>(1 + t * 100 + i);
			auto const buffer = context->allocate(size);
			auto const data	  = makeRandom(size, static_cast<uint32>(size));
			failures += !buffer || context->bufferSize(*buffer) != Optional<uint64>{size} ||
						!context->write(*buffer, 0, viewOf(data)) || !contains(context, *buffer, 0, data) ||
						!context->free(*buffer);
		}
	});
	EXPECT_EQ(0, failures);
	EXPECT_EQ(0U, context->chargedBytes());
}


/// Whatever threads wait for, they return when the context ends. Nothing but that can wake them here.
TEST_F(TestWorkerRequests, wakesAllWhoWait) {
	beginHonest();
	struct Case {
		char const*								  name;
		int										  threads;
		std::function<int(GpuContext&, BufferId)> work;
	};
	auto const data	 = makeRandom(10, 1);
	auto const cases = std::vector<Case>{
		{"answers", 4, [](GpuContext& context, BufferId) { return errorOf(context.allocate(10)); }},
		{"requests", 200, [](GpuContext& context, BufferId) { return errorOf(context.allocate(10)); }},
		{"places", 20,
		 [&](GpuContext& context, BufferId buffer) { return errorOf(context.write(buffer, 0, viewOf(data))); }},
	};
	for (auto const& [name, threadCount, work] : cases) {
		SCOPED_TRACE(name);
		auto const context = start();
		ASSERT_TRUE(context);
		auto const buffer = context->allocate(10);
		ASSERT_TRUE(buffer);

		hold(context);
		processes.areStuck = true;  // Nor do they wait for the end of the process
		auto canceled	   = std::atomic<int>{0};
		auto returned	   = std::atomic<int>{0};
		auto began		   = Clock::time_point{};
		{
			auto const threads = runMany(threadCount, [&, &wait = work](int) {
				canceled += wait(*context, *buffer) == ECANCELED;
				++returned;
			});
			std::this_thread::sleep_for(100ms);
			EXPECT_EQ(0, returned);
			began = Clock::now();
			context->end(EndReason::Closed);
		}
		EXPECT_GT(1s, Clock::now() - began);
		EXPECT_EQ(threadCount, canceled);
		EXPECT_EQ(ContextState::Ending, context->state());
		processes.areStuck = false;
		EXPECT_TRUE(isGone(context));
		EXPECT_EQ(0U, quota->bytes());
	}
}


TEST_F(TestWorkerRequests, endsAtAnyMomentOfARequest) {
	beginHonest();
	for (auto i = 0; i < 40; ++i) {
		auto const context = start("mock", {.sharedBytes = 2 * MiB});
		ASSERT_TRUE(context);
		auto wrong = std::atomic<int>{0};
		{
			auto const threads = runMany(6, [&](int t) {
				auto const data = makeRandom(static_cast<size_t>(1 + t * 300'000), 1);
				for (auto error = 0; error == 0;) {
					auto const buffer = context->allocate(data.size());
					error			  = errorOf(buffer);
					if (error == 0) {
						error = errorOf(context->write(*buffer, 0, viewOf(data)));
					}
					if (error == 0) {
						error = errorOf(context->free(*buffer));
					}
					wrong += error != 0 && error != ECANCELED;
				}
			});
			std::this_thread::sleep_for(i * 100us);
			context->end(EndReason::Closed);
		}
		EXPECT_EQ(0, wrong);
		ASSERT_TRUE(isGone(context));
		ASSERT_EQ(0U, quota->bytes());
	}
}


TEST_F(TestWorkerRequests, endsAContextThatDoesNotAnswer) {
	beginHonest({.request = 300ms});
	auto const context = start();
	auto const other   = start();
	ASSERT_TRUE(context && other);
	std::this_thread::sleep_for(400ms);
	ASSERT_TRUE(context->allocate(10)) << "The limit is for a request, and not for a context";

	hold(context);
	auto const began = Clock::now();
	EXPECT_EQ(EIO, errorOf(context->allocate(10)));
	auto const took = Clock::now() - began;
	EXPECT_LE(300ms, took);
	EXPECT_GT(1s, took);
	EXPECT_EQ(EndReason::WorkerTimeout, context->reason());
	EXPECT_TRUE(isGone(context));
	EXPECT_TRUE(log.has("(worker-timeout)"));
	EXPECT_EQ(ContextState::Active, other->state());
}


TEST_F(TestWorkerRequests, doesNotTrustAnswers) {
	struct Case {
		char const* fault;
		EndReason	reason;
	};
	begin(LYING_WORKER, {.request = 300ms});
	for (auto const& [fault, reason] : {
			 Case{"answers-never", EndReason::WorkerTimeout},
			 Case{"answers-exits", EndReason::WorkerExit},
			 Case{"answers-then-exits", EndReason::WorkerExit},
			 Case{"answers-twice", EndReason::Protocol},
			 Case{"answers-other-number", EndReason::Protocol},
			 Case{"answers-huge-number", EndReason::Protocol},
			 Case{"answers-first-number", EndReason::Protocol},
			 Case{"answers-odd-status", EndReason::Protocol},
			 Case{"answers-negative-status", EndReason::Protocol},
			 Case{"answers-value", EndReason::Protocol},
			 Case{"answers-refuses-free", EndReason::Protocol},
		 }) {
		SCOPED_TRACE(fault);
		auto const context = start(fault);
		ASSERT_TRUE(context);
		auto const buffer = context->allocate(10);
		EXPECT_TRUE(buffer || errorOf(buffer) == EIO);
		EXPECT_EQ(EIO, errorOf(context->free(buffer ? *buffer : 1)));
		EXPECT_EQ(reason, context->reason());
		EXPECT_TRUE(isGone(context));
		EXPECT_EQ(0U, quota->bytes());
	}
}


TEST_F(TestWorkerRequests, passesErrorsOn) {
	begin(LYING_WORKER);
	auto const context = start("answers-refuses");
	ASSERT_TRUE(context);
	for (auto i = 0; i < 300; ++i) {  // More than there can be buffers or requests: all is given back
		ASSERT_EQ(ENOMEM, errorOf(context->allocate(10)));
	}
	EXPECT_EQ(0U, quota->bytes());
	EXPECT_EQ(ContextState::Active, context->state());
}
