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
 * 9p-gpud unit tests: starts that nobody waits for, references that are given back, and the end of all
 *	@file		test/test_workerLifetime.cpp
 ******************************************************************************/
#include "workersFixture.hpp"

#include <cerrno>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;


namespace {

/// What was said of contexts, and who destroyed the last one that had an observer.
struct Told {
	std::atomic<int>			 started{0};
	std::atomic<EndReason>		 reason{EndReason::None};
	std::atomic<ContextState>	 state{ContextState::Gone};
	std::atomic<std::thread::id> supervisor{};
	std::atomic<std::thread::id> destroyedBy{};
};

/// One for each context, which has the only reference.
struct Observer final : public ContextObserver {
	explicit Observer(std::shared_ptr<Told> told) noexcept
		: _told{mv(told)} {}

	~Observer() override { _told->destroyedBy = std::this_thread::get_id(); }

	void onStarted(GpuContext& context) noexcept override {
		_told->reason	  = context.reason();
		_told->state	  = context.state();
		_told->supervisor = std::this_thread::get_id();
		++_told->started;  // Last: tests wait for this
	}

	void onFinished(GpuContext&, CommandResult const&) noexcept override {}

private:
	std::shared_ptr<Told> const _told;  //!< The supervisor can be the last that has the context
};


class TestWorkerLifetime : public TestWorkers {
protected:
	Context makeObserved(std::shared_ptr<Told> const& told, char const* backend = "mock") {
		return make(backend, {.observer = std::make_shared<Observer>(told)});
	}

	static bool isStarted(std::shared_ptr<Told> const& told) {
		return becomesTrue([&]() { return told->started == 1; });
	}
};

}  // anonymous namespace


TEST_F(TestWorkerLifetime, startsWhileNobodyWaits) {
	beginHonest();
	auto const told	   = std::make_shared<Told>();
	auto const context = makeObserved(told);
	ASSERT_TRUE(context);
	ASSERT_TRUE(supervisor->begin(*context));
	EXPECT_LT(0, context->processId());
	ASSERT_TRUE(isStarted(told));
	EXPECT_EQ(ContextState::Active, told->state);
	EXPECT_EQ(EndReason::None, told->reason);
	EXPECT_TRUE(context->allocate(100));

	EXPECT_EQ(EALREADY, errorOf(supervisor->begin(*context)));
	context->end(EndReason::Closed);
	EXPECT_TRUE(isGone(context));
	EXPECT_EQ(1, told->started) << "It is told once";
}


TEST_F(TestWorkerLifetime, doesNotWaitForASilentWorker) {
	begin(LYING_WORKER, {.start = 500ms});
	auto const told	   = std::make_shared<Told>();
	auto const context = makeObserved(told, "says-nothing");
	ASSERT_TRUE(context);
	ASSERT_TRUE(supervisor->begin(*context));
	EXPECT_EQ(0, told->started);
	EXPECT_EQ(ContextState::Starting, context->state());
	EXPECT_EQ(EAGAIN, errorOf(context->allocate(100)));

	ASSERT_TRUE(isStarted(told));
	EXPECT_EQ(EndReason::WorkerTimeout, told->reason);
	EXPECT_TRUE(isGone(context));
	EXPECT_EQ(1, told->started);
}


TEST_F(TestWorkerLifetime, tellsOfStartsThatFail) {
	begin(LYING_WORKER, {.start = 500ms});
	{
		auto const told		   = std::make_shared<Told>();
		auto const context	   = makeObserved(told);
		processes.failsToStart = true;
		auto const error	   = errorOf(supervisor->begin(*context));
		processes.failsToStart = false;
		EXPECT_EQ(EAGAIN, error);
		ASSERT_TRUE(isStarted(told));
		EXPECT_EQ(EndReason::WorkerExit, told->reason);
		EXPECT_TRUE(isGone(context));
	}
	{  // It is ended while a thread starts its process
		auto const told		  = std::make_shared<Told>();
		auto const context	  = makeObserved(told);
		processes.isStarting  = false;
		processes.delayBefore = 100ms;
		auto starting		  = std::jthread{[&]() { EXPECT_EQ(ECANCELED, errorOf(supervisor->begin(*context))); }};
		ASSERT_TRUE(becomesTrue([&]() { return processes.isStarting.load(); }));
		context->end(EndReason::Closed);
		ASSERT_TRUE(isStarted(told));
		EXPECT_EQ(EndReason::Closed, told->reason);
		starting.join();
		processes.delayBefore = 0ms;
		EXPECT_TRUE(isGone(context));
		EXPECT_EQ(1, told->started);
	}
	{  // Nobody has begun to start it
		auto const told	   = std::make_shared<Told>();
		auto const context = makeObserved(told);
		context->end(EndReason::Closed);
		ASSERT_TRUE(isStarted(told));
		EXPECT_EQ(EndReason::Closed, told->reason);
		EXPECT_EQ(ECANCELED, errorOf(supervisor->begin(*context)));
	}
	{  // Nor does anybody end it
		auto const told	   = std::make_shared<Told>();
		auto const context = makeObserved(told);
		ASSERT_TRUE(isStarted(told));
		EXPECT_EQ(EndReason::WorkerTimeout, told->reason);
		EXPECT_TRUE(isGone(context));
	}
}


/// To free the shared memory can take long, and the thread of the server must not do that.
TEST_F(TestWorkerLifetime, freesALostContextOnItsOwnThread) {
	beginHonest();
	auto const told	   = std::make_shared<Told>();
	auto	   context = makeObserved(told);
	ASSERT_TRUE(context && supervisor->start(*context));
	ASSERT_EQ(0, ::kill(context->processId(), SIGKILL));
	ASSERT_TRUE(isGone(context));
	ASSERT_TRUE(becomesTrue([&]() { return context.use_count() == 1; })) << "The supervisor has forgotten it";

	supervisor->drop(mv(context));
	EXPECT_FALSE(context);
	ASSERT_TRUE(becomesTrue([&]() { return told->destroyedBy.load() != std::thread::id{}; }));
	EXPECT_EQ(told->supervisor.load(), told->destroyedBy.load());
	EXPECT_NE(std::this_thread::get_id(), told->destroyedBy.load());
	supervisor->drop({});
}


TEST_F(TestWorkerLifetime, doesNotEndWhatIsDropped) {
	beginHonest();
	auto const told	   = std::make_shared<Told>();
	auto	   context = makeObserved(told);
	ASSERT_TRUE(context && supervisor->start(*context));
	auto const observed = std::weak_ptr{context};

	supervisor->drop(mv(context));
	std::this_thread::sleep_for(20ms);
	auto other = observed.lock();
	ASSERT_TRUE(other);
	EXPECT_TRUE(other->allocate(100)) << "Somebody else can still use it";

	other->end(EndReason::Closed);
	supervisor->drop(mv(other));
	ASSERT_TRUE(becomesTrue([&]() { return told->destroyedBy.load() != std::thread::id{}; }));
	EXPECT_TRUE(observed.expired());
	EXPECT_EQ(told->supervisor.load(), told->destroyedBy.load());
}


TEST_F(TestWorkerLifetime, takesReferencesFromManyThreads) {
	constexpr auto Threads = 8;
	beginHonest();
	for (auto round = 0; round < 50; ++round) {
		auto const told	   = std::make_shared<Told>();
		auto	   context = makeObserved(told);  // Has no process, so this is fast
		ASSERT_TRUE(context);
		auto const observed	  = std::weak_ptr{context};
		auto	   references = std::vector<Context>(Threads, context);
		context->end(EndReason::Closed);
		context.reset();
		runMany(Threads, [&](int t) noexcept { supervisor->drop(mv(references[static_cast<size_t>(t)])); });
		ASSERT_TRUE(becomesTrue([&]() { return told->destroyedBy.load() != std::thread::id{}; }));
		ASSERT_TRUE(observed.expired());
		ASSERT_EQ(told->supervisor.load(), told->destroyedBy.load());
	}
}


TEST_F(TestWorkerLifetime, freesWhatWasDroppedLast) {
	beginHonest();
	auto const told	   = std::make_shared<Told>();
	auto	   context = makeObserved(told);
	ASSERT_TRUE(context && supervisor->start(*context));
	supervisor->drop(mv(context));
	supervisor.reset();
	EXPECT_NE(std::thread::id{}, told->destroyedBy.load());
}


/// As on SIGTERM: the server only ends when no thread waits any more.
TEST_F(TestWorkerLifetime, stopsAllWhoWait) {
	constexpr auto Each = 20;
	begin(LYING_WORKER);
	auto const busy		= start();
	auto const idle		= start();
	auto const starting = make("says-nothing");
	ASSERT_TRUE(busy && idle && starting) << log.lines;
	auto const buffer = busy->allocate(MiB);
	ASSERT_TRUE(buffer);

	// It has 8 requests and one place, so most wait for those, and the others for answers
	hold(busy);
	auto const data		= Bytes(MiB);
	auto	   canceled = std::atomic<int>{0};
	auto waiting = runMany(Each, [&](int) { canceled += errorOf(busy->write(*buffer, 0, viewOf(data))) == ECANCELED; });
	auto others	 = runMany(Each, [&](int) { canceled += errorOf(busy->allocate(1)) == ECANCELED; });
	auto starter = runMany(1, [&](int) { canceled += errorOf(supervisor->start(*starting)) == ECANCELED; });
	ASSERT_TRUE(becomesTrue([&]() { return busy->bufferCount() == Each + 1; }));
	ASSERT_TRUE(becomesTrue([&]() { return starting->processId() > 0; }));
	std::this_thread::sleep_for(50ms);
	ASSERT_EQ(0, canceled);

	processes.areStuck = true;  // Nobody waits for that either
	auto const began   = Clock::now();
	supervisor->stop();
	EXPECT_GT(50ms, Clock::now() - began) << "The control thread has more to do";
	waiting.clear();
	others.clear();
	starter.clear();
	EXPECT_GT(1s, Clock::now() - began);
	EXPECT_EQ(2 * Each + 1, canceled);
	EXPECT_TRUE(becomesTrue([&]() { return idle->reason() == EndReason::Closed; }));
	EXPECT_FALSE(make()) << "There are no new ones";

	processes.areStuck = false;
	EXPECT_TRUE(isGone(busy) && isGone(idle) && isGone(starting)) << "It still reaps";
	supervisor->stop();
}


TEST_F(TestWorkerLifetime, stopsWhatNobodyUses) {
	beginHonest();
	auto const context = start();
	ASSERT_TRUE(context);
	std::this_thread::sleep_for(150ms);  // Nothing has a limit now, so the supervisor only wakes if it is told to
	supervisor->stop();
	EXPECT_TRUE(isGone(context));
	EXPECT_EQ(EndReason::Closed, context->reason());
}
