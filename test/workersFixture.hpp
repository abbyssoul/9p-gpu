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
 * 9p-gpud unit tests: what tests with real worker processes have in common
 *	@file		test/workersFixture.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_TEST_WORKERSFIXTURE_HPP
#define GPUD_TEST_WORKERSFIXTURE_HPP

#include "supervisor.hpp"

#include <gtest/gtest.h>

#include <solace/output_utils.hpp>
#include <solace/posixErrorDomain.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <sys/wait.h>


namespace gpud::test {

using Clock = std::chrono::steady_clock;

struct RecordedLog final : public apsio::LogSink {
	void write(apsio::LogLevel, Solace::StringView text) noexcept override {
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
	Result<WorkerProcess> start(StartRequest const& request) override {
		isStarting = true;
		std::this_thread::sleep_for(delayBefore.load());
		if (failsToStart) {
			return Solace::makeError(Solace::GenericError::AGAIN, "test");
		}
		auto made = WorkerProcesses::start(request);
		std::this_thread::sleep_for(delayAfter.load());
		return made;
	}

	Solace::Optional<WorkerExit> reap(WorkerProcess const& process) noexcept override {
		return areStuck ? Solace::none : WorkerProcesses::reap(process);
	}

	std::atomic<bool>					   isStarting{false};
	std::atomic<bool>					   failsToStart{false};
	std::atomic<bool>					   areStuck{false};
	std::atomic<std::chrono::milliseconds> delayBefore{std::chrono::milliseconds{0}};
	std::atomic<std::chrono::milliseconds> delayAfter{std::chrono::milliseconds{0}};
};

template <typename Condition>
bool
becomesTrue(Condition&& condition, std::chrono::milliseconds limit = std::chrono::seconds{2}) {
	auto const end = Clock::now() + limit;
	while (!condition()) {
		if (Clock::now() > end) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}
	return true;
}

inline int
countDescriptors() {
	auto const all = std::filesystem::directory_iterator{"/proc/self/fd"};
	return static_cast<int>(std::distance(begin(all), end(all)));
}


class TestWorkers : public ::testing::Test {
protected:
	static constexpr Solace::uint64 MaxBytes = 16ULL * 1024 * 1024 * 1024;

	using Context = std::shared_ptr<GpuContext>;

	void TearDown() override {
		supervisor.reset();
		EXPECT_EQ(0U, quota->contexts());
		EXPECT_EQ(0U, quota->bytes());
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

	Context make(char const* backend = "mock", GpuContext::Settings settings = {}) {
		auto place = ShareQuota::takePlace(quota);
		if (!place) {
			return {};
		}
		settings.id		 = ++lastId;
		settings.backend = backend;
		auto made		 = supervisor->makeContext(settings, place.move());
		return made ? made.moveResult() : Context{};
	}

	Context start(char const* backend = "mock", GpuContext::Settings const& settings = {}) {
		auto context = make(backend, settings);
		return context && supervisor->start(*context) ? context : Context{};
	}

	bool isGone(Context const& context, std::chrono::milliseconds limit = std::chrono::seconds{2}) {
		return becomesTrue([&]() { return context->state() == ContextState::Gone; }, limit);
	}

	RecordedLog					log;
	TestProcesses				processes;
	std::shared_ptr<ShareQuota> quota = std::make_shared<ShareQuota>(64, MaxBytes);
	std::atomic<Solace::uint32> lastId{0};
	std::unique_ptr<Supervisor> supervisor;
};

}  // End of namespace gpud::test
#endif  // GPUD_TEST_WORKERSFIXTURE_HPP
