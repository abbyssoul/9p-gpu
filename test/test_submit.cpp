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
 * 9p-gpud unit tests: batches, several queues, and what tells that they are done, with real processes
 *	@file		test/test_submit.cpp
 ******************************************************************************/
#include "batch.hpp"
#include "context.hpp"
#include "contextWaits.hpp"
#include "queueFixture.hpp"

#include <algorithm>
#include <numeric>
#include <random>
#include <tuple>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;


namespace {

using Names	 = std::vector<std::string>;
using Events = std::vector<QueueEvent>;

constexpr auto Whole = QueueEvent::WholeBatch;

/// One kernel with its arguments.
BatchBuilder&
add(BatchBuilder& batch, StringLiteral name, std::vector<BatchCommand> const& arguments = {}, uint64 count = 1) {
	batch.add(command::BindProgram{0, name});
	for (auto const& argument : arguments) {
		batch.add(argument);
	}
	return batch.add(command::Dispatch{1, false, {}, {count, 0, 0}, {}});
}

BatchBuilder
makeBatch(uint64 number, StringLiteral name, std::vector<BatchCommand> const& arguments = {}, uint64 count = 1) {
	auto batch = BatchBuilder{number};
	add(batch, name, arguments, count);
	return batch;
}

MemoryView
asBytes(uint32 const& value) {
	return wrapMemory(reinterpret_cast<byte const*>(&value), sizeof(value));
}

/// The number, command and status of events.
using Short = std::tuple<uint64, uint32, int>;

std::vector<Short>
shortOf(Events const& events) {
	auto result = std::vector<Short>{};
	for (auto const& event : events) {
		result.emplace_back(event.batch, event.command, static_cast<int>(event.status));
	}
	return result;
}


class TestSubmit : public TestQueue {
protected:
	/// @return 0, or the error of the write.
	static int submit(File& file, BatchBuilder& batch) { return submit(file, batch.bytes()); }
	static int submit(File& file, BatchBuilder&& batch) { return submit(file, batch.bytes()); }
	static int submit(File& file, MemoryView bytes) {
		auto const content = file.share(WriteOnly);
		if (!content || !*content) {
			return -1;
		}
		auto const written = (*content)->write(12345, bytes);  // Its offset means nothing
		EXPECT_TRUE(!written || *written == bytes.size());
		return errorOf(written);
	}

	/// What a read gets at once, or none if it would have to wait.
	static Optional<Events> readEvents(File& file, size_t most = 2000, uint64 offset = 0) {
		auto	   events = Events(most);
		auto const read	  = file.readAtOnce(offset, wrapMemory(events.data(), most * sizeof(QueueEvent)));
		EXPECT_TRUE(read) << errorOf(read);
		if (!read || !*read) {
			return none;
		}
		EXPECT_EQ(0U, **read % sizeof(QueueEvent));
		events.resize(**read / sizeof(QueueEvent));
		return Optional<Events>{mv(events)};
	}

	static Waiting beginRead(File& file) {
		auto wait = file.wait(kasofs::WaitKind::Data);
		EXPECT_TRUE(wait && *wait) << errorOf(wait);
		auto waiting = Waiting{.wait = wait ? wait.moveResult() : nullptr};
		if (waiting.wait) {
			waiting.wait->start(*waiting.listener);
		}
		return waiting;
	}

	std::string const Queue0 = "ctx/1/queue/0/";
};

}  // anonymous namespace


TEST_F(TestSubmit, runsAllCommands) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	for (auto i = 0; i < 3; ++i) {
		ASSERT_TRUE(ask(*context->ctl, "alloc 16").starts_with("ok"));
	}
	EXPECT_EQ("0\n", textOf(Queue0 + "fence"));

	auto const values = std::array<float, 4>{1, 2, 3, 4};
	auto const two	  = uint32{0x40000000};  // 2.0
	auto const seven  = uint32{7};
	auto	   batch  = BatchBuilder{1};
	batch.add(command::Write{1, 0, wrapMemory(reinterpret_cast<byte const*>(values.data()), sizeof(values))})
		.add(command::Fill{2, 0, 16, asBytes(two)})
		.add(command::Barrier{});
	add(batch, "vec_add", {command::SetBuffer{0, 1}, command::SetBuffer{1, 2}, command::SetBuffer{2, 3}}, 4);
	// The same arguments again, with other sizes
	batch.add(command::Dispatch{1, false, {1, 0, 0}, {2, 0, 0}, {}});
	add(batch, "saxpy", {command::SetScalar{0, asBytes(two)}, command::SetBuffer{1, 3}, command::SetBuffer{2, 2, 8}},
		2);
	batch.add(command::Copy{2, 1, 8, 4, 8});
	add(batch, "fill", {command::SetBuffer{0, 3, 12}, command::SetScalar{1, asBytes(seven)}});

	ASSERT_EQ(0, submit(context->submit, batch));
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_EQ("1\n", textOf(Queue0 + "fence"));
	EXPECT_EQ((std::vector<float>{2, 2, 8, 10}), load<float>(*context, 2, 4));
	EXPECT_EQ((std::vector<float>{1, 8, 10, 4}), load<float>(*context, 1, 4));
	EXPECT_EQ((std::vector<float>{3, 4, 5}), load<float>(*context, 3, 3));
	EXPECT_EQ(7U, load<uint32>(*context, 3, 4).at(3));

	EXPECT_EQ("ok 2\n", ask(*context->queue, "dispatch 0 fill 1 --args buf:1 u32:1\n")) << "It goes on from there";
}


/// Batches that are sent together can overtake each other.
TEST_F(TestSubmit, ordersThemByTheirNumbers) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 8"));
	auto const three = uint32{3};
	auto const two	 = uint32{2};
	auto	   third = makeBatch(3, "fill", {command::SetBuffer{0, 1}, command::SetScalar{1, asBytes(three)}});
	auto	   other = makeBatch(2, "fill", {command::SetBuffer{0, 1}, command::SetScalar{1, asBytes(two)}});
	auto	   first = makeBatch(1, "sleep_ms", {command::SetScalar{0, asBytes(two)}});
	ASSERT_EQ(0, submit(context->submit, third));
	ASSERT_EQ(0, submit(context->submit, other));
	EXPECT_EQ(EINVAL, sync(context->submit)) << "It can not end, as the first one is missing";
	std::this_thread::sleep_for(20ms);
	EXPECT_EQ("0\n", textOf(Queue0 + "fence"));
	EXPECT_EQ((std::vector<uint32>{0}), load<uint32>(*context, 1, 1)) << "None of them has run";

	EXPECT_EQ(EINVAL, submit(context->submit, third)) << "It was used";
	EXPECT_EQ(EINVAL, submit(context->submit, makeBatch(18, "nothing"))) << "Too far ahead";
	EXPECT_EQ("error EINVAL the queue waits for a batch that is missing\n",
			  ask(*context->queue, "dispatch 0 fill 1 --args buf:1 u32:9\n"));
	ASSERT_EQ(0, submit(context->submit, first));
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_EQ((std::vector<uint32>{3}), load<uint32>(*context, 1, 1));
	EXPECT_EQ("3\n", textOf(Queue0 + "fence"));
	EXPECT_EQ(EINVAL, submit(context->submit, makeBatch(2, "nothing"))) << "Before all others";
	EXPECT_EQ(0, sync(context->submit)) << "None of those changed anything";
}


/// Whatever is wrong with a batch, those after it may not run, as they can count on its work.
TEST_F(TestSubmit, breaksIfABatchIsRefused) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 8"));
	auto const one = uint32{1};
	struct Case {
		char const*						   name;
		int								   error;
		std::function<void(BatchBuilder&)> add;
	};
	auto const cases = std::vector<Case>{
		{"no kernel", ENOENT, [](auto& batch) { add(batch, "nothing"); }},
		{"no program", ENOENT, [](auto& batch) { batch.add(command::BindProgram{5, "fill"}); }},
		{"no buffer", ENOENT, [](auto& batch) { batch.add(command::SetBuffer{0, 2}); }},
		{"past a buffer", EINVAL, [&](auto& batch) { batch.add(command::Fill{1, 4, 8, asBytes(one)}); }},
		{"no program is bound", EINVAL, [](auto& batch) { batch.add(command::Dispatch{1, false, {}, {1}, {}}); }},
		{"missing argument", EINVAL, [&](auto& batch) { add(batch, "fill", {command::SetScalar{1, asBytes(one)}}); }},
		{"nothing at all", EINVAL, [](auto&) noexcept {}},
	};
	auto next = uint64{1};
	for (auto const& [name, error, add] : cases) {
		SCOPED_TRACE(name);
		auto const fill = [&](uint64 batch) {
			return makeBatch(batch, "fill", {command::SetBuffer{0, 1}, command::SetScalar{1, asBytes(one)}});
		};
		auto events = open(Queue0 + "events");
		ASSERT_TRUE(events);
		ASSERT_EQ(0, submit(context->submit, fill(next + 2)));
		ASSERT_EQ(0, submit(context->submit, makeBatch(next, "sleep_ms", {command::SetScalar{0, asBytes(one)}})));
		auto bad = BatchBuilder{next + 1};
		bad.add(command::Fill{1, 0, 8, asBytes(one)});
		if (error == EINVAL && std::string_view{name} == "nothing at all") {
			bad = BatchBuilder{next + 1};
		}
		add(bad);
		EXPECT_EQ(error, submit(context->submit, bad));
		EXPECT_EQ(ECANCELED, submit(context->submit, fill(next + 3)));
		EXPECT_EQ(Broken, ask(*context->queue, "dispatch 0 fill 1 --args buf:1 u32:1\n"));
		EXPECT_EQ(error, sync(context->submit)) << "The first error";
		auto all = Events{};
		EXPECT_TRUE(becomesTrue([&]() {
			if (auto some = readEvents(*events)) {
				all.insert(all.end(), (*some).begin(), (*some).end());
			}
			return all.size() >= 2;
		}));
		EXPECT_EQ((std::vector<Short>{{next, Whole, 0}, {next + 2, Whole, ECANCELED}}), shortOf(all));
		EXPECT_EQ((std::vector<uint32>{0, 0}), load<uint32>(*context, 1, 2)) << "Not even a part of it";

		next += 3;
		EXPECT_EQ("ok " + std::to_string(next) + "\n", ask(*context->queue, "reset\n"));
		EXPECT_EQ(0, sync(context->submit));
	}
	EXPECT_EQ("state: active", lineOf("ctx/1", "state"));
	EXPECT_EQ(EINVAL, submit(context->submit, wrapMemory("nonsense", 8))) << "It has no number";
	EXPECT_EQ(0, sync(context->submit)) << "So it changes nothing";
	ASSERT_EQ(0, submit(context->submit, makeBatch(next, "sleep_ms", {command::SetScalar{0, asBytes(one)}})));
	EXPECT_EQ(0, sync(context->submit));
}


/// The same if a kernel fails while it runs.
TEST_F(TestSubmit, breaksIfABatchFails) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 8"));
	auto events = open(Queue0 + "events");
	ASSERT_TRUE(events);

	auto const one	= uint32{1};
	auto const fill = [&](BatchBuilder& batch) { batch.add(command::Fill{1, 0, 8, asBytes(one)}); };
	auto	   bad	= BatchBuilder{1, BatchHeader::Profile};
	fill(bad);
	add(bad, "fail");
	fill(bad);
	auto second = BatchBuilder{2};
	fill(second);
	ASSERT_EQ(0, submit(context->submit, second));
	ASSERT_EQ(0, submit(context->submit, bad));
	EXPECT_EQ(EIO, sync(context->submit));
	EXPECT_EQ("2\n", textOf(Queue0 + "fence")) << "Both are over";
	auto const all = readEvents(*events);
	ASSERT_TRUE(all);
	EXPECT_EQ((std::vector<Short>{{1, 0, 0}, {1, Whole, EIO}, {2, Whole, ECANCELED}}), shortOf(*all));
	EXPECT_EQ(ECANCELED, submit(context->submit, makeBatch(3, "fail")));
	EXPECT_EQ("ok 3\n", ask(*context->queue, "reset\n"));

	// A reset while one still runs that fails later: that is not the fault of what comes after it
	auto late = BatchBuilder{3};
	add(late, "sleep_ms", {command::SetScalar{0, asBytes(uint32{100})}});
	add(late, "fail");
	ASSERT_EQ(0, submit(context->submit, late));
	EXPECT_EQ("ok 4\n", ask(*context->queue, "reset\n"));
	auto fourth = BatchBuilder{4};
	fill(fourth);
	EXPECT_EQ(0, submit(context->submit, fourth));
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_EQ("4\n", textOf(Queue0 + "fence"));
}


/// A reset gives up what waits for a batch that never comes.
TEST_F(TestSubmit, givesUpMissingBatches) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	auto const one = uint32{1};
	auto const any = [&](uint64 number) {
		return makeBatch(number, "sleep_ms", {command::SetScalar{0, asBytes(one)}});
	};
	auto next = uint64{1};
	for (auto i = 0; i < 20; ++i) {
		ASSERT_EQ(0, submit(context->submit, any(next)));
		ASSERT_EQ(0, submit(context->submit, any(next + 3)));
		ASSERT_EQ(0, submit(context->submit, any(next + 4)));
		auto events = open(Queue0 + "events");
		ASSERT_TRUE(events);
		next += 5;
		ASSERT_EQ("ok " + std::to_string(next) + "\n", ask(*context->queue, "reset\n"));
		EXPECT_EQ(0, sync(context->submit)) << "What was before does not count";
		EXPECT_EQ(EINVAL, submit(context->submit, any(next - 3))) << "It is too late now";
		ASSERT_EQ(0, submit(context->submit, any(next)));
		ASSERT_EQ(0, sync(context->submit));
		ASSERT_EQ(std::to_string(next) + "\n", textOf(Queue0 + "fence"));
		auto const all = shortOf(*readEvents(*events));
		ASSERT_LE(3U, all.size());
		EXPECT_EQ((std::vector<Short>{{next - 2, Whole, ECANCELED}, {next - 1, Whole, ECANCELED}, {next, Whole, 0}}),
				  (std::vector<Short>{all.end() - 3, all.end()}));
		++next;
	}
}


TEST_F(TestSubmit, hasMoreQueues) {
	beginHonest();
	mount({.maxQueues = 3});
	auto const context = openQueue();
	ASSERT_TRUE(context);
	EXPECT_EQ("ok 1\n", ask(*context->ctl, "queue"));
	EXPECT_EQ("ok 2\n", ask(*context->ctl, "queue out-of-order\n"));
	EXPECT_EQ("error ENOSPC max-queues-per-context\n", ask(*context->ctl, "queue"));
	EXPECT_EQ("queues: 3", lineOf("ctx/1", "queues"));
	EXPECT_EQ((Names{"0", "1", "2"}), list("ctx/1/queue"));
	EXPECT_EQ((Names{"0", "1", "2"}), listOneByOne("ctx/1/queue"));
	EXPECT_EQ((Names{"ctl", "submit", "fence", "events"}), list("ctx/1/queue/2"));

	// Each has its own numbers, and its own errors. One that waits for a batch holds up no other
	auto first	= open("ctx/1/queue/1/submit", WriteOnly);
	auto second = open("ctx/1/queue/2/submit", WriteOnly);
	auto ctl	= openCtl("ctx/1/queue/1");
	ASSERT_TRUE(first && second && ctl);
	auto const one = uint32{1};
	ASSERT_EQ(0, submit(*second, makeBatch(2, "sleep_ms", {command::SetScalar{0, asBytes(one)}})));
	EXPECT_EQ("ok 1\n", ask(*ctl, "dispatch 0 sleep_ms 1 --args u32:1\n"));
	EXPECT_EQ(0, sync(*first));
	EXPECT_EQ(0, submit(context->submit, makeBatch(1, "fail")));
	EXPECT_EQ(EIO, sync(context->submit));
	EXPECT_EQ("ok 2\n", ask(*ctl, "dispatch 0 sleep_ms 1 --args u32:1\n"));
	EXPECT_EQ(0, sync(*first));
	EXPECT_EQ("2\n", textOf("ctx/1/queue/1/fence"));
	EXPECT_EQ("0\n", textOf("ctx/1/queue/2/fence"));

	EXPECT_EQ("error EBUSY it has batches that are not done\n", ask(*context->ctl, "free-queue 2"));
	EXPECT_EQ("error EBUSY the queue 0 is always there\n", ask(*context->ctl, "free-queue 0"));
	EXPECT_EQ("error ENOENT there is no such queue\n", ask(*context->ctl, "free-queue 3"));
	auto events = open("ctx/1/queue/1/events");
	ASSERT_TRUE(events);
	auto reading = beginRead(*events);
	EXPECT_EQ("ok\n", ask(*context->ctl, "free-queue 1"));
	EXPECT_EQ(0, finish(*events, reading));
	EXPECT_TRUE((*readEvents(*events)).empty()) << "It has ended";
	EXPECT_EQ((Names{"0", "2"}), list("ctx/1/queue"));
	EXPECT_EQ(ENOENT, errorOf(open("ctx/1/queue/1/ctl")));
	EXPECT_EQ(ENOENT, submit(*first, makeBatch(3, "fail")));
	EXPECT_EQ(ENOENT, sync(*first));
	EXPECT_EQ("error ENOENT there is no such queue\n", ask(*ctl, "reset\n"));
	EXPECT_EQ("error ENOENT there is no such queue\n", ask(*ctl, "cancel\n"));
	EXPECT_EQ("ok 3\n", ask(*context->ctl, "queue\n")) << "Numbers are not used again";

	ASSERT_EQ(0, submit(*second, makeBatch(1, "sleep_ms", {command::SetScalar{0, asBytes(one)}})));
	EXPECT_EQ(0, sync(*second));
	EXPECT_EQ("ok\n", ask(*context->ctl, "free-queue 2"));
}


TEST_F(TestSubmit, reportsEvents) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 8"));
	auto const one = uint32{1};
	ASSERT_EQ(0, submit(context->submit, makeBatch(1, "sleep_ms", {command::SetScalar{0, asBytes(one)}})));
	ASSERT_EQ(0, sync(context->submit));
	auto events = open(Queue0 + "events");
	ASSERT_TRUE(events);
	EXPECT_FALSE(readEvents(*events)) << "Only those from now on";

	auto reading = beginRead(*events);
	EXPECT_EQ(EBUSY, errorOf((*events).wait(kasofs::WaitKind::Data))) << "One at a time";
	auto other = open(Queue0 + "events");
	ASSERT_TRUE(other);
	auto alsoReading = beginRead(*other);
	takeReady(*events, 0ms);
	EXPECT_FALSE(reading.isOver());

	auto batch = BatchBuilder{2, BatchHeader::Profile};
	batch.add(command::Barrier{});
	add(batch, "sleep_ms", {command::SetScalar{0, asBytes(uint32{20})}});
	batch.add(command::Fill{1, 0, 8, asBytes(one)});
	ASSERT_EQ(0, submit(context->submit, batch));
	EXPECT_EQ(0, finish(*events, reading));
	EXPECT_EQ(0, finish(*other, alsoReading));
	auto const all = readEvents(*events);
	ASSERT_TRUE(all);
	EXPECT_EQ((std::vector<Short>{{2, 3, 0}, {2, 4, 0}, {2, Whole, 0}}), shortOf(*all));
	auto const& [slept, filled, whole] = std::tuple{(*all)[0], (*all)[1], (*all)[2]};
	EXPECT_LE(20'000'000U, slept.endNs - slept.startNs);
	EXPECT_LE(slept.submittedNs, slept.startNs);
	EXPECT_LE(slept.endNs, filled.startNs);
	EXPECT_EQ((std::tuple{slept.submittedNs, slept.startNs, filled.endNs}),
			  (std::tuple{whole.submittedNs, whole.startNs, whole.endNs}));
	EXPECT_FALSE(readEvents(*events)) << "Once each";

	EXPECT_EQ((std::vector<Short>{{2, 3, 0}}), shortOf(*readEvents(*other, 1))) << "Each file has its own position";
	EXPECT_EQ((std::vector<Short>{{2, 4, 0}, {2, Whole, 0}}), shortOf(*readEvents(*other, 2)));
	EXPECT_EQ(EINVAL, errorOf((*other).readAtOnce(0, wrapMemory(std::array<byte, 39>{}.data(), 39))));
}


/// Linux asks for more after an answer that was shorter than it wanted, and gives the program nothing until then.
TEST_F(TestSubmit, endsOnceAfterAShortAnswer) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	auto events = open(Queue0 + "events");
	ASSERT_TRUE(events);
	auto const run = [&](uint64 number) {
		ASSERT_EQ(0, submit(context->submit, makeBatch(number, "sleep_ms", {command::SetScalar{0, asBytes(0U)}})));
		ASSERT_EQ(0, sync(context->submit));
	};
	run(1);
	ASSERT_EQ(1U, (*readEvents(*events, 10, 400)).size());
	run(2);
	EXPECT_EQ(0U, (*readEvents(*events, 9, 440)).size()) << "Where it ended, although there is another";
	EXPECT_EQ(1U, (*readEvents(*events, 10, 440)).size()) << "Only once";
	run(3);
	EXPECT_EQ(1U, (*readEvents(*events, 1, 0)).size()) << "Somewhere else";
	EXPECT_FALSE(readEvents(*events, 1, 40)) << "That was no short answer";
	run(4);
	run(5);
	EXPECT_EQ(2U, (*readEvents(*events, 3, 0)).size());
	EXPECT_FALSE(readEvents(*events, 3, 0)) << "Clients of 9P always read at 0";
}


TEST_F(TestSubmit, tellsThatEventsWereMissed) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 8"));
	auto events = open(Queue0 + "events");
	ASSERT_TRUE(events);
	auto const fill = [&](uint64 number, int count) {
		auto batch = BatchBuilder{number, BatchHeader::Profile};
		for (auto i = 0; i < count; ++i) {
			batch.add(command::Fill{1, 0, 4, asBytes(0U)});
		}
		ASSERT_EQ(0, submit(context->submit, batch));
		ASSERT_EQ(0, sync(context->submit));
	};
	fill(1, 1023);  // And one for the batch
	EXPECT_EQ(1024U, (*readEvents(*events)).size()) << "As many as are kept";
	fill(2, 1024);
	EXPECT_EQ((std::vector<Short>{{2, Whole, EOVERFLOW}}), shortOf(*readEvents(*events)));
	EXPECT_FALSE(readEvents(*events)) << "It goes on from there";
	fill(3, 1);
	EXPECT_EQ((std::vector<Short>{{3, 0, 0}, {3, Whole, 0}}), shortOf(*readEvents(*events)));
}


TEST_F(TestSubmit, cancelsWaits) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "queue"));
	auto other	= open("ctx/1/queue/1/events");
	auto events = open(Queue0 + "events");
	ASSERT_TRUE(events && other);
	ASSERT_EQ("ok 1\n", ask(*context->queue, "dispatch 0 sleep_ms 1 --args u32:100\n"));
	auto waiting  = beginSync(context->submit);
	auto reading  = beginRead(*events);
	auto notTheir = beginRead(*other);
	EXPECT_EQ("ok\n", ask(*context->queue, "cancel\n"));
	EXPECT_EQ(ECANCELED, finish(context->submit, waiting));
	EXPECT_EQ(ECANCELED, finish(*events, reading));
	EXPECT_FALSE(notTheir.isOver());
	EXPECT_EQ("0\n", textOf(Queue0 + "fence"));
	EXPECT_EQ(0, sync(context->submit)) << "The work goes on, and so do later requests";
	EXPECT_EQ((std::vector<Short>{{1, Whole, 0}}), shortOf(*readEvents(*events)));

	// The end of the context: first what came of its work, and then nothing any more
	ASSERT_EQ("ok 2\n", ask(*context->queue, "dispatch 0 hang 1\n"));
	EXPECT_EQ("ok\n", ask(*context->ctl, "destroy\n"));
	EXPECT_EQ(0, finish(*other, notTheir));
	EXPECT_TRUE((*readEvents(*other)).empty());
	EXPECT_EQ((std::vector<Short>{{2, Whole, ECANCELED}}), shortOf(*readEvents(*events)));
	EXPECT_TRUE((*readEvents(*events)).empty());
	EXPECT_TRUE((*readEvents(*events)).empty());
}


/// The content of a file that is open changes, so nobody has to open it again and again.
TEST_F(TestSubmit, tellsTheLastOneAgain) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	auto fence = open(Queue0 + "fence");
	ASSERT_TRUE(fence);
	for (auto i = 1; i < 12; ++i) {
		EXPECT_EQ(std::to_string(i - 1) + "\n", readAll(*fence).first);
		ASSERT_TRUE(ask(*context->queue, "dispatch 0 sleep_ms 1 --args u32:0\n").starts_with("ok"));
		ASSERT_EQ(0, sync(context->submit));
	}
}


TEST_F(TestSubmit, limitsTheTimeOfEachQueue) {
	beginHonest({.command = 400ms});
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "queue"));
	auto other = open("ctx/1/queue/1/submit", WriteOnly);
	ASSERT_TRUE(other);
	auto const nap = [&](uint64 number, uint32 ms) {
		return makeBatch(number, "sleep_ms", {command::SetScalar{0, asBytes(ms)}});
	};
	ASSERT_EQ(0, submit(*other, nap(2, 1)));  // It waits for the first one, and that has no limit
	for (auto i = uint64{1}; i <= 3; ++i) {
		ASSERT_EQ(0, submit(context->submit, nap(i, 200)));  // Each in time, but not all together
	}
	EXPECT_EQ(0, sync(context->submit));
	ASSERT_EQ(0, submit(*other, nap(1, 1)));
	EXPECT_EQ(0, sync(*other));
	ASSERT_EQ(0, submit(*other, makeBatch(3, "hang")));
	EXPECT_EQ(EIO, sync(*other));
	EXPECT_EQ("lost-reason: kernel-timeout", lineOf("ctx/1", "lost-reason"));
}


/// Threads submit to several queues in any order. Each batch adds one, and notes what it got: that has to be its
/// number.
TEST_F(TestSubmit, keepsTheOrderUnderLoad) {
	constexpr auto Queues = 3;
	constexpr auto Each	  = uint32{400};
	beginHonest({.command = 20s});
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 12"));  // A counter for each queue
	ASSERT_EQ("ok 2\n", ask(*context->ctl, "alloc 4"));
	auto const one = 1.0F;
	ASSERT_EQ(0, store<float>(*context, 2, {one}));
	auto threads = std::vector<std::jthread>{};
	auto files	 = std::vector<File>{};
	for (auto queue = 0; queue < Queues; ++queue) {
		ASSERT_EQ("ok " + std::to_string(queue + 3) + "\n",
				  ask(*context->ctl, "alloc " + std::to_string(4 * (Each + 1))));
		if (queue > 0) {
			ASSERT_TRUE(ask(*context->ctl, queue == 1 ? "queue" : "queue out-of-order").starts_with("ok"));
		}
		files.push_back(open("ctx/1/queue/" + std::to_string(queue) + "/submit", WriteOnly).moveResult());
	}
	for (auto queue = 0U; queue < Queues; ++queue) {
		auto next = std::make_shared<std::atomic<uint32>>(0);
		for (auto t = 0U; t < 4; ++t) {
			threads.emplace_back([&, queue, next, content = (*files[queue].share(WriteOnly))]() {
				for (auto number = ++*next; number <= Each; number = ++*next) {
					auto const counter = uint64{queue} * 4;
					auto	   batch   = BatchBuilder{number};
					add(batch, "vec_add",
						{command::SetBuffer{0, 1, counter}, command::SetBuffer{1, 2},
						 command::SetBuffer{2, 1, counter}});
					batch.add(command::Barrier{}).add(command::Copy{1, queue + 3, counter, number * 4, 4});
					auto const bytes = batch.bytes();
					auto	   error = EBUSY;
					while (error == EBUSY) {  // All have 64 together
						error = errorOf(content->write(0, bytes));
					}
					ASSERT_EQ(0, error) << number;
				}
			});
		}
	}
	threads.clear();
	for (auto queue = 0; queue < Queues; ++queue) {
		ASSERT_EQ(0, sync(files[static_cast<size_t>(queue)]));
		auto expected = std::vector<float>(Each + 1);
		std::iota(expected.begin(), expected.end(), 0.0F);
		EXPECT_EQ(expected, load<float>(*context, queue + 3, Each + 1)) << queue;
	}
	EXPECT_TRUE(ask(*context->ctl, "free 1").starts_with("ok"));
	EXPECT_EQ("buffers: 4", lineOf("ctx/1", "buffers")) << "No batch keeps it";
}


/////////////////////////////////////////////////////////////
/// Changes and numbers
/////////////////////////////////////////////////////////////

namespace {

/// Learns what the VFS says of files that are watched.
class TestNews : public TestSubmit {
protected:
	void SetUp() override {
		TestSubmit::SetUp();
		beginHonest();
		mount();
		context = openQueue();
		ASSERT_TRUE(context);
		observer = vfs->addObserver([this](kasofs::Change const& change) { changes.push_back(change); });
	}

	void TearDown() override {
		if (vfs) {
			vfs->removeObserver(observer);
		}
		context.reset();
		TestSubmit::TearDown();
	}

	gpud::Result<kasofs::Vfs::Watch> watch(std::string const& path) {
		auto const node = find(path);
		return node ? vfs->watch((*node).id) : gpud::Result<kasofs::Vfs::Watch>{Error{node.getError()}};
	}

	/// Whether the descriptor says that there is something, within this time. Then it is taken.
	bool takeNews(int descriptor, std::chrono::milliseconds limit = 3s) {
		auto	   item	   = pollfd{.fd = descriptor, .events = POLLIN, .revents = 0};
		auto const isReady = ::poll(&item, 1, static_cast<int>(limit.count())) == 1;
		vfs->takeChanges();
		return isReady;
	}

	std::unique_ptr<Opened>				context;
	std::vector<kasofs::Change>			changes;
	decltype(vfs->addObserver(nullptr)) observer{};
};

}  // anonymous namespace


TEST_F(TestNews, tellsOfFences) {
	auto watched = watch(Queue0 + "fence");
	ASSERT_TRUE(watched) << errorOf(watched);
	auto const descriptor = (*watched).descriptor();
	ASSERT_LE(0, descriptor);
	EXPECT_FALSE(takeNews(descriptor, 20ms)) << "Nothing has happened";
	EXPECT_TRUE(changes.empty());

	EXPECT_EQ(0, submit(context->submit, makeBatch(1, "sleep_ms", {command::SetScalar{0, asBytes(1)}})));
	EXPECT_EQ(0, submit(context->submit, makeBatch(2, "sleep_ms", {command::SetScalar{0, asBytes(1)}})));
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_TRUE(takeNews(descriptor));
	ASSERT_EQ(1U, changes.size()) << "Once, as nobody has asked in between";
	EXPECT_EQ(kasofs::ChangeKind::Content, changes[0].kind);
	EXPECT_EQ((*find(Queue0 + "fence")).id, changes[0].node);
	EXPECT_FALSE(takeNews(descriptor, 20ms));

	// One that fails is done too, and so is a queue that ends
	EXPECT_EQ(0, submit(context->submit, makeBatch(3, "fail")));
	EXPECT_TRUE(takeNews(descriptor));
	EXPECT_EQ(2U, changes.size());
	EXPECT_EQ("ok\n", ask(*context->ctl, "destroy"));
	EXPECT_TRUE(takeNews(descriptor));
	EXPECT_EQ(3U, changes.size());
}


TEST_F(TestNews, tellsNothingThatNobodyWatches) {
	for (auto const* const name : {"ctl", "submit", "events"}) {
		EXPECT_EQ(EOPNOTSUPP, errorOf(watch(Queue0 + name))) << name;
	}
	EXPECT_EQ(EOPNOTSUPP, errorOf(watch("stats")));
	EXPECT_EQ("ok 1\n", ask(*context->ctl, "queue"));
	EXPECT_EQ("ok 2\n", ask(*context->ctl, "queue"));

	auto first	= watch(Queue0 + "fence");
	auto again	= watch(Queue0 + "fence");
	auto second = watch("ctx/1/queue/1/fence");
	auto third	= watch("ctx/1/queue/2/fence");
	ASSERT_TRUE(first && again && second && third);
	auto const descriptor = (*first).descriptor();
	{ auto const gone = first.moveResult(); }
	EXPECT_EQ(0, submit(context->submit, makeBatch(1, "sleep_ms", {command::SetScalar{0, asBytes(0)}})));
	EXPECT_TRUE(takeNews(descriptor));
	EXPECT_EQ(1U, changes.size()) << "Somebody else still watches it";
	{ auto const gone = again.moveResult(); }
	EXPECT_EQ(0, submit(context->submit, makeBatch(2, "sleep_ms", {command::SetScalar{0, asBytes(0)}})));
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_FALSE(takeNews(descriptor, 20ms));
	EXPECT_EQ(1U, changes.size());

	EXPECT_EQ("ok\n", ask(*context->ctl, "free-queue 2"));
	EXPECT_TRUE(takeNews(descriptor)) << "It is gone";
	EXPECT_EQ(2U, changes.size());
}


/// Whoever takes the news and then looks must not miss a batch.
TEST_F(TestNews, missesNoFence) {
	auto watched = watch(Queue0 + "fence");
	ASSERT_TRUE(watched);
	auto fence = open(Queue0 + "fence");
	ASSERT_TRUE(fence);
	for (auto number = 1; number <= 3000; ++number) {
		ASSERT_EQ(0, submit(context->submit, makeBatch(number, "sleep_ms", {command::SetScalar{0, asBytes(0)}})));
		auto const wanted = std::to_string(number) + "\n";
		while (readAll(*fence).first != wanted) {
			ASSERT_TRUE(takeNews((*watched).descriptor())) << number;
		}
	}
}


TEST_F(TestSubmit, countsWhatIsDone) {
	beginHonest({.command = 300ms});
	mount({.vramLimit = 1000});
	auto const empty = std::string{"active-contexts: 0\n"
								   "vram-allocated-bytes: 0\n"
								   "vram-limit-bytes: 1000\n"
								   "buffers-live: 0\n"
								   "programs-live: 0\n"
								   "queues-live: 0\n"};
	EXPECT_EQ(empty + "dispatches-total: 0\n"
					  "bytes-htod-total: 0\n"
					  "bytes-dtoh-total: 0\n"
					  "timeouts-total: 0\n"
					  "contexts-lost-total: 0\n"
					  "workers-stuck: 0\n",
			  textOf("stats"));

	auto context = openQueue();
	ASSERT_TRUE(context);
	EXPECT_EQ("ok 1\n", ask(*context->ctl, "alloc 100"));
	EXPECT_EQ("ok 2\n", ask(*context->ctl, "alloc 200"));
	EXPECT_EQ("ok 1\n", ask(*context->ctl, "prog"));
	EXPECT_EQ("ok 1\n", ask(*context->ctl, "queue"));
	EXPECT_EQ(0, store<uint32>(*context, 1, {1, 2, 3}));
	load<uint32>(*context, 2, 10);
	auto batch = makeBatch(1, "sleep_ms", {command::SetScalar{0, asBytes(0)}});
	batch.add(command::Dispatch{1, false, {}, {1, 0, 0}, {}}).add(command::Write{1, 0, asBytes(7)});
	EXPECT_EQ(0, submit(context->submit, batch));
	EXPECT_EQ("ok 2\n", ask(*context->queue, "dispatch 0 sleep_ms 1 --args u32:0\n"));
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_EQ("active-contexts: 1\n"
			  "vram-allocated-bytes: 300\n"
			  "vram-limit-bytes: 1000\n"
			  "buffers-live: 2\n"
			  "programs-live: 1\n"
			  "queues-live: 2\n"
			  "dispatches-total: 3\n"
			  "bytes-htod-total: 16\n"
			  "bytes-dtoh-total: 40\n"
			  "timeouts-total: 0\n"
			  "contexts-lost-total: 0\n"
			  "workers-stuck: 0\n",
			  textOf("stats"));

	auto other = openQueue();
	ASSERT_TRUE(other);
	EXPECT_EQ("ok 3\n", ask(*context->queue, "dispatch 0 hang 1\n"));
	EXPECT_EQ("ok 1\n", ask(*other->queue, "dispatch 0 crash 1\n"));
	EXPECT_EQ(EIO, sync(context->submit));
	EXPECT_EQ(EIO, sync(other->submit));
	auto const isOver = [&]() {
		return textOf("stats") == empty + "dispatches-total: 5\n"
										  "bytes-htod-total: 16\n"
										  "bytes-dtoh-total: 40\n"
										  "timeouts-total: 1\n"
										  "contexts-lost-total: 2\n"
										  "workers-stuck: 0\n";
	};
	EXPECT_TRUE(becomesTrue(isOver)) << textOf("stats");
	context.reset();
	other.reset();
	EXPECT_TRUE(isOver()) << "To close them is no loss";
}


TEST_F(TestSubmit, limitsTheMemoryOfAContext) {
	beginHonest();
	mount({.vramLimit = 1000, .vramPerContext = 600});
	EXPECT_NE(std::string::npos, textOf("info").find("vram-limit-bytes: 1000\nvram-per-context-bytes: 600\n"
													 "max-alloc-bytes: 600\n"));
	auto first	= openQueue();
	auto second = openQueue();
	ASSERT_TRUE(first && second);
	EXPECT_EQ("error ENOMEM vram-per-context-mib\n", ask(*first->ctl, "alloc 601"));
	EXPECT_EQ("ok 1\n", ask(*first->ctl, "alloc 400"));
	EXPECT_EQ("error ENOMEM vram-per-context-mib\n", ask(*first->ctl, "alloc 201"));
	EXPECT_EQ("ok 2\n", ask(*first->ctl, "alloc 200"));
	EXPECT_EQ("error ENOMEM vram-mib\n", ask(*second->ctl, "alloc 401")) << "This is left for all";
	EXPECT_EQ("ok\n", ask(*first->ctl, "free 1"));
	EXPECT_EQ("ok 1\n", ask(*second->ctl, "alloc 600"));
	EXPECT_EQ("ok 3\n", ask(*first->ctl, "alloc 200"));
}
