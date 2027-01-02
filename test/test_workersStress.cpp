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
 * 9p-gpud unit tests: many threads start, use and end contexts at random, and nothing is left
 *	@file		test/test_workersStress.cpp
 *
 * GPUD_STRESS_SECONDS says how long, and GPUD_STRESS_SEED repeats the choices of a run, but not its timing.
 ******************************************************************************/
#include "faults.hpp"
#include "workersFixture.hpp"

#include <array>
#include <cerrno>
#include <iostream>
#include <semaphore>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;


namespace {

/// Somebody waits for a command. It is on the stack of that thread: if it finished twice, a sanitizer would notice.
struct Pending {
	std::binary_semaphore isOver{0};
	int					  status{0};
};

struct Finisher final : public ContextObserver {
	void onStarted(GpuContext&) noexcept override { ++started; }

	void onFinished(GpuContext&, CommandResult const& result) noexcept override {
		++finished;
		if (result.tag != 0) {
			auto& pending  = *reinterpret_cast<Pending*>(result.tag);
			pending.status = result.status;
			pending.isOver.release();
		}
	}

	std::atomic<uint64> started{0};
	std::atomic<uint64> finished{0};
};

/// A context that threads share.
struct Item {
	std::shared_ptr<GpuContext> context;
	bool						isHonest{true};
	bool						isLeftAlone{false};  //!< Nobody closes it, so that time limits are reached
	std::atomic<bool>			isSpoiled{false};  //!< It was given a kernel that hangs or crashes
};

int
numberFrom(char const* variable, int otherwise) {
	auto const* const text = std::getenv(variable);
	return text ? std::atoi(text) : otherwise;
}


class TestWorkersStress : public TestWorkers {
protected:
	using Random = std::minstd_rand;

	static constexpr size_t SlotCount	= 12;
	static constexpr int	ThreadCount = 16;

	static bool	  happens(Random& random, uint32 percent) { return random() / 7 % 100 < percent; }
	static uint32 below(Random& random, uint32 limit) { return static_cast<uint32>(random() / 7 % limit); }

	/// Those that reach a time limit take long, so that there would be few of them.
	static char const* chooseFault(Random& random) {
		if (happens(random, 30)) {
			return happens(random, 50) ? "says-nothing" : "answers-never";
		}
		return Faults[below(random, Faults.size())];
	}

	void fail(std::string const& what) {
		auto const lock = std::lock_guard{_mutex};
		if (_failures.size() < 10) {
			_failures.push_back(what);
		}
	}

	/// Whether an operation has worked. If not, there must be a good reason.
	bool check(Item const& item, char const* what, int error) {
		if (error == 0) {
			return true;
		}
		auto const reason = item.context->reason();
		auto const isFull = error == ENOMEM || error == ENOSPC || error == EBUSY;
		auto const isGood = isFull || (error == ECANCELED && reason == EndReason::Closed) ||
							(error == EIO && reason != EndReason::Closed && reason != EndReason::None &&
							 (!item.isHonest || item.isSpoiled));
		if (!isGood && item.isHonest) {
			fail(std::string{what} + ": error " + std::to_string(error) + ", reason " + nameOf(reason).data());
		}
		return false;
	}

	/// Put a new one there, and start it. Others can use and end it from before its start.
	void replace(size_t slot, Random& random) {
		auto item		  = std::make_shared<Item>();
		item->isHonest	  = !happens(random, 20);
		item->isLeftAlone = !item->isHonest && happens(random, 50);
		item->context	  = make(item->isHonest ? "mock" : chooseFault(random),
								 {.maxBuffers = 8, .sharedBytes = (1 + below(random, 3)) * MiB, .observer = _finisher});
		if (!item->context) {  // Too many are ending
			++_refused;
			std::this_thread::sleep_for(1ms);
			return;
		}
		auto before = item;
		{
			auto const lock = std::lock_guard{_mutex};
			std::swap(before, _slots[slot]);
			_all.push_back(item);
		}
		if (before) {
			before->context->end(EndReason::Closed);
			supervisor->drop(std::shared_ptr{before->context});  // Others can do so at the same time
		}
		auto const doesWait = happens(random, 50);
		check(*item, "start",
			  errorOf(doesWait ? supervisor->start(*item->context) : supervisor->begin(*item->context)));
	}

	bool run(Item const& item, char const* what, KernelRun const& kernel, Pending* pending) {
		auto const error = errorOf(item.context->run(kernel, reinterpret_cast<uintptr_t>(pending)));
		_accepted += error == 0;
		return check(item, what, error);
	}

	bool runAndWait(Item const& item, char const* what, KernelRun const& kernel) {
		auto pending = Pending{};
		if (!run(item, what, kernel, &pending)) {
			return false;
		}
		if (!pending.isOver.try_acquire_for(60s)) {
			std::cerr << "A command did not finish: " << what << '\n';
			std::abort();
		}
		return check(item, what, pending.status);
	}

	/// Write, have it copied, and compare.
	void use(Item& item, Random& random) {
		auto&	   context = *item.context;
		auto const size	   = uint64{4} * (1 + (happens(random, 20) ? below(random, 500'000) : below(random, 2'000)));
		auto const from	   = context.allocate(size);
		if (!check(item, "allocate", errorOf(from))) {
			return;
		}
		auto const to = context.allocate(size);
		if (check(item, "allocate", errorOf(to))) {
			auto const data	 = makeRandom(size, static_cast<uint32>(random()));
			auto	   found = Bytes(size);
			auto const isOk =
				check(item, "write", errorOf(context.write(*from, 0, viewOf(data)))) &&
				runAndWait(item, "copy", makeRun("copy", {bufferOf(*from), bufferOf(*to)}, size / 4)) &&
				check(item, "read", errorOf(context.read(*to, 0, wrapMemory(found.data(), found.size()))));
			if (isOk && item.isHonest) {
				_copied += size;
				if (found != data) {
					fail("Other data than was written");
				}
			}
			if (happens(random, 30)) {  // Nobody waits for this one, and its buffer is freed meanwhile
				run(item, "fill", makeRun("fill", {bufferOf(*to), valueOf(1U)}, size / 4), nullptr);
			}
			check(item, "free", errorOf(context.free(*to)));
		}
		check(item, "free", errorOf(context.free(*from)));
	}

	void act(Random& random) {
		auto const slot = size_t{below(random, SlotCount)};
		auto	   item = std::shared_ptr<Item>{};
		{
			auto const lock = std::lock_guard{_mutex};
			item			= _slots[slot];
		}
		if (!item || item->context->reason() != EndReason::None) {
			replace(slot, random);
		} else if (item->context->state() != ContextState::Active) {
			if (!item->isLeftAlone && happens(random, 2)) {  // While it starts
				item->context->end(EndReason::Closed);
			}
			std::this_thread::sleep_for(100us);
		} else if (!item->isLeftAlone && happens(random, 3)) {
			item->context->end(EndReason::Closed);
		} else if (happens(random, 1)) {
			item->isSpoiled = true;
			run(*item, "spoil", makeRun(happens(random, 50) ? "hang" : "crash"), nullptr);
		} else {
			use(*item, random);
		}
	}

	/// By chance, a short run can have no worker that exits. Then it goes on.
	bool hasTestedEnough() {
		auto const lock = std::lock_guard{_mutex};
		auto const has	= [&](EndReason reason) {
			return std::ranges::any_of(_all,
									   [&](auto const& item) noexcept { return item->context->reason() == reason; });
		};

		return has(EndReason::WorkerExit) && has(EndReason::Protocol);
	}

	std::mutex									 _mutex;
	std::vector<std::string>					 _failures;
	std::array<std::shared_ptr<Item>, SlotCount> _slots;
	std::vector<std::shared_ptr<Item>>			 _all;
	std::shared_ptr<Finisher> const				 _finisher = std::make_shared<Finisher>();
	std::atomic<uint64>							 _accepted{0};
	std::atomic<uint64>							 _copied{0};
	std::atomic<uint64>							 _refused{0};
};

}  // anonymous namespace


TEST_F(TestWorkersStress, leavesNothing) {
	auto const time = std::chrono::seconds{numberFrom("GPUD_STRESS_SECONDS", 5)};
	auto const seed = numberFrom("GPUD_STRESS_SEED", static_cast<int>(std::random_device{}() % 1'000'000));
	std::cout << "Seed " << seed << ", " << time.count() << " s\n";

	quota = std::make_shared<ShareQuota>(16, 12 * MiB);
	begin(LYING_WORKER, {.start = 3s, .request = 3s, .command = 3s});
	auto const first = start();  // What is made once, is made
	ASSERT_TRUE(first);
	first->end(EndReason::Closed);
	ASSERT_TRUE(isGone(first));
	auto const before = countDescriptors();

	auto const end = Clock::now() + time;
	runMany(ThreadCount, [&](int t) {
		auto random = Random{static_cast<uint32>(seed * 100 + t + 1)};
		while (Clock::now() < end || (!hasTestedEnough() && Clock::now() < end + 30s)) {
			act(random);
		}
	});

	for (auto const& item : _slots) {
		if (item && item->isHonest && !item->isSpoiled) {  // All buffers were freed, so nothing may be charged
			auto const isUnused = [&]() { return item->context->chargedBytes() == 0; };
			EXPECT_TRUE(becomesTrue(isUnused, 10s)) << item->context->chargedBytes();
		}
		if (item) {
			item->context->end(EndReason::Closed);
		}
	}
	auto reasons = std::array<uint64, 6>{};
	for (auto const& item : _all) {
		EXPECT_TRUE(isGone(item->context, 10s));
		++reasons[static_cast<size_t>(item->context->reason())];
	}
	EXPECT_EQ(_all.size(), _finisher->started) << "Each start is over once";
	EXPECT_EQ(_accepted, _finisher->finished) << "Each command finishes once";
	EXPECT_EQ(0U, supervisor->stuckCount());
	EXPECT_EQ(0U, quota->bytes());
	EXPECT_EQ(0U, quota->contexts());
	for (auto const& text : _failures) {
		ADD_FAILURE() << text;
	}

	auto const count = _all.size();
	for (size_t i = 1; i < reasons.size(); ++i) {
		std::cout << nameOf(static_cast<EndReason>(i)) << ": " << reasons[i] << ", ";
		auto const isRare = static_cast<EndReason>(i) == EndReason::WorkerTimeout ||
							static_cast<EndReason>(i) == EndReason::KernelTimeout;
		EXPECT_TRUE(reasons[i] > 0 || (isRare && time < 20s))
			<< "This run did not test all: " << nameOf(static_cast<EndReason>(i));
	}
	std::cout << count << " contexts, " << _accepted << " commands, " << _copied / MiB << " MiB copied, " << _refused
			  << " refused\n";
	EXPECT_LT(50U * static_cast<uint64>(time.count()), _accepted);

	// Nobody else has a reference now, and each is given back by two threads at the same time
	_slots		  = {};
	auto contexts = std::vector<Context>{};
	for (auto const& item : _all) {
		contexts.push_back(mv(item->context));
	}
	_all.clear();
	auto others = contexts;
	runMany(2, [&](int t) noexcept {
		for (auto& context : t == 0 ? contexts : others) {
			supervisor->drop(mv(context));
		}
	});
	EXPECT_TRUE(becomesTrue([&]() { return _finisher.use_count() == 1; })) << "A context was not freed";
	EXPECT_TRUE(becomesTrue([&]() { return countDescriptors() <= before; })) << before << ' ' << countDescriptors();
}
