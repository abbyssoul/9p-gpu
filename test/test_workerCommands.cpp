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
 * 9p-gpud unit tests: commands, with real worker processes
 *	@file		test/test_workerCommands.cpp
 ******************************************************************************/
#include "workersFixture.hpp"

#include <cerrno>
#include <cstring>
#include <set>
#include <string_view>
#include <utility>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;


namespace {

struct Results final : public ContextObserver {
	struct Entry {
		BatchResult		  result;
		Clock::time_point at;
		uint64			  chargedBytes;
	};

	void onStarted(GpuContext&) noexcept override {
		auto const lock = std::lock_guard{mutex};
		EXPECT_TRUE(all.empty()) << "A command has finished before the start was over";
		++started;
	}

	void onFinished(GpuContext& context, BatchResult const& result) noexcept override {
		{
			auto const lock = std::lock_guard{mutex};
			all.push_back({result, Clock::now(), context.chargedBytes()});
		}
		std::this_thread::sleep_for(delay.load());
	}

	size_t count() {
		auto const lock = std::lock_guard{mutex};
		return all.size();
	}

	/// Those so far, once there are as many.
	std::vector<Entry> waitFor(size_t wanted, std::chrono::milliseconds limit = 2s) {
		EXPECT_TRUE(becomesTrue([&]() { return count() >= wanted; }, limit)) << "Only " << count() << " have finished";
		auto const lock = std::lock_guard{mutex};
		return all;
	}

	std::mutex		   mutex;
	std::vector<Entry> all;
	int				   started{0};

	std::atomic<std::chrono::milliseconds> delay{0ms};  //!< Holds the supervisor up
};

template <typename T>
Bytes
bytesOf(std::vector<T> const& values) {
	auto result = Bytes(values.size() * sizeof(T));
	std::memcpy(result.data(), values.data(), result.size());

	return result;
}


class TestWorkerCommands : public TestWorkers {
protected:
	Context startObserved(char const* backend = "mock") { return start(backend, {.observer = observer}); }

	/// A buffer that contains these.
	template <typename T>
	static BufferId store(Context const& context, std::vector<T> const& values) {
		auto const data	  = bytesOf(values);
		auto const buffer = context->allocate(data.size());
		EXPECT_TRUE(buffer && context->write(*buffer, 0, viewOf(data)));
		return buffer ? *buffer : 0;
	}

	/// Some can come before a kernel that hangs: that was accepted, and need not have begun.
	static int writeUntilItFails(GpuContext& context, BufferId buffer, std::atomic<int>* count = nullptr) {
		while (true) {
			if (auto const error = errorOf(context.write(buffer, 0, viewOf(Bytes(4)))); error != 0) {
				return error;
			}
			if (count) {
				++*count;
			}
		}
	}

	std::shared_ptr<Results> const observer = std::make_shared<Results>();
	Results&					   results	= *observer;
};

}  // anonymous namespace


TEST_F(TestWorkerCommands, runsKernels) {
	beginHonest();
	auto const context = startObserved();
	ASSERT_TRUE(context);
	EXPECT_EQ(0U, lastBatch(context));
	auto const a   = store<float>(context, {1, 2, 3, 4});
	auto const b   = store<float>(context, {10, 20, 30, 40});
	auto const sum = store<float>(context, {0, 0, 0, 0, 0});
	auto const n   = store<uint32>(context, {1, 2, 3, 4});

	EXPECT_TRUE(context->run(makeRun("vec_add", {bufferOf(a), bufferOf(b), bufferOf(sum)}, 4), 7));
	EXPECT_EQ(1U, lastBatch(context));
	EXPECT_TRUE(context->run(makeRun("saxpy", {valueOf(0.5F), bufferOf(a), bufferOf(b)}, 3), 8));
	EXPECT_TRUE(context->run(makeRun("copy", {bufferOf(n), bufferOf(a, 4)}, 2), 9));
	auto second		 = makeRun("fill", {bufferOf(n), valueOf(uint32{99})}, 2);
	second.offset[0] = 1;
	EXPECT_EQ(4U, orZero(context->run(second, 10)));

	auto const all = results.waitFor(4);
	ASSERT_EQ(4U, all.size());
	auto before = uint64{1};
	for (size_t i = 0; i < 4; ++i) {
		auto const& result = all[i].result;
		EXPECT_EQ(7 + i, result.tag);
		EXPECT_EQ(1 + i, result.number);
		EXPECT_EQ(0, result.status);
		EXPECT_LE(before, result.startNs);
		EXPECT_LE(result.startNs, result.endNs);
		before = result.endNs;
	}
	EXPECT_TRUE(contains(context, sum, 0, bytesOf<float>({11, 22, 33, 44, 0})));
	EXPECT_TRUE(contains(context, b, 0, bytesOf<float>({10.5F, 21, 31.5F, 40})));
	EXPECT_TRUE(contains(context, a, 4, bytesOf<uint32>({1, 2})));
	EXPECT_TRUE(contains(context, a, 12, bytesOf<float>({4})));
	EXPECT_TRUE(contains(context, n, 0, bytesOf<uint32>({1, 99, 99, 4})));
}


TEST_F(TestWorkerCommands, refusesWhatIsWrong) {
	beginHonest();
	auto const context = make("mock", {.observer = observer});
	ASSERT_TRUE(context);
	EXPECT_EQ(EAGAIN, errorOf(context->run(makeRun("crash"), 1)));
	ASSERT_TRUE(supervisor->start(*context));
	auto const buffer = store<uint32>(context, {1, 2, 3, 4});

	struct Case {
		char const* name;
		int			error;
		KernelRun	run;
		char const* words = "the kernel does not take these sizes or arguments";
	};
	auto const with = [](KernelRun run, auto&& change) {
		change(run);
		return run;
	};
	auto const			  good		  = makeRun("fill", {bufferOf(buffer), valueOf(uint32{7})}, 4);
	constexpr auto const* NotPossible = "these sizes are not possible";
	constexpr auto const* NoWork	  = "dispatch: a size is 0, or one that is not used is not";
	auto const			  cases		  = std::vector<Case>{
		{"kernel", ENOENT, makeRun("nothing"), "there is no such kernel"},
		{"part of a name", ENOENT, makeRun("fil", {bufferOf(buffer), valueOf(uint32{7})}), "there is no such kernel"},
		{"program", ENOENT, with(good, [](auto& run) { run.program = 1; }), "there is no such program"},
		{"buffer", ENOENT, makeRun("fill", {bufferOf(buffer + 1), valueOf(uint32{7})}), "there is no such buffer"},
		{"buffer 0", ENOENT, makeRun("fill", {bufferOf(0), valueOf(uint32{7})}), "there is no such buffer"},
		{"no name", EINVAL, makeRun(""), NotPossible},
		{"long name", EINVAL, with(good, [](auto& run) { run.nameSize = KernelRun::MaxName + 1; }), NotPossible},
		{"too many arguments", EINVAL, with(good, [](auto& run) { run.argumentCount = KernelRun::MaxArguments + 1; }),
		 NotPossible},
		{"missing argument", EINVAL, makeRun("fill", {bufferOf(buffer)})},
		{"one argument more", EINVAL, makeRun("fill", {bufferOf(buffer), valueOf(1U), valueOf(1U)})},
		{"value for buffer", EINVAL, makeRun("fill", {valueOf(1U), valueOf(1U)})},
		{"buffer for value", EINVAL, makeRun("fill", {bufferOf(buffer), bufferOf(buffer)})},
		{"size of value", EINVAL, with(good, [](auto& run) { run.arguments[1].size = 8; })},
		{"no dimensions", EINVAL, with(good, [](auto& run) { run.dimensions = 0; }), NotPossible},
		{"too many dimensions", EINVAL, with(good, [](auto& run) { run.dimensions = 4; }), NotPossible},
		{"no work", EINVAL, with(good, [](auto& run) { run.global[0] = 0; }), NoWork},
		{"past the buffer", EINVAL, with(good, [](auto& run) { run.global[0] = 5; })},
		{"offset past the buffer", EINVAL, with(good, [](auto& run) { run.offset[0] = 1; })},
		{"view past the buffer", EINVAL, with(good, [](auto& run) { run.arguments[0].offset = 4; })},
		{"view far past the buffer", EINVAL, with(good, [](auto& run) { run.arguments[0].offset = 400; }),
		 "it goes past the end of a buffer"},
		{"odd view", EINVAL,
		 with(good,
			  [](auto& run) {
				  run.arguments[0].offset = 2;
				  run.global[0]			  = 1;
			  })},
		{"overflow", EINVAL, with(good, [](auto& run) { run.offset[0] = ~uint64{0}; })},
		{"large overflow", EINVAL, with(good, [](auto& run) { run.global[0] = uint64{1} << 62; })},
		{"groups", EINVAL,
		 with(good,
			  [](auto& run) {
				  run.hasLocal = 1;
				  run.local[0] = 3;
			  })},
		{"no groups", EINVAL, with(good, [](auto& run) { run.hasLocal = 1; }), NoWork},
	};
	for (auto round = 0; round < 4; ++round) {  // More than there can be commands: each gives its place back
		for (auto const& [name, error, run, words] : cases) {
			auto const refused = context->run(run, 1);
			ASSERT_FALSE(refused) << name;
			EXPECT_EQ(error, refused.getError().value()) << name;
			EXPECT_STREQ(words, refused.getError().tag().data()) << name;
		}
	}
	EXPECT_TRUE(contains(context, buffer, 0, bytesOf<uint32>({1, 2, 3, 4})));
	EXPECT_EQ(0U, results.count()) << "Nobody is told of what was refused";

	EXPECT_EQ(1U, orZero(context->run(good, 2))) << "What was refused got no number";
	EXPECT_EQ(2U, results.waitFor(1).at(0).result.tag);
	EXPECT_TRUE(contains(context, buffer, 0, bytesOf<uint32>({7, 7, 7, 7})));
	EXPECT_EQ(ContextState::Active, context->state());

	context->end(EndReason::Closed);
	EXPECT_EQ(ECANCELED, errorOf(context->run(good, 1)));
	EXPECT_TRUE(isGone(context));
	EXPECT_EQ(1U, results.count());
}


TEST_F(TestWorkerCommands, keepsTheOrder) {
	beginHonest();
	auto const context = startObserved();
	ASSERT_TRUE(context);
	auto const value  = store<uint32>(context, {0});
	auto const all	  = store<uint32>(context, std::vector<uint32>(200));
	auto	   wanted = std::vector<uint32>{};
	for (uint32 i = 0; i < 200; ++i) {
		wanted.push_back(i * 3 + 1);
		for (auto const& run : {makeRun("fill", {bufferOf(value), valueOf(wanted.back())}),
								makeRun("copy", {bufferOf(value), bufferOf(all, i * 4)})}) {
			auto error = EBUSY;
			ASSERT_TRUE(becomesTrue([&]() { return (error = errorOf(context->run(run, i))) != EBUSY; }));
			ASSERT_EQ(0, error);
		}
	}
	auto const finished = results.waitFor(400);
	ASSERT_EQ(400U, finished.size());
	for (size_t i = 0; i < 400; ++i) {
		ASSERT_EQ(i / 2, finished[i].result.tag);
	}
	EXPECT_TRUE(contains(context, all, 0, bytesOf(wanted)));
}


TEST_F(TestWorkerCommands, limitsTheirNumber) {
	beginHonest();
	auto const context = startObserved();
	ASSERT_TRUE(context);
	auto const buffer = store<uint32>(context, {0});
	auto const fill	  = makeRun("fill", {bufferOf(buffer), valueOf(uint32{1})});
	ASSERT_TRUE(context->run(makeRun("sleep_ms", {valueOf(uint32{200})}), 0));
	for (uint64 i = 1; i < 64; ++i) {
		ASSERT_TRUE(context->run(fill, i));
	}
	auto const refused = context->run(fill, 64);
	ASSERT_EQ(EBUSY, errorOf(refused));
	EXPECT_STREQ("too many commands are not done yet", refused.getError().tag().data());
	EXPECT_EQ(64U, lastBatch(context));
	EXPECT_EQ(0U, results.count());
	results.waitFor(64);
	EXPECT_EQ(65U, orZero(context->run(fill, 65)));
	EXPECT_EQ(65U, results.waitFor(65).back().result.tag);
}


TEST_F(TestWorkerCommands, endsAKernelThatHangs) {
	beginHonest({.request = 5s, .command = 400ms});
	auto const context = startObserved();
	auto const other   = start();
	ASSERT_TRUE(context && other);
	auto const buffer  = store<uint32>(context, {1});
	auto const ofOther = store<uint32>(other, {5});
	ASSERT_TRUE(context->run(makeRun("fill", {bufferOf(buffer), valueOf(uint32{1})}), 1));
	results.waitFor(1);

	auto const began = Clock::now();
	ASSERT_TRUE(context->run(makeRun("hang"), 2));
	ASSERT_TRUE(context->run(makeRun("fill", {bufferOf(buffer), valueOf(uint32{1})}), 3));
	auto transfers = std::atomic<int>{0};
	auto transfer  = std::jthread{[&]() { EXPECT_EQ(EIO, writeUntilItFails(*context, buffer, &transfers)); }};
	std::this_thread::sleep_for(100ms);
	auto const before = transfers.load();
	std::this_thread::sleep_for(100ms);
	EXPECT_EQ(before, transfers) << "They have to wait for the kernel";
	EXPECT_EQ(1U, results.count());
	EXPECT_EQ(ContextState::Active, context->state());

	auto const all = results.waitFor(3);
	ASSERT_EQ(3U, all.size());
	EXPECT_EQ(0, all[0].result.status);
	EXPECT_EQ(EIO, all[1].result.status);
	EXPECT_EQ(EIO, all[2].result.status);
	EXPECT_EQ(3U, all[2].result.tag);
	EXPECT_EQ(2U, all[1].result.number);
	EXPECT_EQ(3U, all[2].result.number);
	EXPECT_EQ(3U, lastBatch(context)) << "It does not go back with the context";
	EXPECT_LE(400ms, all[1].at - began);
	EXPECT_GT(1s, all[1].at - began);
	EXPECT_EQ(EndReason::KernelTimeout, context->reason());
	transfer.join();
	EXPECT_TRUE(isGone(context));
	EXPECT_TRUE(log.has("(kernel-timeout)"));
	EXPECT_TRUE(contains(other, ofOther, 0, bytesOf<uint32>({5})));
	EXPECT_EQ(ContextState::Active, other->state());
}


TEST_F(TestWorkerCommands, countsTimeForEachCommand) {
	beginHonest({.command = 500ms});
	auto const context = startObserved();
	ASSERT_TRUE(context);
	for (uint64 i = 0; i < 4; ++i) {
		ASSERT_TRUE(context->run(makeRun("sleep_ms", {valueOf(uint32{200})}), i));
	}
	for (auto const& [result, at, charged] : results.waitFor(4)) {
		EXPECT_EQ(0, result.status);
		EXPECT_LE(200'000'000U, result.endNs - result.startNs);
	}
	std::this_thread::sleep_for(600ms);
	EXPECT_EQ(ContextState::Active, context->state()) << "There is no limit if nothing runs";
	ASSERT_TRUE(context->run(makeRun("sleep_ms", {valueOf(uint32{200})}), 4)) << "And it does not count that time";
	EXPECT_EQ(0, results.waitFor(5).back().result.status);
}


TEST_F(TestWorkerCommands, endsWhileAKernelRuns) {
	beginHonest();
	for (auto const* const kernel : {"hang", "sleep_ms"}) {
		SCOPED_TRACE(kernel);
		results.all.clear();
		auto const context = startObserved();
		ASSERT_TRUE(context);
		auto const buffer = store<uint32>(context, {1});
		auto const run =
			std::string_view{kernel} == "hang" ? makeRun("hang") : makeRun("sleep_ms", {valueOf(uint32{5000})});
		ASSERT_TRUE(context->run(run, 1));
		ASSERT_TRUE(context->run(run, 2));
		auto transfer = std::jthread{[&]() { EXPECT_EQ(ECANCELED, writeUntilItFails(*context, buffer)); }};
		std::this_thread::sleep_for(50ms);

		auto const began = Clock::now();
		context->end(EndReason::Closed);
		EXPECT_GT(10ms, Clock::now() - began);
		auto const all = results.waitFor(2);
		transfer.join();
		EXPECT_TRUE(isGone(context));
		EXPECT_GT(1s, Clock::now() - began);
		ASSERT_EQ(2U, all.size());
		EXPECT_EQ(ECANCELED, all[0].result.status);
		EXPECT_EQ(ECANCELED, all[1].result.status);
		EXPECT_EQ(2U, all[1].result.tag);
		EXPECT_EQ(0U, all[0].result.endNs);
	}
}


TEST_F(TestWorkerCommands, reportsACrash) {
	beginHonest();
	auto const context = startObserved();
	ASSERT_TRUE(context);
	auto const buffer = store<uint32>(context, {1});
	auto const fill	  = makeRun("fill", {bufferOf(buffer), valueOf(uint32{1})});
	ASSERT_TRUE(
		context->run(makeRun("sleep_ms", {valueOf(uint32{100})}), 1));  // So that all are there before the crash
	ASSERT_TRUE(context->run(fill, 2));
	ASSERT_TRUE(context->run(makeRun("crash"), 3));
	ASSERT_TRUE(context->run(fill, 4));
	ASSERT_TRUE(context->run(fill, 5));

	auto const all = results.waitFor(5);
	ASSERT_EQ(5U, all.size());
	for (size_t i = 0; i < 5; ++i) {
		EXPECT_EQ(i + 1, all[i].result.tag);
		EXPECT_EQ(i < 2 ? 0 : EIO, all[i].result.status) << "What was done before the crash counts";
	}
	EXPECT_EQ(EndReason::WorkerExit, context->reason());
	EXPECT_TRUE(isGone(context));
	EXPECT_TRUE(log.has("signal 6")) << log.lines;
}


/// Commands follow each other without a pause, but transfers get their turn.
TEST_F(TestWorkerCommands, letsTransfersThrough) {
	beginHonest();
	auto const context = startObserved();
	ASSERT_TRUE(context);
	auto const buffer = store<uint32>(context, {1});
	for (uint64 i = 0; i < 20; ++i) {
		ASSERT_TRUE(context->run(makeRun("sleep_ms", {valueOf(uint32{50})}), i));
	}
	auto const began = Clock::now();
	EXPECT_TRUE(contains(context, buffer, 0, bytesOf<uint32>({1})));
	EXPECT_GT(500ms, Clock::now() - began);
	EXPECT_GT(20U, results.count());
}


TEST_F(TestWorkerCommands, keepsBuffersThatAreUsed) {
	quota = std::make_shared<ShareQuota>(4, 100);
	beginHonest();
	auto const context = start("mock", {.maxBuffers = 2, .observer = observer});
	ASSERT_TRUE(context);
	auto const from = store<uint32>(context, std::vector<uint32>(20, 9));
	auto const to	= store<uint32>(context, {1, 1, 1});
	ASSERT_EQ(92U, quota->bytes());

	ASSERT_TRUE(context->run(makeRun("sleep_ms", {valueOf(uint32{200})}), 1));
	ASSERT_TRUE(context->run(makeRun("sleep_ms", {valueOf(uint32{200})}), 2));
	ASSERT_TRUE(context->run(makeRun("copy", {bufferOf(from), bufferOf(to)}, 2), 3));
	ASSERT_TRUE(context->run(makeRun("sleep_ms", {valueOf(uint32{200})}), 4));
	EXPECT_TRUE(context->free(from));
	EXPECT_FALSE(context->bufferSize(from));
	auto const next = context->nextBuffer(0);
	ASSERT_TRUE(next);
	EXPECT_EQ(to, (*next).id) << "Nobody finds it any more";
	EXPECT_EQ(ENOENT, errorOf(context->free(from)));
	EXPECT_EQ(ENOENT, errorOf(context->run(makeRun("copy", {bufferOf(from), bufferOf(to)}), 5)));
	EXPECT_EQ(0U, results.count());
	EXPECT_EQ(92U, quota->bytes()) << "The worker still has it";
	EXPECT_EQ(ENOSPC, errorOf(context->allocate(1)));

	results.waitFor(1);
	EXPECT_EQ(92U, quota->bytes()) << "The command that uses it has not finished";
	EXPECT_EQ(1U, results.count());
	auto const all = results.waitFor(3);
	EXPECT_EQ(92U, all.at(1).chargedBytes) << "It is the next one";
	EXPECT_EQ(12U, all.at(2).chargedBytes);
	EXPECT_EQ(12U, quota->bytes()) << "Only the last command that uses it counts";
	EXPECT_EQ(3U, results.count());
	EXPECT_TRUE(context->allocate(88));
	results.waitFor(4);
	EXPECT_TRUE(contains(context, to, 0, bytesOf<uint32>({9, 9, 1})));

	// And if the context ends before, only when the process is gone
	ASSERT_TRUE(context->run(makeRun("hang"), 6));
	ASSERT_TRUE(context->run(makeRun("copy", {bufferOf(to), bufferOf(to)}), 7));
	EXPECT_TRUE(context->free(to));
	processes.areStuck = true;
	context->end(EndReason::Closed);
	results.waitFor(6);
	EXPECT_EQ(100U, quota->bytes());
	processes.areStuck = false;
	EXPECT_TRUE(isGone(context));
	EXPECT_EQ(0U, quota->bytes());
}


/// Each command that was accepted finishes once, and none of the others, whenever the context ends.
TEST_F(TestWorkerCommands, reportsEachOnce) {
	beginHonest();
	for (auto i = 0; i < 40; ++i) {
		results.all.clear();
		auto const context = startObserved();
		ASSERT_TRUE(context);
		auto const buffer	= store<uint32>(context, {1});
		auto	   accepted = std::array<std::vector<uint64>, 6>{};
		auto	   wrong	= std::atomic<int>{0};
		{
			auto const threads = runMany(6, [&](int t) {
				for (auto n = static_cast<uint64>(t) * 1'000'000;; ++n) {
					auto const error = errorOf(context->run(makeRun("fill", {bufferOf(buffer), valueOf(1U)}), n));
					if (error == 0) {
						accepted[static_cast<size_t>(t)].push_back(n);
					} else if (error != EBUSY) {
						wrong += error != ECANCELED;
						return;
					}
				}
			});
			std::this_thread::sleep_for(i * 100us);
			context->end(EndReason::Closed);
		}
		ASSERT_TRUE(isGone(context));
		EXPECT_EQ(0, wrong);
		auto const all		= results.waitFor(0);
		auto	   reported = std::set<uint64>{};
		for (auto const& entry : all) {
			reported.insert(entry.result.tag);
		}
		EXPECT_EQ(all.size(), reported.size());
		auto expected = std::set<uint64>{};
		for (auto const& ofThread : accepted) {
			expected.insert(ofThread.begin(), ofThread.end());
		}
		EXPECT_EQ(expected, reported);
	}
}


TEST_F(TestWorkerCommands, doesNotTrustResults) {
	struct Case {
		char const* fault;
		EndReason	reason;
		int			good;  //!< Commands that finish before the fault
	};
	begin(LYING_WORKER, {.request = 2s, .command = 300ms});
	for (auto const& [fault, reason, good] : {
			 Case{"finishes-never", EndReason::KernelTimeout, 0},
			 Case{"finishes-then-exits", EndReason::WorkerExit, 1},
			 Case{"finishes-early", EndReason::Protocol, 0},
			 Case{"finishes-twice", EndReason::Protocol, 1},
			 Case{"finishes-second-first", EndReason::Protocol, 0},
			 Case{"finishes-other-number", EndReason::Protocol, 0},
			 Case{"finishes-odd-status", EndReason::Protocol, 0},
			 Case{"finishes-value", EndReason::Protocol, 0},
			 Case{"finishes-backwards", EndReason::Protocol, 0},
		 }) {
		SCOPED_TRACE(fault);
		results.all.clear();
		auto const context = startObserved(fault);
		ASSERT_TRUE(context);
		auto accepted = size_t{0};
		for (uint64 i = 0; i < 2; ++i) {
			accepted += context->run(makeRun("any"), i).isOk();
		}
		EXPECT_TRUE(isGone(context));
		EXPECT_EQ(reason, context->reason());
		auto const all = results.waitFor(accepted);
		ASSERT_EQ(accepted, all.size());
		EXPECT_EQ(good, std::ranges::count(all, 0, [](auto const& entry) noexcept { return entry.result.status; }));
	}
}


/// Their numbers tell the order in which they run, although threads get them in any order.
TEST_F(TestWorkerCommands, numbersThemInTheirOrder) {
	constexpr auto Threads = 4U;
	constexpr auto Each	   = 500U;

	beginHonest();
	auto const context = startObserved();
	ASSERT_TRUE(context);
	auto const last = store<uint32>(context, {0});
	auto	   tags = std::vector<uint64>(Threads * Each + 1);  // By the number that run returned
	{
		auto threads = std::vector<std::jthread>{};
		for (auto thread = 0U; thread < Threads; ++thread) {
			threads.emplace_back([&, thread]() {
				for (auto i = 0U; i < Each; ++i) {
					auto const tag	  = thread * Each + i;
					auto	   number = uint64{0};
					ASSERT_TRUE(becomesTrue([&]() {
						number = orZero(context->run(makeRun("fill", {bufferOf(last), valueOf(tag)}), tag));
						return number != 0;
					}));
					ASSERT_LT(number, tags.size());
					EXPECT_EQ(0U, std::exchange(tags[number], tag + 1)) << "Two have the same";
				}
			});
		}
	}

	auto const all = results.waitFor(Threads * Each);
	ASSERT_EQ(Threads * Each, all.size());
	for (auto i = size_t{0}; i < all.size(); ++i) {
		ASSERT_EQ(i + 1, all[i].result.number);
		ASSERT_EQ(tags[i + 1], all[i].result.tag + 1);
	}
	EXPECT_TRUE(contains(context, last, 0, bytesOf<uint32>({static_cast<uint32>(all.back().result.tag)})));
	EXPECT_EQ(Threads * Each, lastBatch(context));
}


/// Linux reports that a worker has left a message unread before it gives us what the worker has said.
TEST_F(TestWorkerCommands, readsAllThatAWorkerHasSaid) {
	begin(LYING_WORKER);
	auto const context = startObserved("finishes-and-leaves-unread");
	ASSERT_TRUE(context);
	ASSERT_TRUE(context->run(makeRun("any"), 1));
	ASSERT_TRUE(context->run(makeRun("any"), 2));
	results.delay = 200ms;  // After the first result. The worker sends the second one and ends meanwhile
	EXPECT_EQ(EIO, errorOf(context->allocate(1)));

	auto const all = results.waitFor(2);
	ASSERT_EQ(2U, all.size());
	EXPECT_EQ(0, all[0].result.status);
	EXPECT_EQ(0, all[1].result.status);
	EXPECT_EQ(EndReason::WorkerExit, context->reason());
}


TEST_F(TestWorkerCommands, passesFailuresOn) {
	begin(LYING_WORKER);
	auto const context = startObserved("finishes-failure");
	ASSERT_TRUE(context);
	ASSERT_TRUE(context->run(makeRun("any"), 1));
	auto const result = results.waitFor(1).at(0).result;
	EXPECT_EQ(EIO, result.status);
	EXPECT_EQ(5U, result.startNs);
	EXPECT_EQ(6U, result.endNs);
	EXPECT_EQ(ContextState::Active, context->state()) << "Only the command has failed";
}
