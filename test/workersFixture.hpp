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

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <signal.h>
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
		if (made) {
			lastStarted = (*made).id;
		}
		std::this_thread::sleep_for(delayAfter.load());
		return made;
	}

	Solace::Optional<WorkerExit> reap(WorkerProcess const& process) noexcept override {
		return areStuck ? Solace::none : WorkerProcesses::reap(process);
	}

	std::atomic<bool>					   isStarting{false};
	std::atomic<bool>					   failsToStart{false};
	std::atomic<pid_t>					   lastStarted{-1};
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


constexpr auto MiB = Solace::uint64{1024 * 1024};
constexpr auto GiB = 1024 * MiB;

using Bytes = std::vector<Solace::byte>;

inline Bytes
makeRandom(size_t size, Solace::uint32 seed) {
	auto random = std::minstd_rand{seed + 1};
	auto result = Bytes(size);
	std::ranges::generate(result, [&]() { return static_cast<Solace::byte>(random() >> 8); });

	return result;
}

inline Solace::MemoryView
viewOf(Bytes const& bytes) {
	return Solace::wrapMemory(bytes.data(), bytes.size());
}

/// Number of the error, or 0.
template <typename T>
int
errorOf(Result<T> const& result) {
	return result ? 0 : result.getError().value();
}

/// The number that an operation has returned, or 0 if it has failed.
inline Solace::uint64
orZero(Result<Solace::uint64> const& number) {
	return number ? *number : 0;
}

/// Number of the last batch that a queue has accepted.
inline Solace::uint64
lastBatch(std::shared_ptr<GpuContext> const& context, QueueId queue = 0) {
	auto const info = context->queueInfo(queue);
	return info ? (*info).lastAccepted : 0;
}


inline KernelArgument
bufferOf(BufferId buffer, Solace::uint64 offset = 0) {
	return {.kind = KernelArgument::Kind::Buffer, .value = buffer, .offset = offset};
}

inline KernelArgument
valueOf(Solace::uint32 value) {
	return {.kind = KernelArgument::Kind::Value, .size = 4, .value = value};
}

inline KernelArgument
valueOf(float value) {
	return valueOf(std::bit_cast<Solace::uint32>(value));
}

inline KernelRun
makeRun(std::string_view name, std::vector<KernelArgument> const& arguments = {}, Solace::uint64 count = 1) {
	auto run		  = KernelRun{};
	run.nameSize	  = static_cast<Solace::uint32>(name.size());
	run.argumentCount = static_cast<Solace::uint32>(arguments.size());
	run.global[0]	  = count;
	std::ranges::copy(name, run.name.begin());
	std::ranges::copy(arguments, run.arguments.begin());

	return run;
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

	/// Read, and compare. What is to be read starts with something else.
	static ::testing::AssertionResult contains(Context const& context, BufferId buffer, Solace::uint64 offset,
											   Bytes const& expected) {
		auto	   found = Bytes(expected.size(), 0xA5);
		auto const count = context->read(buffer, offset, Solace::wrapMemory(found.data(), found.size()));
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

	static bool isRunning(pid_t process) {
		auto file  = std::ifstream{"/proc/" + std::to_string(process) + "/stat"};
		auto words = std::string{};
		std::getline(file, words);
		auto const end = words.rfind(')');  // Of its name. The state follows
		return end != std::string::npos && end + 2 < words.size() && words[end + 2] != 'Z';
	}

	RecordedLog					log;
	TestProcesses				processes;
	std::shared_ptr<ShareQuota> quota = std::make_shared<ShareQuota>(64, MaxBytes);
	std::atomic<Solace::uint32> lastId{0};
	std::unique_ptr<Supervisor> supervisor;
};

}  // End of namespace gpud::test
#endif  // GPUD_TEST_WORKERSFIXTURE_HPP
