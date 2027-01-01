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
 * 9p-gpud unit tests: start and end of workers, with real processes
 *	@file		test/test_workers.cpp
 ******************************************************************************/
#include "supervisor.hpp"

#include "signals.hpp"

#include <gtest/gtest.h>

#include <solace/output_utils.hpp>
#include <solace/posixErrorDomain.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace Solace;
using namespace gpud;
using namespace std::chrono_literals;


namespace {

using Clock = std::chrono::steady_clock;

struct RecordedLog final : public apsio::LogSink {
	void write(apsio::LogLevel, StringView text) noexcept override {
		auto const lock = std::lock_guard{mutex};
		lines.append(text.data(), text.size()).push_back('\n');
	}

	bool has(std::string_view text) {
		auto const lock = std::lock_guard{mutex};
		return lines.find(text) != std::string::npos;
	}

	std::mutex	mutex;
	std::string lines;
};

/// Can claim that processes do not end, and start them slowly or not at all.
struct TestProcesses final : public WorkerProcesses {
	gpud::Result<WorkerProcess> start(StartRequest const& request) override {
		isStarting = true;
		std::this_thread::sleep_for(delayBefore.load());
		if (failsToStart) {
			return makeError(GenericError::AGAIN, "test");
		}
		auto made = WorkerProcesses::start(request);
		std::this_thread::sleep_for(delayAfter.load());
		return made;
	}

	Optional<WorkerExit> reap(WorkerProcess const& process) noexcept override {
		return areStuck ? none : WorkerProcesses::reap(process);
	}

	std::atomic<bool>					   isStarting{false};
	std::atomic<bool>					   failsToStart{false};
	std::atomic<bool>					   areStuck{false};
	std::atomic<std::chrono::milliseconds> delayBefore{0ms};
	std::atomic<std::chrono::milliseconds> delayAfter{0ms};
};

template <typename Condition>
bool
becomesTrue(Condition&& condition, std::chrono::milliseconds limit = 2s) {
	auto const end = Clock::now() + limit;
	while (!condition()) {
		if (Clock::now() > end) {
			return false;
		}
		std::this_thread::sleep_for(1ms);
	}
	return true;
}

int
countDescriptors() {
	auto const all = std::filesystem::directory_iterator{"/proc/self/fd"};
	return static_cast<int>(std::distance(begin(all), end(all)));
}


class TestWorkers : public ::testing::Test {
protected:
	using Context = std::shared_ptr<GpuContext>;

	void TearDown() override {
		supervisor.reset();
		EXPECT_EQ(0U, quota->contexts());
		EXPECT_EQ(-1, ::waitpid(-1, nullptr, WNOHANG)) << "A process was left";
	}

	void begin(std::string const& program, Supervisor::Limits limits = {}) {
		auto file = openWorkerProgram(program);
		ASSERT_TRUE(file) << program;
		auto made = Supervisor::make(file.moveResult(), limits, processes, &log);
		ASSERT_TRUE(made);
		supervisor = made.moveResult();
	}

	void beginHonest(Supervisor::Limits limits = {}) {
		auto const path = findWorkerProgram();
		ASSERT_TRUE(path);
		begin(*path, limits);
	}

	Context make(char const* backend = "mock") {
		auto place = ShareQuota::takePlace(quota);
		if (!place) {
			return {};
		}
		auto made = supervisor->makeContext({.id = ++lastId, .backend = backend, .device = 0, .sharedBytes = 1 << 20},
											place.move());
		return made ? made.moveResult() : Context{};
	}

	Context start(char const* backend = "mock") {
		auto context = make(backend);
		return context && supervisor->start(*context) ? context : Context{};
	}

	bool isGone(Context const& context, std::chrono::milliseconds limit = 2s) {
		return becomesTrue([&]() { return context->state() == ContextState::Gone; }, limit);
	}

	RecordedLog					log;
	TestProcesses				processes;
	std::shared_ptr<ShareQuota> quota = std::make_shared<ShareQuota>(64);
	std::atomic<uint32>			lastId{0};
	std::unique_ptr<Supervisor> supervisor;
};

}  // anonymous namespace


TEST_F(TestWorkers, startsAndEnds) {
	beginHonest();
	auto const context = start();
	ASSERT_TRUE(context);
	EXPECT_EQ(ContextState::Active, context->state());
	EXPECT_EQ(EndReason::None, context->reason());
	EXPECT_LT(0U, context->deviceMemory().largestBuffer);
	EXPECT_LE(context->deviceMemory().largestBuffer, context->deviceMemory().total);
	EXPECT_EQ(1U, quota->contexts());

	context->end(EndReason::Closed);
	EXPECT_NE(ContextState::Active, context->state());
	context->end(EndReason::Protocol);  // The first one stays
	EXPECT_EQ(EndReason::Closed, context->reason());
	EXPECT_TRUE(isGone(context));
	EXPECT_EQ(0U, quota->contexts());

	context->end(EndReason::Closed);  // Too late, and harmless
	EXPECT_FALSE(supervisor->start(*context));
	EXPECT_EQ("", log.lines);
}


TEST_F(TestWorkers, givesTheWorkerOnlyWhatItNeeds) {
	[[maybe_unused]] auto const signals = Signals{};  // Blocks some, and ignores SIGPIPE
	auto const					file	= Descriptor{::open("/dev/null", O_RDONLY | O_CLOEXEC)};
	// A library could forget O_CLOEXEC. The number must be none that the worker gets, as it would be replaced
	auto const leaking = Descriptor{::fcntl(file.get(), F_DUPFD, 50)};
	ASSERT_TRUE(leaking.isOpen());
	begin(LYING_WORKER);

	EXPECT_TRUE(start("is-clean")) << log.lines;
}


TEST_F(TestWorkers, runsTheSameProgramAfterAnUpdate) {
	auto const copy = std::filesystem::temp_directory_path() / ("gpud-test-" + std::to_string(::getpid()));
	auto const path = findWorkerProgram();
	ASSERT_TRUE(path);
	std::filesystem::copy_file(*path, copy);
	begin(copy);
	std::filesystem::remove(copy);
	::prctl(PR_SET_DUMPABLE, 0);  // As the daemon will be

	EXPECT_TRUE(start());
	::prctl(PR_SET_DUMPABLE, 1);
}


TEST_F(TestWorkers, refusesAProgramThatCanNotRun) {
	EXPECT_FALSE(openWorkerProgram("/nonexistent"));
	EXPECT_FALSE(openWorkerProgram("/etc/passwd"));
}


TEST_F(TestWorkers, failsToStart) {
	struct Case {
		char const* fault;
		EndReason	reason;
		char const* inLog;
	};
	begin(LYING_WORKER, {.start = 300ms});
	for (auto const& [fault, reason, inLog] : {
			 Case{"exits", EndReason::WorkerExit, "code 7"},
			 Case{"crashes", EndReason::WorkerExit, "signal 6"},
			 Case{"closes-socket", EndReason::WorkerExit, "signal 9"},
			 Case{"empty", EndReason::WorkerExit, "(worker-exit)"},
			 Case{"says-nothing", EndReason::WorkerTimeout, "(worker-timeout)"},
			 Case{"other-magic", EndReason::Protocol, "(protocol)"},
			 Case{"other-version", EndReason::Protocol, "(protocol)"},
			 Case{"other-kind", EndReason::Protocol, "(protocol)"},
			 Case{"reserved", EndReason::Protocol, "(protocol)"},
			 Case{"unused-value", EndReason::Protocol, "(protocol)"},
			 Case{"request-number", EndReason::Protocol, "(protocol)"},
			 Case{"status", EndReason::Protocol, "(protocol)"},
			 Case{"no-memory", EndReason::Protocol, "(protocol)"},
			 Case{"buffer-too-large", EndReason::Protocol, "(protocol)"},
			 Case{"short", EndReason::Protocol, "(protocol)"},
			 Case{"long", EndReason::Protocol, "(protocol)"},
		 }) {
		SCOPED_TRACE(fault);
		auto const context = make(fault);
		ASSERT_TRUE(context);

		auto const began   = Clock::now();
		auto const started = supervisor->start(*context);
		EXPECT_GT(2s, Clock::now() - began);
		ASSERT_FALSE(started);
		EXPECT_EQ(makeError(GenericError::IO, nameOf(reason)), started.getError());
		EXPECT_EQ(reason, context->reason());
		EXPECT_TRUE(isGone(context));
		EXPECT_EQ(0U, quota->contexts());
		EXPECT_TRUE(log.has("Context " + std::to_string(context->id()) + " was lost")) << log.lines;
		EXPECT_TRUE(log.has(inLog)) << log.lines;
	}
}


TEST_F(TestWorkers, noticesWhenAnActiveWorkerEnds) {
	begin(LYING_WORKER);
	for (auto const* const fault : {"ready-twice", "ready-and-exits", "leaves-child"}) {
		SCOPED_TRACE(fault);
		auto const context = make(fault);
		ASSERT_TRUE(context);
		supervisor->start(*context);  // The end can come before this has returned
		EXPECT_TRUE(isGone(context, 800ms));
		EXPECT_LT(0U, context->deviceMemory().total) << "What it said before counts";
		EXPECT_EQ(std::string_view{fault} == "ready-twice" ? EndReason::Protocol : EndReason::WorkerExit,
				  context->reason());
	}
}


TEST_F(TestWorkers, reportsWhenThereCanBeNoProcess) {
	beginHonest();
	processes.failsToStart = true;
	auto const context	   = make();
	ASSERT_TRUE(context);
	auto const started = supervisor->start(*context);
	ASSERT_FALSE(started);
	EXPECT_EQ(makeError(GenericError::AGAIN, "test"), started.getError());
	EXPECT_TRUE(isGone(context));
	EXPECT_EQ(0U, quota->contexts());

	processes.failsToStart = false;
	EXPECT_TRUE(start()) << "The next one is not affected";
}


TEST_F(TestWorkers, startsAContextOnce) {
	beginHonest();
	auto const context = start();
	ASSERT_TRUE(context);
	EXPECT_FALSE(supervisor->start(*context));
	EXPECT_EQ(ContextState::Active, context->state());
}


TEST_F(TestWorkers, endsAContextThatWasNeverStarted) {
	beginHonest({.start = 200ms});
	auto const ended	= make();
	auto const leftLong = make();
	ASSERT_TRUE(ended);
	ASSERT_TRUE(leftLong);
	ended->end(EndReason::Closed);
	EXPECT_TRUE(isGone(ended, 150ms));
	EXPECT_TRUE(isGone(leftLong));
	EXPECT_EQ(EndReason::WorkerTimeout, leftLong->reason());
	EXPECT_GT(0, leftLong->processId());
}


TEST_F(TestWorkers, endsAtAnyMomentOfAStart) {
	beginHonest();
	for (auto i = 0; i < 60; ++i) {
		auto const context = make();
		ASSERT_TRUE(context);
		auto starting = std::jthread{[&]() { supervisor->start(*context); }};
		std::this_thread::sleep_for(i * 50us);  // A start takes 1 to 2 ms
		context->end(EndReason::Closed);
		starting.join();
		EXPECT_EQ(EndReason::Closed, context->reason());
		EXPECT_TRUE(isGone(context));
	}
	EXPECT_EQ(0U, quota->contexts());
}


TEST_F(TestWorkers, endsWhileTheProcessIsBeingMade) {
	beginHonest();
	for (auto const isBefore : {true, false}) {
		(isBefore ? processes.delayBefore : processes.delayAfter) = 100ms;
		processes.isStarting									  = false;
		auto const context										  = make();
		ASSERT_TRUE(context);
		auto starting = std::jthread{[&]() { EXPECT_FALSE(supervisor->start(*context)); }};
		ASSERT_TRUE(becomesTrue([&]() { return processes.isStarting.load(); }));
		std::this_thread::sleep_for(30ms);
		context->end(EndReason::Closed);
		std::this_thread::sleep_for(20ms);
		EXPECT_EQ(ContextState::Ending, context->state()) << "There can still be a process";
		EXPECT_EQ(1U, quota->contexts());
		starting.join();
		EXPECT_TRUE(isGone(context));
		processes.delayBefore = processes.delayAfter = 0ms;
	}
}


TEST_F(TestWorkers, countsPlaces) {
	quota = std::make_shared<ShareQuota>(2);
	beginHonest();
	auto const first  = start();
	auto const second = start();
	ASSERT_TRUE(first && second);
	EXPECT_FALSE(make());

	first->end(EndReason::Closed);
	ASSERT_TRUE(isGone(first));
	EXPECT_TRUE(start());
}


TEST_F(TestWorkers, keepsThePlaceOfAStuckProcess) {
	beginHonest({.reap = 200ms});
	auto const stuck = start();
	auto const other = start();
	ASSERT_TRUE(stuck && other);

	processes.areStuck = true;
	stuck->end(EndReason::Closed);
	EXPECT_TRUE(becomesTrue([&]() { return supervisor->stuckCount() == 1; }));
	EXPECT_TRUE(log.has("is still there"));
	EXPECT_EQ(ContextState::Ending, stuck->state());
	EXPECT_EQ(2U, quota->contexts());
	EXPECT_EQ(ContextState::Active, other->state());

	// It may not keep the thread busy, although the kernel says that there is something to reap
	auto const cpuTime = []() { return std::clock(); };
	auto const before  = cpuTime();
	std::this_thread::sleep_for(300ms);
	EXPECT_GT(CLOCKS_PER_SEC / 10, cpuTime() - before);

	processes.areStuck = false;
	EXPECT_TRUE(isGone(stuck));
	EXPECT_EQ(0U, supervisor->stuckCount());
	EXPECT_EQ(1U, quota->contexts());
}


TEST_F(TestWorkers, wakesWhoWaitsForAStuckStart) {
	begin(LYING_WORKER);
	auto const context = make("says-nothing");
	ASSERT_TRUE(context);
	processes.areStuck = true;
	auto starting	   = std::jthread{[&]() { supervisor->start(*context); }};
	std::this_thread::sleep_for(50ms);
	context->end(EndReason::Closed);
	starting.join();  // And not after the limit
	EXPECT_EQ(ContextState::Ending, context->state());
	processes.areStuck = false;
}


TEST_F(TestWorkers, stopsStartingButKeepsTheRest) {
	begin(LYING_WORKER);
	auto const active = start("is-clean");
	ASSERT_TRUE(active) << log.lines;

	auto const waiting	= make("says-nothing");
	auto	   starting = std::jthread{[&]() {
		auto const started = supervisor->start(*waiting);
		ASSERT_FALSE(started);
		EXPECT_EQ(errorFor(EndReason::Closed), started.getError());
	}};
	std::this_thread::sleep_for(50ms);
	auto const began = Clock::now();
	supervisor->stopStarting();
	starting.join();
	EXPECT_GT(1s, Clock::now() - began);
	EXPECT_FALSE(make("is-clean"));
	EXPECT_EQ(ContextState::Active, active->state());
}


TEST_F(TestWorkers, endsAllWithTheSupervisor) {
	beginHonest();
	auto all = std::vector<Context>{};
	for (auto i = 0; i < 10; ++i) {
		all.push_back(start());
		ASSERT_TRUE(all.back());
	}
	auto const began = Clock::now();
	supervisor.reset();
	EXPECT_GT(1s, Clock::now() - began);
	for (auto const& context : all) {
		EXPECT_EQ(ContextState::Gone, context->state());
		context->end(EndReason::Closed);  // Content that is left can still do this
	}
}


TEST_F(TestWorkers, doesNotWaitForEverForAStuckProcess) {
	beginHonest({.reap = 200ms});
	auto const context = start();
	ASSERT_TRUE(context);
	processes.areStuck = true;
	auto const began   = Clock::now();
	supervisor.reset();
	EXPECT_GT(1s, Clock::now() - began);
	EXPECT_TRUE(log.has("leaving it behind"));
	::waitpid(context->processId(), nullptr, 0);

	// The quota has nobody left to give it back: the daemon ends then
	quota = std::make_shared<ShareQuota>(1);
}


TEST_F(TestWorkers, keepsNothingOpen) {
	beginHonest();
	ASSERT_TRUE(start());  // What is made once, is made
	auto const before = countDescriptors();
	for (auto i = 0; i < 30; ++i) {
		auto context = start();
		ASSERT_TRUE(context);
		context->end(EndReason::Closed);
		ASSERT_TRUE(isGone(context));
	}
	EXPECT_TRUE(becomesTrue([&]() { return countDescriptors() <= before; })) << before << ' ' << countDescriptors();
}


TEST_F(TestWorkers, endsManyAtOnce) {
	beginHonest();
	auto failures = std::atomic<int>{0};
	{
		auto threads = std::vector<std::jthread>{};
		for (auto t = 0; t < 8; ++t) {
			threads.emplace_back([&, t]() {
				for (auto i = 0; i < 25; ++i) {
					auto const context = start();
					if (!context) {
						++failures;
						continue;
					}
					// Two at the same time, and the supervisor may notice the end of the process before
					auto other = std::jthread{[&]() noexcept { context->end(EndReason::Protocol); }};
					if (t % 2 == 0) {
						context->end(EndReason::Closed);
					}
				}
			});
		}
	}
	EXPECT_EQ(0, failures);
	EXPECT_TRUE(becomesTrue([&]() { return quota->contexts() == 0; }));
}


TEST_F(TestWorkers, endsWorkersWhenTheDaemonIsKilled) {
	auto const path = findWorkerProgram();
	ASSERT_TRUE(path);
	int ids[2];
	ASSERT_EQ(0, ::pipe2(ids, O_CLOEXEC));

	auto const daemon = ::fork();
	if (daemon == 0) {
		beginHonest();
		auto all = std::vector<Context>{};
		for (auto i = 0; i < 3; ++i) {
			all.push_back(start());
			auto const id = all.back() ? all.back()->processId() : -1;
			if (::write(ids[1], &id, sizeof(id)) != sizeof(id)) {
				::_exit(1);
			}
		}
		while (true) {
			::pause();
		}
	}

	auto workers = std::vector<Descriptor>{};
	for (auto i = 0; i < 3; ++i) {
		auto id = pid_t{-1};
		ASSERT_EQ(static_cast<ssize_t>(sizeof(id)), ::read(ids[0], &id, sizeof(id)));
		ASSERT_LT(0, id);
		workers.emplace_back(static_cast<int>(::syscall(SYS_pidfd_open, id, 0)));
		ASSERT_TRUE(workers.back().isOpen());
	}
	::kill(daemon, SIGKILL);
	::waitpid(daemon, nullptr, 0);
	for (auto const& worker : workers) {
		auto wanted = pollfd{.fd = worker.get(), .events = POLLIN, .revents = 0};
		EXPECT_EQ(1, ::poll(&wanted, 1, 2000)) << "A worker was left";
	}
	::close(ids[0]);
	::close(ids[1]);
}
