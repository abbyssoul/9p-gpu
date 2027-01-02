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
 * 9p-gpud unit tests: the tree of a share, with real processes
 *	@file		test/test_gpuFs.cpp
 ******************************************************************************/
#include "context.hpp"
#include "gpuFsFixture.hpp"

#include <iostream>
#include <map>
#include <set>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;

using Names = std::vector<std::string>;
using Read	= std::pair<std::string, int>;


namespace {

class TestGpuFs : public TestShare {
protected:
	/// Each read goes on where the one before it ended.
	Names listOneByOne(std::string const& path) {
		auto names	= Names{};
		auto offset = uint64{0};
		auto more	= true;
		while (more && names.size() < 100) {
			more			= false;
			auto const read = vfs->readDirectory(Me, (*find(path)).id, offset,
												 [&](kasofs::Entry const& entry, kasofs::INode const&, uint64 next) {
													 names.emplace_back(entry.name.data(), entry.name.size());
													 offset = next;
													 more	= true;
													 return false;
												 });
			EXPECT_TRUE(read);
		}
		return names;
	}

	/// Any one of ours.
	static void killAWorker() {
		auto process = pid_t{0};
		for (auto const& thread : std::filesystem::directory_iterator{"/proc/self/task"}) {
			auto list = std::ifstream{thread.path() / "children"};
			if (list >> process) {
				break;
			}
		}
		ASSERT_LT(0, process);
		ASSERT_EQ(0, ::kill(process, SIGKILL));
	}
};

}  // anonymous namespace


TEST_F(TestGpuFs, hasTheFilesOfAShare) {
	beginHonest();
	mount({.vramLimit = 1000 * MiB, .maxContexts = 3});
	EXPECT_EQ((Names{"version", "info", "clone", "ctx"}), list(""));
	EXPECT_EQ((Names{"clone", "ctx"}), list("", 2));
	EXPECT_EQ((Names{"info"}), list("", 1, 1));
	EXPECT_EQ(Names{}, list("", 4));
	EXPECT_EQ(Names{}, list("", ~uint64{0}));
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_EQ("9p-gpu 1\n", textOf("version"));
	EXPECT_EQ("schema-version: 1\n"
			  "backend: mock\n"
			  "vram-total-bytes: 8589934592\n"
			  "vram-limit-bytes: 1048576000\n"
			  "max-alloc-bytes: 1048576000\n"
			  "max-contexts: 3\n",
			  textOf("info"));

	struct Expected {
		std::string		 path;
		kasofs::NodeKind kind;
		uint32			 permissions;
	};
	auto const context = clone();
	ASSERT_TRUE(context);
	EXPECT_EQ("ctx/1", context->path);
	EXPECT_EQ((Names{"ctl", "status"}), list("ctx/1"));
	EXPECT_EQ(Names{"1"}, list("ctx"));
	auto all = std::set<uint64>{};
	for (auto const& expected :
		 {Expected{"", kasofs::NodeKind::Directory, 0555}, Expected{"version", kasofs::NodeKind::File, 0444},
		  Expected{"info", kasofs::NodeKind::File, 0444}, Expected{"clone", kasofs::NodeKind::File, 0660},
		  Expected{"ctx", kasofs::NodeKind::Directory, 0550}, Expected{"ctx/1", kasofs::NodeKind::Directory, 0550},
		  Expected{"ctx/1/ctl", kasofs::NodeKind::File, 0660},
		  Expected{"ctx/1/status", kasofs::NodeKind::File, 0444}}) {
		SCOPED_TRACE(expected.path);
		auto const node = find(expected.path);
		ASSERT_TRUE(node);
		auto const& attributes = (*node).attributes;
		EXPECT_EQ(expected.kind, attributes.kind);
		EXPECT_EQ(expected.permissions, attributes.permissions.value);
		EXPECT_EQ(Me, attributes.owner);
		EXPECT_EQ(0U, attributes.dataSize) << "Their text is made when they are opened";
		EXPECT_EQ(1U, attributes.nLinks);
		EXPECT_LT(1'700'000'000U, attributes.mtime);
		EXPECT_NE(0U, attributes.fileId);
		all.insert(attributes.fileId);
	}
	EXPECT_EQ(8U, all.size());
}


TEST_F(TestGpuFs, hasNoOtherNames) {
	beginHonest();
	mount();
	auto const context = clone();
	ASSERT_TRUE(context);
	for (auto const* const path : {"stats", "Version", "version ", "ctx/0", "ctx/2", "ctx/01", "ctx/+1", "ctx/-1",
								   "ctx/1 ", "ctx/x", "ctx/ctl", "ctx/67108863", "ctx/67108864", "ctx/4294967297",
								   "ctx/99999999999999999999", "ctx/1/mem", "ctx/1/x", "ctx/1/clone"}) {
		EXPECT_EQ(ENOENT, errorOf(find(path))) << path;
	}
}


TEST_F(TestGpuFs, readsTextAtAnyOffset) {
	beginHonest();
	mount();
	auto file = open("version");
	ASSERT_TRUE(file);
	auto const at = [&](uint64 offset, size_t size) {
		auto	   text	 = std::string(size, '?');
		auto const count = (*file).readAtOnce(offset, wrapMemory(text.data(), text.size()));
		return count && *count ? text.substr(0, **count) : "error";
	};
	EXPECT_EQ("9p-gpu 1\n", at(0, 100));
	EXPECT_EQ("gpu", at(3, 3));
	EXPECT_EQ("\n", at(8, 100));
	EXPECT_EQ("", at(9, 100));
	EXPECT_EQ("", at(~uint64{0}, 100));
	EXPECT_EQ("", at(0, 0));

	auto text = std::string(4, '?');  // What the server does if it has no threads
	ASSERT_EQ(4U, *(*file).read(wrapMemory(text.data(), text.size())));
	EXPECT_EQ("9p-g", text);
}


TEST_F(TestGpuFs, opensCloneWithoutWaiting) {
	begin(LYING_WORKER);
	mount({.backend = "is-slow"});
	auto clone = open("clone", ReadWrite);
	ASSERT_TRUE(clone);
	EXPECT_EQ((Read{"", EAGAIN}), readAll(*clone)) << "It is not ready yet";
	EXPECT_NE(std::string::npos, textOf("ctx/1/status").find("state: starting\n"));

	EXPECT_EQ((Read{"1\n", 0}), readNumber(*clone));
	EXPECT_EQ((Read{"1\n", 0}), readAll(*clone, 1));
	EXPECT_EQ("context-id: 1\n"
			  "state: active\n"
			  "lost-reason: none\n"
			  "vram-allocated-bytes: 0\n"
			  "buffers: 0\n"
			  "last-error: none\n",
			  textOf("ctx/1/status"));
}


TEST_F(TestGpuFs, tellsOfAStartThatFails) {
	begin(LYING_WORKER, {.start = 200ms});
	mount({.backend = "says-nothing"});
	auto clone = open("clone");
	ASSERT_TRUE(clone);
	EXPECT_EQ((Read{"", EIO}), readNumber(*clone));
	EXPECT_EQ((Read{"", EIO}), readAll(*clone)) << "Each read tells that";
	auto const status = textOf("ctx/1/status");
	EXPECT_NE(std::string::npos, status.find("state: lost\nlost-reason: worker-timeout\n")) << status;

	{ auto const closed = clone.moveResult(); }
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_TRUE(isEmpty());
}


TEST_F(TestGpuFs, failsToOpenWithoutAProcess) {
	beginHonest();
	mount({.maxContexts = 1, .lastContext = 3});
	processes.failsToStart = true;
	EXPECT_EQ(EAGAIN, errorOf(open("clone")));
	EXPECT_TRUE(becomesTrue([&]() { return errorOf(open("clone")) == EAGAIN; })) << "The place was given back";
	processes.failsToStart = false;
	EXPECT_EQ(Names{}, list("ctx"));
	auto context = std::unique_ptr<Cloned>{};
	ASSERT_TRUE(becomesTrue([&]() {
		context = clone();
		return context != nullptr;
	}));
	EXPECT_EQ("ctx/3", context->path) << "Numbers are not used again";
}


TEST_F(TestGpuFs, refusesCloneAfterTheStop) {
	beginHonest();
	mount();
	supervisor->stop();
	EXPECT_EQ(ECANCELED, errorOf(open("clone")));
}


TEST_F(TestGpuFs, waitsForManyAtOnce) {
	begin(LYING_WORKER, {.start = 400ms});
	mount({.backend = "is-slow"});
	auto first	= open("clone");
	auto second = open("clone");
	ASSERT_TRUE(first && second);

	auto listeners = std::vector<Listener>(8);
	auto waits	   = std::vector<std::unique_ptr<kasofs::FileWait>>{};
	for (auto i = size_t{0}; i < 8; ++i) {
		auto wait = (i % 2 == 0 ? *first : *second).wait(kasofs::WaitKind::Data);
		ASSERT_TRUE(wait && *wait);
		waits.push_back(wait.moveResult());
		if (i != 7) {  // One never begins
			waits.back()->start(listeners[i]);
		}
	}
	waits[2].reset();  // Given up, as with Tflush
	vfs->takeReady();
	for (auto const& listener : listeners) {
		EXPECT_EQ(0, listener.calls);
	}

	auto const areDone = [&]() {
		vfs->takeReady();
		return std::ranges::count(listeners, 1, &Listener::calls) == 6;
	};
	EXPECT_TRUE(becomesTrue(areDone));
	std::this_thread::sleep_for(20ms);
	vfs->takeReady();
	for (auto i = size_t{0}; i < 8; ++i) {
		EXPECT_EQ(i == 2 || i == 7 ? 0 : 1, listeners[i].calls) << i;
	}
	EXPECT_EQ((Read{"1\n", 0}), readAll(*first));
	EXPECT_EQ((Read{"2\n", 0}), readAll(*second));
	EXPECT_EQ((Read{"2\n", 0}), readNumber(*second)) << "One that begins later is over at once";
}


/// A wait that is over, and is destroyed before its listener was called, or by another listener.
TEST_F(TestGpuFs, canGiveUpWaitsThatAreOver) {
	struct Destroyer final : public kasofs::FileWait::Listener {
		void onReady() noexcept override {
			++calls;
			waits.clear();
		}

		std::vector<std::unique_ptr<kasofs::FileWait>> waits;
		int											   calls{0};
	};
	beginHonest();
	mount();
	auto const context = clone();
	ASSERT_TRUE(context);
	auto destroyer = Destroyer{};
	auto listener  = Listener{};
	auto first	   = context->file.wait(kasofs::WaitKind::Data).moveResult();
	first->start(listener);
	for (auto i = 0; i < 3; ++i) {
		destroyer.waits.push_back(context->file.wait(kasofs::WaitKind::Data).moveResult());
	}
	for (auto const& wait : destroyer.waits) {
		wait->start(destroyer);
	}
	first.reset();
	EXPECT_TRUE(takeReady(context->file));
	EXPECT_EQ(0, listener.calls);
	EXPECT_EQ(1, destroyer.calls);
	EXPECT_FALSE(takeReady(context->file, 20ms)) << "Nothing is left";
}


/// The wait begins at the moment when the start is over, which is found by trying. If one was missed, this takes too
/// long.
TEST_F(TestGpuFs, missesNoWait) {
	beginHonest();
	mount();
	auto before = 0;
	auto after	= 0;
	auto pause	= std::chrono::duration<double>{500us};
	for (auto i = 1; i <= 200; ++i) {
		auto clone = open("clone");
		ASSERT_TRUE(clone);
		auto const until = Clock::now() + std::chrono::duration_cast<Clock::duration>(pause);
		while (Clock::now() < until) {}
		auto const isBefore = readAll(*clone).second == EAGAIN;
		++(isBefore ? before : after);
		pause *= isBefore ? 1.1 : 1 / 1.1;
		ASSERT_EQ((Read{std::to_string(i) + "\n", 0}), readNumber(*clone));
	}
	EXPECT_LT(20, before);
	EXPECT_LT(20, after) << before;
}


/// The same, with so many waits that some begin at the very moment: one try for each start nearly never does.
TEST_F(TestGpuFs, missesNoneOfManyWaits) {
	beginHonest();
	mount();
	for (auto i = 0; i < 100; ++i) {
		auto clone = open("clone");
		ASSERT_TRUE(clone);
		auto listener = Listener{};
		auto waits	  = std::vector<std::unique_ptr<kasofs::FileWait>>{};
		waits.reserve(1 << 17);
		auto isOver = false;
		while (!isOver && waits.size() < 1 << 17) {
			isOver = readAll(*clone).second != EAGAIN;
			for (auto n = 0; n < 50; ++n) {
				waits.push_back((*clone).wait(kasofs::WaitKind::Data).moveResult());
				waits.back()->start(listener);
			}
		}
		vfs->takeReady();
		ASSERT_TRUE(becomesTrue([&]() {
			vfs->takeReady();
			return listener.calls == static_cast<int>(waits.size());
		})) << listener.calls
			<< " of " << waits.size();
	}
}


TEST_F(TestGpuFs, keepsAContextAsLongAsItIsOpen) {
	beginHonest();
	mount();
	for (auto const order : {std::array{0, 1, 2}, std::array{0, 2, 1}, std::array{1, 0, 2}, std::array{1, 2, 0},
							 std::array{2, 0, 1}, std::array{2, 1, 0}}) {
		auto context = clone();
		ASSERT_TRUE(context);
		auto const path	  = context->path;
		auto	   files  = std::vector<std::unique_ptr<File>>(3);
		auto	   status = open(path + "/status");
		ASSERT_TRUE(status) << "This one does not keep it";
		files[1] = std::make_unique<File>(open(path + "/ctl", ReadWrite).moveResult());
		files[2] = std::make_unique<File>(open(path + "/ctl", WriteOnly).moveResult());
		files[0] = std::make_unique<File>(mv(context->file));
		for (auto const i : order) {
			EXPECT_TRUE(find(path));
			EXPECT_EQ(1U, (*(*status).stat()).nLinks);
			EXPECT_NE(std::string::npos, textOf(path + "/status").find("state: active\n"));
			files[static_cast<size_t>(i)].reset();
		}

		EXPECT_EQ(ENOENT, errorOf(find(path)));
		EXPECT_EQ(ENOENT, errorOf(find(path + "/status")));
		EXPECT_TRUE(isEmpty()) << "Its process does not wait for who reads the status";
		EXPECT_EQ(Names{}, list("ctx"));
		auto const gone = (*status).stat();
		ASSERT_TRUE(gone) << "The server asks that for a file that is still open";
		EXPECT_EQ(0U, (*gone).nLinks);
		EXPECT_FALSE(readAll(*status).first.empty()) << "It has its text from before";
	}
	EXPECT_TRUE(isEmpty());
}


/// Clients can keep a node, such as their current directory.
TEST_F(TestGpuFs, knowsThatOldNodesAreGone) {
	beginHonest();
	mount();
	auto context = clone();
	ASSERT_TRUE(context);
	auto const dir	= *find(context->path);
	auto const ctl	= *find(context->path + "/ctl");
	auto const hold = std::array{vfs->hold(dir.id), vfs->hold(ctl.id)};
	context.reset();
	EXPECT_FALSE(vfs->nodeById(dir.id));
	EXPECT_FALSE(vfs->nodeById(ctl.id));
	EXPECT_FALSE(vfs->lookup(dir.id, "ctl"));
	EXPECT_FALSE(vfs->open(Me, ctl.id, ReadWrite));

	auto const next = clone();
	ASSERT_TRUE(next);
	EXPECT_NE(dir.attributes.fileId, (*find(next->path)).attributes.fileId);
	EXPECT_FALSE(vfs->nodeById(dir.id));
}


TEST_F(TestGpuFs, limitsContexts) {
	beginHonest();
	mount({.maxContexts = 2, .lastContext = 6});
	auto first	= clone();
	auto second = clone();
	ASSERT_TRUE(first && second);
	EXPECT_EQ(ENOSPC, errorOf(open("clone")));

	// One that was lost has no process, but memory of this computer, as long as somebody has it open
	killAWorker();
	ASSERT_TRUE(becomesTrue([&]() {
		return textOf("ctx/1/status").find("lost") != std::string::npos ||
			   textOf("ctx/2/status").find("lost") != std::string::npos;
	}));
	std::this_thread::sleep_for(50ms);
	EXPECT_EQ(ENOSPC, errorOf(open("clone")));
	EXPECT_EQ((Names{"1", "2"}), list("ctx"));
	EXPECT_EQ((Read{"1\n", 0}), readAll(first->file)) << "Also if it was this one";

	first.reset();
	second.reset();
	EXPECT_TRUE(isEmpty());
	for (auto i = 3; i <= 6; ++i) {  // Places come back when processes are gone
		auto context = std::unique_ptr<Cloned>{};
		ASSERT_TRUE(becomesTrue([&]() {
			context = clone();
			return context != nullptr;
		}));
		EXPECT_EQ("ctx/" + std::to_string(i), context->path);
	}
	EXPECT_TRUE(isEmpty());
	EXPECT_EQ(ENOSPC, errorOf(open("clone"))) << "All numbers were used";
}


TEST_F(TestGpuFs, leavesNothingOfAClientThatIsGone) {
	beginHonest();
	mount({.maxContexts = 1});
	{
		auto const never = beginOpen("clone");  // Its task is destroyed before it has run
		EXPECT_EQ(ENOSPC, errorOf(open("clone")));
	}
	{
		auto opening = beginOpen("clone");
		opening.run();  // Nobody takes what came of it
		EXPECT_EQ(Names{}, list("ctx"));
	}
	EXPECT_TRUE(isEmpty());
	auto context = std::unique_ptr<Cloned>{};
	ASSERT_TRUE(becomesTrue([&]() {
		context = clone();
		return context != nullptr;
	}));

	context.reset();
	ASSERT_TRUE(isEmpty());
	auto late = std::unique_ptr<Opening>{};
	ASSERT_TRUE(becomesTrue([&]() {
		late = std::make_unique<Opening>(beginOpen("clone"));
		return !late->isDone();
	}));
	vfs.reset();  // A task can outlive the driver
	late->run();
	late.reset();
	EXPECT_TRUE(isEmpty());
}


TEST_F(TestGpuFs, listsWhileContextsComeAndGo) {
	beginHonest();
	mount();
	auto contexts = std::map<int, std::unique_ptr<Cloned>>{};
	for (auto i = 1; i <= 12; ++i) {
		contexts[i] = clone();
		ASSERT_TRUE(contexts[i]);
	}
	EXPECT_EQ((Names{"1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12"}), list("ctx"));
	EXPECT_EQ((Names{"1", "2", "3"}), list("ctx", 0, 3));
	contexts.erase(3);
	contexts.erase(4);
	contexts.erase(12);
	contexts[13] = clone();
	EXPECT_EQ((Names{"5", "6"}), list("ctx", 3, 2));
	EXPECT_EQ(list("ctx"), listOneByOne("ctx"));
	EXPECT_EQ(list(""), listOneByOne(""));
	EXPECT_EQ((Names{"ctl", "status"}), listOneByOne("ctx/1"));
	EXPECT_EQ((Names{"7", "8", "9", "10", "11", "13"}), list("ctx", 6));
	EXPECT_EQ(Names{}, list("ctx", 13));
	EXPECT_EQ(Names{}, list("ctx", ~uint64{0}));
}


TEST_F(TestGpuFs, closesWithoutWaiting) {
	beginHonest();
	mount({.maxContexts = 1});
	auto context = clone();
	ASSERT_TRUE(context);
	processes.areStuck = true;
	auto const began   = Clock::now();
	context.reset();
	EXPECT_GT(10ms, Clock::now() - began);
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_EQ(ENOSPC, errorOf(open("clone"))) << "Its process still has memory of the GPU";
	processes.areStuck = false;
	EXPECT_TRUE(isEmpty());
}


/// The server opens them too, and then lists them by their nodes.
TEST_F(TestGpuFs, opensDirectories) {
	beginHonest();
	mount();
	auto context = clone();
	ASSERT_TRUE(context);
	for (auto const* const path : {"", "ctx", "ctx/1"}) {
		auto directory = open(path);
		ASSERT_TRUE(directory) << path;
		EXPECT_EQ((std::pair<std::string, int>{"", EISDIR}), readAll(*directory)) << path;
		EXPECT_EQ(EPERM, errorOf(open(path, ReadWrite))) << path;
	}

	// It is no lease
	auto directory = open("ctx/1");
	ASSERT_TRUE(directory);
	context.reset();
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_TRUE(isEmpty());
}


TEST_F(TestGpuFs, refusesWhatThereIsNot) {
	beginHonest();
	mount();
	auto context = clone();
	ASSERT_TRUE(context);
	auto const root = *find("");
	auto const ctl	= *find("ctx/1/ctl");
	EXPECT_NE(0, errorOf(vfs->createFile(root.id, "x", Me, kasofs::FilePermissions{0600}, ReadWrite)));
	EXPECT_NE(0, errorOf(vfs->createDirectory(root.id, "x", Me)));
	EXPECT_NE(0, errorOf(vfs->unlink(Me, root.id, "clone")));
	EXPECT_NE(0, errorOf(vfs->rename(Me, root.id, "info", "x")));
	EXPECT_EQ((Names{"version", "info", "clone", "ctx"}), list(""));
	EXPECT_EQ(EPERM, errorOf(open("version", ReadWrite)));
	EXPECT_EQ(EPERM, errorOf(vfs->open(kasofs::User{1001, 1001}, (*find("clone")).id, ReadOnly)));

	auto changed  = ctl.attributes;
	changed.mtime = 1;
	changed.atime = 1;
	EXPECT_TRUE(vfs->updateNode(ctl.id, changed)) << "Shells set the times with '>'";
	changed.permissions = kasofs::FilePermissions{0666};
	EXPECT_EQ(EOPNOTSUPP, errorOf(vfs->updateNode(ctl.id, changed)));
	changed		  = ctl.attributes;
	changed.owner = kasofs::User{0, 0};
	EXPECT_EQ(EPERM, errorOf(vfs->updateNode(ctl.id, changed)));

	auto file = open("ctx/1/ctl", ReadWrite, true);
	ASSERT_TRUE(file);
	EXPECT_TRUE((*file).truncate(0));
	EXPECT_EQ(EOPNOTSUPP, errorOf((*file).truncate(5)));
	EXPECT_TRUE((*file).sync());
	EXPECT_EQ((Read{"", 0}), readAll(*file)) << "There is no reply yet";

	// The server does this to change a size. It must not make a context
	EXPECT_EQ(EOPNOTSUPP, errorOf(vfs->open(Me, (*find("clone")).id, WriteOnly)));
	EXPECT_EQ(Names{"1"}, list("ctx"));
	auto other = open("clone", ReadWrite, true);
	ASSERT_TRUE(other) << "As for '> clone'";
	auto const text = std::string{"x"};
	EXPECT_EQ(EOPNOTSUPP, errorOf((*other).write(wrapMemory(text.data(), text.size()))));
	EXPECT_FALSE(*(*file).wait(kasofs::WaitKind::Data)) << "Only clone has something to wait for";
	EXPECT_FALSE(*(*other).wait(kasofs::WaitKind::Sync));
}


TEST_F(TestGpuFs, describesAContext) {
	beginHonest();
	auto const waits  = ReadyWaits::make().moveResult();
	auto const leases = std::make_shared<ShareQuota>(1, 0);
	auto	   made	  = gpud::Context::make(*supervisor, {.id = 42, .backend = "mock"}, waits,
											ShareQuota::takePlace(quota).move(), ShareQuota::takePlace(leases).move());
	ASSERT_TRUE(made);
	auto context = made.moveResult();
	ASSERT_TRUE(becomesTrue([&]() { return context->gpu().state() == ContextState::Active; }));
	ASSERT_TRUE(context->gpu().allocate(1000));
	ASSERT_TRUE(context->gpu().allocate(24));
	EXPECT_EQ("context-id: 42\n"
			  "state: active\n"
			  "lost-reason: none\n"
			  "vram-allocated-bytes: 1024\n"
			  "buffers: 2\n"
			  "last-error: none\n",
			  context->describe());

	EXPECT_FALSE(context->isDestroyed());
	context->destroy();
	EXPECT_TRUE(context->isDestroyed());
	EXPECT_EQ(EndReason::Closed, context->gpu().reason());
	EXPECT_EQ(1U, leases->contexts()) << "Somebody still has it";
	context.reset();
	EXPECT_EQ(0U, leases->contexts());
	EXPECT_TRUE(isEmpty());
}


/// Threads open contexts, while the thread of the server takes them, waits, reads, lists, gives up, and closes.
TEST_F(TestGpuFs, letsClientsComeAndGo) {
	struct Slot {
		std::unique_ptr<Opening>		  opening;
		std::jthread					  thread;  // It ends before its task is destroyed
		std::atomic<bool>				  hasRun{false};
		std::unique_ptr<File>			  file;
		std::unique_ptr<File>			  ctl;
		Listener						  listener;
		std::unique_ptr<kasofs::FileWait> wait;

		void clear() {
			wait.reset();
			if (thread.joinable()) {
				thread.join();
			}
			opening.reset();
			ctl.reset();
			file.reset();
			hasRun		   = false;
			listener.calls = 0;
		}
	};
	beginHonest();
	mount({.maxContexts = 6});
	auto slots	= std::vector<Slot>(8);
	auto random = std::minstd_rand{1};
	auto reads	= 0;
	auto full	= 0;
	auto early	= 0;
	// Until all has happened often enough, which takes longer with a sanitizer
	auto const began   = Clock::now();
	auto const hasDone = [&]() {
		auto const took = Clock::now() - began;
		return took > 30s || (took > 1s && reads > 100 && full > 10 && early > 10);
	};
	while (!hasDone()) {
		auto& slot	 = slots[random() / 7 % slots.size()];
		auto  choice = random() / 7 % 100;
		vfs->takeReady();
		if (!slot.opening && !slot.file) {
			auto opening = std::make_unique<Opening>(beginOpen("clone"));
			if (opening->isDone()) {
				EXPECT_EQ(ENOSPC, errorOf(std::move(*opening).finish()));
				++full;
				continue;
			}
			slot.opening = mv(opening);
			slot.thread	 = std::jthread{[&slot]() noexcept {
				slot.opening->run();
				slot.hasRun = true;
			}};
		} else if (choice < 3) {
			early += slot.listener.calls == 0;
			slot.clear();
		} else if (slot.opening && slot.hasRun) {
			slot.thread.join();
			auto opened = std::move(*slot.opening).finish();
			slot.opening.reset();
			slot.hasRun = false;
			ASSERT_TRUE(opened) << errorOf(opened);
			slot.file = std::make_unique<File>(opened.moveResult());
			slot.wait = slot.file->wait(kasofs::WaitKind::Data).moveResult();
			slot.wait->start(slot.listener);
		} else if (slot.file && slot.listener.calls == 1 && !slot.ctl) {
			auto const [number, error] = readAll(*slot.file);
			ASSERT_EQ(0, error);
			auto ctl = open("ctx/" + number.substr(0, number.size() - 1) + "/ctl", ReadWrite);
			ASSERT_TRUE(ctl);
			slot.ctl = std::make_unique<File>(ctl.moveResult());
			++reads;
		} else if (choice < 20) {
			for (auto const& name : list("ctx")) {
				EXPECT_NE(std::string::npos, textOf("ctx/" + name + "/status").find("context-id: " + name + "\n"));
			}
		}
	}
	for (auto& slot : slots) {
		EXPECT_GE(1, slot.listener.calls);
		slot.clear();
	}
	EXPECT_TRUE(isEmpty());
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_LT(100, reads);
	EXPECT_LT(10, full);
	EXPECT_LT(10, early);
	std::cout << reads << " contexts were used, " << early << " given up early, " << full << " refused\n";
}
