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
 * 9p-gpud unit tests: a worker with a fault harms no other context
 *	@file		test/test_workerIsolation.cpp
 ******************************************************************************/
#include "faults.hpp"
#include "workersFixture.hpp"

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;


namespace {

struct Counter final : public ContextObserver {
	void onStarted(GpuContext&) noexcept override {}
	void onFinished(GpuContext&, CommandResult const& result) noexcept override { finished += result.status == 0; }

	std::atomic<uint64> finished{0};
};

using TestWorkerIsolation = TestWorkers;

}  // anonymous namespace


/// All faults, some at once, while a neighbour transfers and runs kernels. It must get the right data, and
/// not wait for them.
TEST_F(TestWorkerIsolation, harmsNobodyElse) {
	constexpr auto Size = uint64{10'000};
	begin(LYING_WORKER, {.start = 2s, .request = 2s, .command = 2s});
	auto const observer	 = std::make_shared<Counter>();
	auto&	   results	 = *observer;
	auto const neighbour = start("mock", {.observer = observer});
	ASSERT_TRUE(neighbour) << log.lines;
	auto const from = neighbour->allocate(Size);
	auto const to	= neighbour->allocate(Size);
	ASSERT_TRUE(from && to);

	auto isOver	  = std::atomic<bool>{false};
	auto rounds	  = uint64{0};
	auto longest  = Clock::duration{};
	auto watching = std::jthread{[&]() {
		while (!isOver) {
			auto const data	 = makeRandom(Size, static_cast<uint32>(rounds));
			auto const copy	 = makeRun("copy", {bufferOf(*from), bufferOf(*to)}, Size / 4);
			auto const began = Clock::now();
			ASSERT_TRUE(neighbour->write(*from, 0, viewOf(data)));
			ASSERT_TRUE(neighbour->run(copy, 0));
			++rounds;
			ASSERT_TRUE(becomesTrue([&]() { return results.finished == rounds; }));
			ASSERT_TRUE(contains(neighbour, *to, 0, data));
			longest = std::max(longest, Clock::now() - began);
		}
	}};

	auto next = std::atomic<size_t>{0};
	runMany(6, [&](int) {
		for (auto i = next++; i < Faults.size(); i = next++) {
			SCOPED_TRACE(Faults[i]);
			auto const context = make(Faults[i]);
			ASSERT_TRUE(context);
			if (supervisor->start(*context)) {
				if (auto const buffer = context->allocate(10)) {
					context->free(*buffer);
				}
				context->run(makeRun("any"), 0);
				context->run(makeRun("any"), 0);
			}
			EXPECT_TRUE(isGone(context, 5s)) << "It was not noticed";
			EXPECT_NE(EndReason::Closed, context->reason());
		}
	});
	isOver = true;
	watching.join();

	EXPECT_EQ(ContextState::Active, neighbour->state());
	EXPECT_EQ(2 * Size, quota->bytes()) << "Only the neighbour has something";
	EXPECT_EQ(1U, quota->contexts());
	EXPECT_LT(10U, rounds);
	EXPECT_GT(1500ms, longest) << "It had to wait for others, whose limit is 2 s";
}
