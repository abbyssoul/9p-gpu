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
 * 9p-gpud unit tests: the queue as files, with real processes
 *	@file		test/test_queue.cpp
 ******************************************************************************/
#include "context.hpp"
#include "contextWaits.hpp"
#include "gpuFsFixture.hpp"

#include <bit>
#include <random>
#include <set>
#include <tuple>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;

using Names = std::vector<std::string>;


namespace {

class TestQueue : public TestCommands {
protected:
	/// A context that is ready, with both files for commands, and "submit".
	struct Opened {
		std::unique_ptr<Cloned> context;
		std::unique_ptr<Ctl>	ctl;
		std::unique_ptr<Ctl>	queue;
		File					submit;
	};

	std::unique_ptr<Opened> openQueue() {
		auto context = clone();
		if (!context) {
			return {};
		}
		auto const path	  = context->path;
		auto	   submit = open(path + "/queue/0/submit", WriteOnly);
		auto	   ctl	  = openCtl(path);
		auto	   queue  = openCtl(path + "/queue/0");
		if (!submit || !ctl || !queue) {
			return {};
		}
		return std::make_unique<Opened>(Opened{mv(context), mv(ctl), mv(queue), submit.moveResult()});
	}

	/// A request that waits, as the server does it.
	struct Waiting {
		std::unique_ptr<kasofs::FileWait> wait;
		std::unique_ptr<Listener>		  listener = std::make_unique<Listener>();

		bool isOver() const { return listener->calls > 0; }
	};

	static Waiting prepare(File& file) {
		auto wait = file.wait(kasofs::WaitKind::Sync);
		EXPECT_TRUE(wait && *wait) << errorOf(wait);
		return {.wait = wait ? wait.moveResult() : nullptr};
	}

	static Waiting beginSync(File& file) {
		auto waiting = prepare(file);
		if (waiting.wait) {
			waiting.wait->start(*waiting.listener);
		}
		return waiting;
	}

	/// @return What the request gets, or -1 if it waits for too long.
	int finish(File const& file, Waiting& waiting, std::chrono::milliseconds limit = 5s) {
		auto const end = Clock::now() + limit;
		while (!waiting.isOver()) {
			auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now());
			if (left <= 0ms || !takeReady(file, left)) {
				return -1;
			}
		}
		EXPECT_EQ(1, waiting.listener->calls);
		return errorOf(waiting.wait->take());
	}

	int sync(File& file) {
		auto waiting = beginSync(file);
		return waiting.wait ? finish(file, waiting) : -2;
	}

	/// The same as sync, for a file that says so before it waits.
	static int errorOfWait(File& file) { return errorOf(file.wait(kasofs::WaitKind::Sync)); }

	template <typename T>
	int store(Opened const& context, int buffer, std::vector<T> const& values) {
		auto file = open(context.context->path + "/mem/" + std::to_string(buffer), ReadWrite);
		return file ? errorOf((*(*file).share(WriteOnly))->write(0, wrapMemory(values.data(), values.size() * 4)))
					: errorOf(file);
	}

	template <typename T>
	std::vector<T> load(Opened const& context, int buffer, size_t count) {
		auto values = std::vector<T>(count);
		auto file	= open(context.context->path + "/mem/" + std::to_string(buffer), ReadWrite);
		auto read	= (*(*file).share(ReadOnly))->read(0, wrapMemory(values.data(), count * 4));
		EXPECT_TRUE(read && *read == count * 4);
		return values;
	}
};

constexpr auto Broken = "error ECANCELED the queue is broken, and needs a reset\n";

}  // anonymous namespace


TEST_F(TestQueue, hasItsFiles) {
	beginHonest();
	mount();
	auto const context = clone();
	ASSERT_TRUE(context);
	EXPECT_EQ((Names{"ctl", "status", "mem", "prog", "queue"}), list("ctx/1"));
	EXPECT_EQ(Names{"0"}, list("ctx/1/queue"));
	EXPECT_EQ(Names{"0"}, listOneByOne("ctx/1/queue"));
	EXPECT_EQ((Names{"ctl", "submit"}), list("ctx/1/queue/0"));
	EXPECT_EQ((Names{"ctl", "submit"}), listOneByOne("ctx/1/queue/0"));

	auto ids = std::set<uint64>{(*find("ctx/1/ctl")).attributes.fileId};
	for (auto const& [name, kind, mode] : {std::tuple{"queue", kasofs::NodeKind::Directory, 0555U},
										   std::tuple{"queue/0", kasofs::NodeKind::Directory, 0555U},
										   std::tuple{"queue/0/ctl", kasofs::NodeKind::File, 0666U},
										   std::tuple{"queue/0/submit", kasofs::NodeKind::File, 0222U}}) {
		SCOPED_TRACE(name);
		auto const node = find(std::string{"ctx/1/"} + name);
		ASSERT_TRUE(node);
		auto const& attributes = (*node).attributes;
		EXPECT_EQ(kind, attributes.kind);
		EXPECT_EQ(mode, attributes.permissions.value);
		EXPECT_EQ(Me, attributes.owner);
		EXPECT_EQ(1U, attributes.nLinks);
		EXPECT_EQ(0U, attributes.dataSize);
		ids.insert(attributes.fileId);
		if (kind == kasofs::NodeKind::Directory) {
			EXPECT_TRUE(open(std::string{"ctx/1/"} + name));
		}
	}
	EXPECT_EQ(5U, ids.size());
	for (auto const* const name :
		 {"queue/1", "queue/00", "queue/-0", "queue/", "queue/x", "queue/0/fence", "queue/0/ctl/x"}) {
		EXPECT_NE(0, errorOf(find(std::string{"ctx/1/"} + name))) << name;
	}
	EXPECT_EQ(EPERM, errorOf(open("ctx/1/queue/0/submit", ReadOnly)));
	EXPECT_EQ("queues: 1", lineOf("ctx/1", "queues"));
}


TEST_F(TestQueue, runsKernels) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	auto const dispatch = [&](std::string const& text) { return ask(*context->queue, "dispatch 0 " + text + "\n"); };
	for (auto i = 1; i <= 3; ++i) {
		ASSERT_EQ("ok " + std::to_string(i) + "\n", ask(*context->ctl, "alloc 16"));
	}
	ASSERT_EQ(0, store<float>(*context, 1, {1, 2, 3, 4}));
	ASSERT_EQ(0, store<float>(*context, 2, {10, 20, 30, 40}));

	EXPECT_EQ("ok 1\n", dispatch("vec_add 4 --args buf:1 buf:2 buf:3"));
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_EQ((std::vector<float>{11, 22, 33, 44}), load<float>(*context, 3, 4));

	EXPECT_EQ("ok 2\n", dispatch("saxpy 2 --offset 1 --args f32:0.5 buf:1 buf:3"));
	EXPECT_EQ(0, sync(context->queue->file)) << "That of ctl waits as well";
	EXPECT_EQ((std::vector<float>{11, 23, 34.5F, 44}), load<float>(*context, 3, 4));

	EXPECT_EQ("ok 3\n", dispatch("fill 3 --local 3 --args buf:1 u32:4000000000"));
	EXPECT_EQ("ok 4\n", dispatch("copy 2 --offset 2 --args buf:1 buf:2"));
	EXPECT_EQ(0, sync(context->submit));
	auto const fourth = std::bit_cast<uint32>(4.0F);
	EXPECT_EQ((std::vector<uint32>{4000000000, 4000000000, 4000000000, fourth}), load<uint32>(*context, 1, 4));
	EXPECT_EQ((std::vector<uint32>{std::bit_cast<uint32>(10.0F), std::bit_cast<uint32>(20.0F), 4000000000, fourth}),
			  load<uint32>(*context, 2, 4));
	EXPECT_EQ("last-error: none", lineOf("ctx/1", "last-error"));
}


/// The mock refuses what a GPU would do wrong.
TEST_F(TestQueue, tellsTheWorkerHowBuffersAreUsed) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 16 ro"));
	ASSERT_EQ("ok 2\n", ask(*context->ctl, "alloc 16 wo"));
	ASSERT_EQ("ok 3\n", ask(*context->ctl, "alloc 16 rw"));
	auto const copies = [&](int from, int to) {
		return ask(*context->queue,
				   "dispatch 0 copy 4 --args buf:" + std::to_string(from) + " buf:" + std::to_string(to) + "\n")
			.starts_with("ok");
	};
	EXPECT_TRUE(copies(1, 2));
	EXPECT_TRUE(copies(1, 3));
	EXPECT_TRUE(copies(3, 2));
	EXPECT_TRUE(copies(3, 3));
	EXPECT_FALSE(copies(2, 3)) << "It is for writing only";
	EXPECT_FALSE(copies(3, 1)) << "It is for reading only";
	EXPECT_EQ(0, store<uint32>(*context, 1, {1, 2, 3, 4})) << "That is for kernels, and not for clients";
	EXPECT_EQ(4U, load<uint32>(*context, 2, 4).size());
}


TEST_F(TestQueue, tellsWhatFailed) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 16"));
	for (auto const& [command, error] : {
			 std::pair{"dispatch 0 nothing 1\n", "ENOENT there is no such kernel"},
			 std::pair{"dispatch 1 fill 1 --args buf:1 u32:1\n", "ENOENT there is no such program"},
			 std::pair{"dispatch 0 fill 1 --args buf:2 u32:1\n", "ENOENT there is no such buffer"},
			 std::pair{"dispatch 0 fill 5 --args buf:1 u32:1\n",
					   "EINVAL the kernel does not take these sizes or arguments"},
			 std::pair{"dispatch 0 fill 1 1 --args buf:1 u32:1\n",
					   "EINVAL the kernel does not take these sizes or arguments"},
			 std::pair{"dispatch 0 fill 1 --args buf:1 u32:1",
					   "EINVAL dispatch has to end with a newline, as it could be cut off"},
			 std::pair{"alloc 1\n", "EINVAL there is no such command"},
			 std::pair{"cancel\n", "EOPNOTSUPP cancel is not supported yet"},
		 }) {
		EXPECT_EQ(std::string{"error "} + error + "\n", ask(*context->queue, command));
		EXPECT_EQ(std::string{"last-error: "} + error, lineOf("ctx/1", "last-error"));
		EXPECT_EQ(0, sync(context->submit)) << "Who reads replies knows it already";
	}
	EXPECT_EQ("error EINVAL the command is too long\n", ask(*context->queue, std::string(1 << 20, 'a')));
	EXPECT_EQ("ok 1\n", ask(*context->queue, "dispatch 0 fill 1 --args buf:1 u32:1\n")) << "None of them got a number";

	EXPECT_EQ(EOPNOTSUPP, errorOf(context->submit.write(wrapMemory("x", 1))));
	EXPECT_FALSE(*context->submit.share(WriteOnly));
	EXPECT_EQ(0, sync(context->submit)) << "That does not break it";
	for (auto const* const name : {"ctl", "submit"}) {
		EXPECT_TRUE(open(std::string{"ctx/1/queue/0/"} + name, WriteOnly, true)) << "As > does";
	}
}


/// With '>', a program can not read what went wrong, and may not have noticed.
TEST_F(TestQueue, breaksIfNobodyReadsReplies) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 16"));
	auto const good	  = "dispatch 0 fill 4 --args buf:1 u32:7\n";
	auto const silent = openCtl("ctx/1/queue/0", WriteOnly);
	ASSERT_TRUE(silent);
	EXPECT_EQ(0, send(silent->content, good));
	EXPECT_EQ(0, sync(context->submit));

	auto const ways = {std::pair{"dispatch 0 nothing 1\n", ENOENT}, std::pair{"dispach 0 a 1\n", EINVAL},
					   std::pair{"dispatch 0 fill 4", EINVAL}};
	for (auto const& [command, error] : ways) {
		SCOPED_TRACE(command);
		EXPECT_EQ(error, send(silent->content, command));
		auto const why = lineOf("ctx/1", "last-error");
		EXPECT_EQ(ECANCELED, send(silent->content, good));
		EXPECT_EQ(ECANCELED, send(silent->content, "dispatch 0 nothing 1\n"));
		EXPECT_EQ(Broken, ask(*context->queue, good)) << "For all who use it";
		EXPECT_EQ(Broken, ask(*context->queue, "nonsense\n"));
		EXPECT_EQ(why, lineOf("ctx/1", "last-error")) << "It is the reason of all the others";
		EXPECT_EQ(error, sync(context->submit)) << "The first error";
		EXPECT_EQ(error, sync(silent->file)) << "Each time";
		EXPECT_TRUE(ask(*context->ctl, "alloc 16").starts_with("ok")) << "It is only the queue";
		EXPECT_EQ("ok 2\n", ask(*context->queue, "reset\n"));
		EXPECT_EQ(0, sync(context->submit));
	}
	EXPECT_EQ(EINVAL, send(silent->content, "dispach 0 a 1\n"));
	EXPECT_EQ(0, send(silent->content, "reset")) << "It works in the same way without a reply";
	EXPECT_EQ("ok 2\n", ask(*context->queue, "reset\n")) << "And again, for nothing";
	EXPECT_EQ("ok 2\n", ask(*context->queue, good));
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_EQ((std::vector<uint32>{7, 7, 7, 7}), load<uint32>(*context, 1, 4));
}


TEST_F(TestQueue, waitsForWhatWasAcceptedBefore) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	auto const sleep = "dispatch 0 sleep_ms 1 --args u32:300\n";
	EXPECT_EQ(0, sync(context->submit)) << "There is nothing to wait for";

	auto early = prepare(context->submit);  // The server starts it when what came before is done
	auto began = Clock::now();
	ASSERT_EQ("ok 1\n", ask(*context->queue, sleep));
	early.wait->start(*early.listener);
	auto first = beginSync(context->queue->file);
	ASSERT_EQ("ok 2\n", ask(*context->queue, sleep));
	auto second = beginSync(context->submit);
	ASSERT_EQ("ok 3\n", ask(*context->queue, sleep));
	EXPECT_GT(200ms, Clock::now() - began) << "Nothing of this waits for a kernel";
	EXPECT_FALSE(takeReady(context->submit, 0ms));

	EXPECT_EQ(0, finish(context->submit, first));
	EXPECT_EQ(0, finish(context->submit, early));
	EXPECT_LE(300ms, Clock::now() - began);
	EXPECT_GT(550ms, Clock::now() - began);
	EXPECT_FALSE(second.isOver());
	EXPECT_EQ(0, finish(context->submit, second));
	EXPECT_LE(600ms, Clock::now() - began);
	EXPECT_GT(850ms, Clock::now() - began) << "It does not wait for later ones";
	EXPECT_EQ(0, sync(context->submit));
	EXPECT_LE(900ms, Clock::now() - began);
}


/// What is refused later does not change what a wait returns, and a wait is not shorter because the queue is broken.
TEST_F(TestQueue, hasItsResultFromTheStart) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	auto const silent = openCtl("ctx/1/queue/0", WriteOnly);
	ASSERT_TRUE(silent);
	auto const began = Clock::now();
	ASSERT_EQ("ok 1\n", ask(*context->queue, "dispatch 0 sleep_ms 1 --args u32:300\n"));
	auto good = beginSync(context->submit);
	EXPECT_EQ(ENOENT, send(silent->content, "dispatch 0 nothing 1\n"));
	auto bad = beginSync(context->submit);
	EXPECT_EQ("ok 2\n", ask(*context->queue, "reset\n"));
	auto later = beginSync(context->submit);
	EXPECT_FALSE(takeReady(context->submit, 0ms)) << "All wait, also the one that will fail";
	EXPECT_EQ(0, finish(context->submit, good));
	EXPECT_LE(300ms, Clock::now() - began);
	EXPECT_TRUE(bad.isOver() && later.isOver());
	EXPECT_EQ(ENOENT, finish(context->submit, bad)) << "It was broken when this began";
	EXPECT_EQ(0, finish(context->submit, later));
}


/// A wait that begins at the very moment when the command ends. How long that takes depends on the computer and the
/// build, so the kernel gets more work if it was too early, and less if it was too late.
TEST_F(TestQueue, missesNoEnd) {
	constexpr auto Rounds = 6000U;
	constexpr auto Most	  = 1024U * 1024;

	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc " + std::to_string(4 * Most)));
	auto hasWaited = 0U;
	auto work	   = 1000U;
	for (auto i = 1U; i <= Rounds; ++i) {
		ASSERT_EQ("ok " + std::to_string(i) + "\n",
				  ask(*context->queue,
					  "dispatch 0 fill " + std::to_string(work) + " --args buf:1 u32:" + std::to_string(i) + "\n"));
		auto	   waiting = beginSync(context->submit);
		auto const wasOver = takeReady(context->submit, 0ms);
		hasWaited += wasOver ? 0 : 1;
		work = wasOver ? std::min(work + work / 8 + 1, Most) : work - work / 8;
		ASSERT_EQ(0, finish(context->submit, waiting, 2s)) << i;
		if (i % 50 == 0) {
			ASSERT_EQ(std::vector<uint32>{i}, load<uint32>(*context, 1, 1));
		}
	}
	EXPECT_LT(Rounds / 5, hasWaited) << "This did not test both";
	EXPECT_GT(Rounds - Rounds / 5, hasWaited) << "This did not test both";
}


TEST_F(TestQueue, endsWaitsWithTheContext) {
	beginHonest({.command = 1s});
	mount();
	for (auto const& [how, error, line] : {std::tuple{"destroy", ECANCELED, ""}, std::tuple{"close", ECANCELED, ""},
										   std::tuple{"kill", EIO, "lost-reason: worker-exit"},
										   std::tuple{"hang", EIO, "lost-reason: kernel-timeout"}}) {
		SCOPED_TRACE(how);
		auto const name	   = std::string{how};
		auto const context = openQueue();
		ASSERT_TRUE(context);
		auto const path	  = context->context->path;
		auto const silent = openCtl(path + "/queue/0", WriteOnly);
		ASSERT_TRUE(silent);
		ASSERT_EQ("ok 1\n", ask(*context->queue, "dispatch 0 sleep_ms 1 --args u32:200\n"));
		auto good = beginSync(context->submit);
		ASSERT_EQ("ok 2\n", ask(*context->queue, "dispatch 0 hang 1\n"));
		auto first = beginSync(context->submit);
		ASSERT_EQ("ok 3\n", ask(*context->queue, "dispatch 0 sleep_ms 1 --args u32:1\n"));
		auto second = beginSync(context->queue->file);
		auto given	= beginSync(context->submit);
		EXPECT_EQ(0, finish(context->submit, good));
		EXPECT_FALSE(first.isOver());
		given.wait.reset();  // By Tflush

		if (name == "destroy") {
			EXPECT_EQ("ok\n", ask(*context->ctl, "destroy\n"));
		} else if (name == "close") {  // No other file keeps it
			context->context.reset();
			context->ctl.reset();
			EXPECT_EQ(Names{}, list("ctx"));
		} else if (name == "kill") {  // A kernel that crashes could do it before the first wait has its result
			ASSERT_EQ(0, ::kill(processes.lastStarted, SIGKILL));
		}
		auto const ended = Clock::now();
		EXPECT_EQ(error, finish(context->submit, first));
		EXPECT_EQ(error, finish(context->submit, second));
		EXPECT_EQ(0, given.listener->calls);
		if (line[0] == '\0') {
			EXPECT_GT(200ms, Clock::now() - ended);
		} else {
			EXPECT_EQ(line, lineOf(path, "lost-reason"));
		}

		if (name == "close") {  // These have the last references
			for (auto* const wait : {&good, &first, &second}) {
				wait->wait.reset();
			}
			EXPECT_EQ(ECANCELED, errorOfWait(context->submit));
		} else {
			EXPECT_EQ(error, sync(context->submit));
		}
		for (auto const* const command : {"dispatch 0 sleep_ms 1 --args u32:1\n", "reset\n"}) {
			EXPECT_EQ(error, send(silent->content, command));
			EXPECT_TRUE(
				ask(*context->queue, command).starts_with(error == EIO ? "error EIO " : "error ECANCELED closed"));
		}
		EXPECT_EQ(line[0] == '\0', errorOf(open(path + "/queue/0/submit", WriteOnly)) == ENOENT);
	}
}


TEST_F(TestQueue, limitsTheirNumber) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	auto const silent = openCtl("ctx/1/queue/0", WriteOnly);
	ASSERT_TRUE(silent);
	auto waiting = std::vector<Waiting>{};
	for (auto i = 1; i <= 64; ++i) {
		ASSERT_EQ("ok " + std::to_string(i) + "\n",
				  ask(*context->queue,
					  i == 1 ? "dispatch 0 sleep_ms 1 --args u32:300\n" : "dispatch 0 sleep_ms 1 --args u32:0\n"));
		waiting.push_back(beginSync(context->submit));
	}
	auto const more = "dispatch 0 sleep_ms 1 --args u32:0\n";
	EXPECT_EQ("error EBUSY too many commands are not done yet\n", ask(*context->queue, more));
	for (auto& item : waiting) {
		EXPECT_EQ(0, finish(context->submit, item));
	}
	EXPECT_EQ("ok 65\n", ask(*context->queue, more)) << "It can try again";

	ASSERT_EQ(0, sync(context->submit));
	ASSERT_EQ(0, send(silent->content, "dispatch 0 sleep_ms 1 --args u32:300\n"));
	for (auto i = 0; i < 63; ++i) {
		ASSERT_EQ(0, send(silent->content, more));
	}
	EXPECT_EQ(EBUSY, send(silent->content, more));
	EXPECT_EQ(EBUSY, sync(context->submit)) << "One of them is missing";
}


/// Its results are gone, also if all was done before.
TEST_F(TestQueue, failsIfTheContextHasEnded) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->queue, "dispatch 0 sleep_ms 1 --args u32:0\n"));
	ASSERT_EQ(0, sync(context->submit));
	auto over = beginSync(context->submit);
	ASSERT_EQ("ok\n", ask(*context->ctl, "destroy\n"));
	EXPECT_EQ(ECANCELED, finish(context->submit, over));
	EXPECT_EQ(ECANCELED, sync(context->submit));
}


/// The waits alone, as if a worker said all this. That could not be made to come between two requests.
TEST_F(TestQueue, keepsTheFirstError) {
	beginHonest();
	auto const ready  = *ReadyWaits::make();
	auto const leases = std::make_shared<ShareQuota>(1, 0);
	auto	   made	  = gpud::Context::make(*supervisor, {.id = 1, .backend = "mock"}, ready,
											ShareQuota::takePlace(quota).move(), ShareQuota::takePlace(leases).move());
	ASSERT_TRUE(made);
	auto  context = made.moveResult();
	auto& gpu	  = context->gpu();
	ASSERT_TRUE(becomesTrue([&]() { return gpu.state() == ContextState::Active; }));
	for (auto i = 0; i < 3; ++i) {  // They do not end by themselves
		ASSERT_TRUE(gpu.run(makeRun("hang"), 0));
	}

	auto const begin = [&]() {
		auto waiting = Waiting{.wait = std::make_unique<CommandWait>(context)};
		waiting.wait->start(*waiting.listener);
		return waiting;
	};
	auto const finishCommand = [&](uint64 number, int32 status) {
		context->waits().onFinished(gpu, CommandResult{.number = number, .status = status});
		ready->take();
	};
	auto third = begin();
	finishCommand(1, 0);
	EXPECT_FALSE(third.isOver());
	finishCommand(2, ENOMEM);
	EXPECT_FALSE(third.isOver());
	EXPECT_TRUE(context->waits().isQueueBroken());
	context->waits().breakQueue(EINVAL);
	auto alsoThird = begin();
	context->waits().resetQueue();
	auto afterReset = begin();
	finishCommand(3, EIO);
	EXPECT_TRUE(third.isOver() && alsoThird.isOver() && afterReset.isOver());
	EXPECT_EQ(ENOMEM, errorOf(third.wait->take())) << "The first one of its commands";
	EXPECT_EQ(ENOMEM, errorOf(alsoThird.wait->take())) << "The first one of the queue";
	EXPECT_EQ(EIO, errorOf(afterReset.wait->take()));

	context->waits().resetQueue();
	context->waits().breakQueue(ENOENT);
	context->waits().breakQueue(EINVAL);
	auto refused = begin();
	ready->take();
	EXPECT_EQ(ENOENT, errorOf(refused.wait->take()));

	context->waits().resetQueue();
	finishCommand(3, ENOMEM);
	finishCommand(3, EIO);
	auto failed = begin();
	ready->take();
	EXPECT_EQ(ENOMEM, errorOf(failed.wait->take())) << "Also if two commands have failed";
}


/// A request can be given up at any moment, also while the supervisor looks at it. Without UBSan, this only notices if
/// that ends the process.
TEST_F(TestQueue, givesUpWhileACommandFails) {
	beginHonest();
	auto const ready  = *ReadyWaits::make();
	auto const leases = std::make_shared<ShareQuota>(1, 0);
	auto	   made	  = gpud::Context::make(*supervisor, {.id = 1, .backend = "mock"}, ready,
											ShareQuota::takePlace(quota).move(), ShareQuota::takePlace(leases).move());
	ASSERT_TRUE(made);
	auto  context = made.moveResult();
	auto& gpu	  = context->gpu();
	ASSERT_TRUE(becomesTrue([&]() { return gpu.state() == ContextState::Active; }));
	for (auto i = 0; i < 2; ++i) {
		ASSERT_TRUE(gpu.run(makeRun("hang"), 0));
	}

	auto isOver	  = std::atomic<bool>{false};
	auto failures = std::atomic<unsigned>{0};
	auto failing  = std::thread{[&]() noexcept {
		while (!isOver) {
			context->waits().onFinished(gpu, CommandResult{.number = 1, .status = EIO});
			++failures;
		}
	}};
	auto listener = Waiting{};
	for (auto i = 0U; i < 50'000 || failures < 50'000; ++i) {
		auto wait = CommandWait{context};
		wait.start(*listener.listener);
	}
	isOver = true;
	failing.join();
	EXPECT_EQ(0, listener.listener->calls);
}


/// A worker says that a command has failed, but the context goes on.
TEST_F(TestQueue, breaksIfACommandFails) {
	begin(LYING_WORKER);
	mount({.backend = "finishes-failure"});
	auto const context = openQueue();
	ASSERT_TRUE(context);
	for (auto round = 0; round < 3; ++round) {
		auto const number = std::to_string(round + 1);
		ASSERT_EQ("ok " + number + "\n", ask(*context->queue, "dispatch 0 any 1\n"));
		EXPECT_EQ(EIO, sync(context->submit));
		EXPECT_EQ(EIO, sync(context->submit));
		EXPECT_EQ(Broken, ask(*context->queue, "dispatch 0 any 1\n"));
		EXPECT_EQ("state: active", lineOf("ctx/1", "state"));
		EXPECT_EQ("ok " + std::to_string(round + 2) + "\n", ask(*context->queue, "reset\n"));
		EXPECT_EQ(0, sync(context->submit));
	}
}


/// Only files of the queue wait for commands.
TEST_F(TestQueue, leavesOtherFilesAlone) {
	beginHonest();
	mount();
	auto const context = openQueue();
	ASSERT_TRUE(context);
	ASSERT_EQ("ok 1\n", ask(*context->ctl, "alloc 16"));
	ASSERT_EQ("ok 1\n", ask(*context->queue, "dispatch 0 sleep_ms 1 --args u32:100\n"));
	auto mem = open("ctx/1/mem/1", ReadWrite);
	ASSERT_TRUE(mem);
	for (auto* const file : {&context->ctl->file, &context->context->file, &*mem}) {
		auto const wait = file->wait(kasofs::WaitKind::Sync);
		ASSERT_TRUE(wait);
		EXPECT_FALSE(*wait);
	}
	auto const reply = context->queue->file.wait(kasofs::WaitKind::Data);
	ASSERT_TRUE(reply);
	EXPECT_FALSE(*reply) << "Replies are there at once";
	EXPECT_EQ(0, sync(context->submit));
}


/// Threads dispatch, others break and reset, and the server waits, until the context ends at some moment.
TEST_F(TestQueue, endsAtAnyMoment) {
	beginHonest();
	mount();
	auto random	  = std::minstd_rand{1};
	auto accepted = std::atomic<int>{0};
	auto waits	  = 0;
	for (auto i = 0; i < 150 || (accepted <= 100 && i < 1500); ++i) {  // Until it has tested enough
		auto context = std::unique_ptr<Opened>{};
		ASSERT_TRUE(becomesTrue([&]() {
			context = openQueue();
			return context != nullptr;
		}));
		auto silent = openCtl(context->context->path + "/queue/0", WriteOnly);
		ASSERT_TRUE(silent);
		auto	   threads = runMany(3, [&, content = silent->content](int t) {
			while (true) {
				auto const error = send(content, t == 0 ? "reset\n" : "dispatch 0 sleep_ms 1 --args u32:0\n");
				if (error == ECANCELED && errorOf(content->write(0, wrapMemory("reset", 5))) == ECANCELED) {
					return;  // It is not only broken
				}
				EXPECT_TRUE(error == 0 || error == EBUSY || error == ECANCELED) << error;
				accepted += error == 0 && t != 0;
			}
		});
		auto const end	   = Clock::now() + std::chrono::microseconds{random() / 7 % 1500};
		auto	   waiting = std::vector<Waiting>{};
		while (Clock::now() < end) {
			waiting.push_back(beginSync(context->submit));
			takeReady(context->submit, 0ms);
			std::this_thread::sleep_for(20us);
		}
		if (i % 2 == 0) {
			EXPECT_EQ("ok\n", ask(*context->ctl, "destroy\n"));
		} else {
			context->context.reset();
			context->ctl.reset();
		}
		for (auto& item : waiting) {
			auto const error = finish(context->submit, item);
			ASSERT_TRUE(error == 0 || error == EBUSY || error == ECANCELED) << error;
			++waits;
		}
		threads.clear();
	}
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_TRUE(isEmpty());
	EXPECT_LT(100, accepted);
	EXPECT_LT(100, waits);
}
