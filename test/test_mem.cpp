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
 * 9p-gpud unit tests: buffers as files, with real processes
 *	@file		test/test_mem.cpp
 ******************************************************************************/
#include "gpuFsFixture.hpp"

#include <map>
#include <set>
#include <string_view>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;

using Names = std::vector<std::string>;


namespace {

using Content = std::shared_ptr<kasofs::SharedContent>;

class TestMem : public TestShare {
protected:
	/// A context that is ready, with its "ctl".
	struct Opened {
		File		clone;
		File		ctl;
		Content		commands;
		std::string path;
	};

	std::unique_ptr<Opened> openContext() {
		auto cloned = clone();
		if (!cloned) {
			return {};
		}
		auto ctl = open(cloned->path + "/ctl", ReadWrite);
		if (!ctl) {
			return {};
		}
		auto commands = (*ctl).share(WriteOnly);
		return commands ? std::make_unique<Opened>(
							  Opened{mv(cloned->file), ctl.moveResult(), commands.moveResult(), cloned->path})
						: nullptr;
	}

	static std::string ask(Opened& context, std::string_view command) {
		EXPECT_TRUE(context.commands->write(0, wrapMemory(command.data(), command.size())));
		return readAll(context.ctl, 300).first;
	}

	/// What threads of the server use of an open buffer. Empty if it can not be opened.
	Content openBuffer(Opened const& context, int number) {
		auto file = open(context.path + "/mem/" + std::to_string(number), ReadWrite);
		if (!file) {
			return {};
		}
		auto content = (*file).share(ReadWrite);
		buffers.push_back(file.moveResult());
		return content ? content.moveResult() : Content{};
	}

	static int write(Content const& content, uint64 offset, Bytes const& data) {
		auto const written = content->write(offset, viewOf(data));
		if (written) {
			EXPECT_EQ(data.size(), *written);
		}
		return errorOf(written);
	}

	/// @return What there is, and the error.
	static std::pair<Bytes, int> read(Content const& content, uint64 offset, size_t size) {
		auto	   data	 = Bytes(size, 0xA5);
		auto const count = content->read(offset, wrapMemory(data.data(), data.size()));
		data.resize(count ? *count : 0);
		return {data, errorOf(count)};
	}

	uint64 sizeOf(std::string const& path) const {
		auto const node = find(path);
		return node ? (*node).attributes.dataSize : ~uint64{0};
	}

	void TearDown() override {
		buffers.clear();
		TestShare::TearDown();
	}

	std::vector<File> buffers;  //!< That openBuffer has opened
};

}  // anonymous namespace


TEST_F(TestMem, hasNamesAndSizes) {
	beginHonest();
	mount();
	auto context = openContext();
	ASSERT_TRUE(context);
	EXPECT_EQ(Names{}, list("ctx/1/mem"));
	EXPECT_EQ("ok 1\n", ask(*context, "alloc 1"));
	EXPECT_EQ("ok 2\n", ask(*context, "alloc 5000000 ro"));
	EXPECT_EQ("ok 3\n", ask(*context, "alloc 4096 wo"));
	EXPECT_EQ((Names{"1", "2", "3"}), list("ctx/1/mem"));

	auto ids = std::set<uint64>{};
	for (auto const& [number, size] : {std::pair{"1", 1U}, std::pair{"2", 5000000U}, std::pair{"3", 4096U}}) {
		SCOPED_TRACE(number);
		auto const node = find(std::string{"ctx/1/mem/"} + number);
		ASSERT_TRUE(node);
		auto const& attributes = (*node).attributes;
		EXPECT_EQ(size, attributes.dataSize);
		EXPECT_EQ(0660U, attributes.permissions.value);
		EXPECT_EQ(Me, attributes.owner);
		EXPECT_EQ(1U, attributes.nLinks);
		EXPECT_EQ(kasofs::NodeKind::File, attributes.kind);
		ids.insert(attributes.fileId);
	}
	EXPECT_EQ(3U, ids.size());

	EXPECT_EQ("ok\n", ask(*context, "free 2"));
	EXPECT_EQ((Names{"1", "3"}), list("ctx/1/mem"));
	for (auto const* const name : {"0", "2", "4", "01", "+1", "-1", "1 ", "x", "33554431", "33554432", "4294967297"}) {
		EXPECT_EQ(ENOENT, errorOf(find(std::string{"ctx/1/mem/"} + name))) << name;
		EXPECT_EQ(ENOENT, errorOf(open(std::string{"ctx/1/mem/"} + name))) << name;
	}
	EXPECT_NE(0, errorOf(find("ctx/1/mem/1/x")));
}


TEST_F(TestMem, listsWhileOthersComeAndGo) {
	beginHonest();
	mount();
	auto context = openContext();
	ASSERT_TRUE(context);
	for (auto i = 1; i <= 12; ++i) {
		ASSERT_EQ("ok " + std::to_string(i) + "\n", ask(*context, "alloc 16"));
	}
	EXPECT_EQ((Names{"1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12"}), list("ctx/1/mem"));
	EXPECT_EQ(list("ctx/1/mem"), listOneByOne("ctx/1/mem"));
	EXPECT_EQ((Names{"1", "2"}), list("ctx/1/mem", 0, 2));
	ask(*context, "free 1");
	ask(*context, "free 2");
	ask(*context, "free 4");
	EXPECT_EQ((Names{"3", "5"}), list("ctx/1/mem", 2, 2)) << "It goes on after 2, which is gone";
	ask(*context, "alloc 16");
	EXPECT_EQ((Names{"12", "13"}), list("ctx/1/mem", 11));
	EXPECT_EQ(Names{}, list("ctx/1/mem", 13));
	EXPECT_EQ(Names{}, list("ctx/1/mem", ~uint64{0}));
}


/// Random transfers, and those at all ends, beside an array that does the same.
TEST_F(TestMem, hasTheBytesThatWereWritten) {
	beginHonest();
	mount({.sharedBytes = 2 * MiB});
	auto context = openContext();
	ASSERT_TRUE(context);
	constexpr auto Size = 3 * MiB + 17;
	ASSERT_EQ("ok 1\n", ask(*context, "alloc " + std::to_string(Size)));
	auto const content = openBuffer(*context, 1);
	ASSERT_TRUE(content);
	auto model = Bytes(Size);
	EXPECT_TRUE(read(content, 0, Size + 1).first == model) << "A new one has zeros";

	auto const pool	  = makeRandom(2 * Size + 200, 7);  // To make them anew each time would take longer than all else
	auto	   random = std::minstd_rand{7};
	auto const edges =
		std::array{uint64{0}, uint64{1}, MiB - 1, MiB, MiB + 1, 2 * MiB, 3 * MiB, Size - 1, Size, Size + 1};
	auto const pick	  = [&]() { return random() % 2 ? edges[random() % edges.size()] : random() % (Size + 100); };
	auto	   errors = std::map<int, int>{};
	for (auto i = 0; i < 400; ++i) {
		auto const offset = pick();
		auto const size	  = std::max(uint64{1}, pick());
		SCOPED_TRACE(std::to_string(size) + " bytes at " + std::to_string(offset));
		if (random() % 2) {
			auto const start	= pool.begin() + static_cast<std::ptrdiff_t>(random() % Size);
			auto const data		= Bytes(start, start + static_cast<std::ptrdiff_t>(size));
			auto const expected = offset >= Size ? EINVAL : size > Size - offset ? EFBIG : 0;
			ASSERT_EQ(expected, write(content, offset, data));
			if (expected == 0) {
				std::ranges::copy(data, model.begin() + static_cast<std::ptrdiff_t>(offset));
			}
			++errors[expected];
		} else {
			auto const from		= std::min(offset, Size);
			auto const count	= std::min(size, Size - from);
			auto const begin	= model.begin() + static_cast<std::ptrdiff_t>(from);
			auto const expected = Bytes(begin, begin + static_cast<std::ptrdiff_t>(count));
			auto const found	= read(content, offset, size);
			ASSERT_EQ(0, found.second);
			ASSERT_TRUE(expected == found.first);
		}
	}
	EXPECT_TRUE(read(content, 0, Size).first == model);
	EXPECT_LT(10, errors[0]);
	EXPECT_LT(10, errors[EINVAL]);
	EXPECT_LT(10, errors[EFBIG]);
	EXPECT_EQ(0, errorOf(content->sync()));
}


/// The server's thread would have to copy the data, and wait.
TEST_F(TestMem, needsAThread) {
	beginHonest();
	mount();
	auto context = openContext();
	ASSERT_TRUE(context);
	ask(*context, "alloc 100");
	auto file = open("ctx/1/mem/1", ReadWrite);
	ASSERT_TRUE(file);
	auto	   data	  = Bytes(10);
	auto const atOnce = (*file).readAtOnce(0, wrapMemory(data.data(), data.size()));
	ASSERT_TRUE(atOnce);
	EXPECT_FALSE(*atOnce);
	for (auto const kind : {kasofs::WaitKind::Data, kasofs::WaitKind::Sync}) {
		auto const wait = (*file).wait(kind);
		ASSERT_TRUE(wait);
		EXPECT_FALSE(*wait);
	}

	auto onlyRead = open("ctx/1/mem/1", ReadOnly);
	ASSERT_TRUE(onlyRead);
	EXPECT_FALSE((*onlyRead).share(WriteOnly));
	EXPECT_EQ(EPERM, errorOf(vfs->open(kasofs::User{1001, 1001}, (*find("ctx/1/mem/1")).id, ReadOnly)));
}


/// As a disk: shells and cp make a file empty before they write it.
TEST_F(TestMem, keepsItsContentWhenTruncated) {
	beginHonest();
	mount();
	auto context = openContext();
	ASSERT_TRUE(context);
	ask(*context, "alloc 1000");
	auto const content = openBuffer(*context, 1);
	ASSERT_TRUE(content);
	auto const data = makeRandom(1000, 3);
	ASSERT_EQ(0, write(content, 0, data));

	auto file = open("ctx/1/mem/1", WriteOnly, true);
	ASSERT_TRUE(file);
	EXPECT_EQ(0, errorOf((*file).truncate(0)));
	EXPECT_EQ(0, errorOf((*file).truncate(1000)));
	for (auto const size : {uint64{1}, uint64{999}, uint64{1001}, ~uint64{0}}) {
		EXPECT_EQ(EOPNOTSUPP, errorOf((*file).truncate(size))) << size;
	}
	EXPECT_EQ(1000U, sizeOf("ctx/1/mem/1"));
	EXPECT_TRUE(read(content, 0, 1000).first == data);
}


TEST_F(TestMem, isGoneOnceItIsFreed) {
	beginHonest();
	mount();
	auto context = openContext();
	ASSERT_TRUE(context);
	ask(*context, "alloc 1000");
	ask(*context, "alloc 1000");
	auto const content = openBuffer(*context, 1);
	auto const other   = openBuffer(*context, 2);
	ASSERT_TRUE(content && other);
	auto const before = *find("ctx/1/mem/1");

	EXPECT_EQ("ok\n", ask(*context, "free 1"));
	EXPECT_EQ(ENOENT, read(content, 0, 10).second);
	EXPECT_EQ(ENOENT, write(content, 0, Bytes(10)));
	EXPECT_EQ(0, errorOf(content->sync()));
	EXPECT_NE(0, errorOf(vfs->open(Me, before.id, ReadOnly)));
	EXPECT_EQ(ENOENT, errorOf(open("ctx/1/mem/1")));
	auto const now = vfs->nodeById(before.id);
	EXPECT_TRUE(!now || ((*now).nLinks == 0 && (*now).dataSize == 0));
	EXPECT_NE(std::string::npos, textOf("ctx/1/status").find("vram-allocated-bytes: 1000\n"))
		<< "Nobody has to close it";
	EXPECT_EQ(0, read(other, 0, 10).second);

	EXPECT_EQ("ok\n", ask(*context, "destroy"));
	EXPECT_EQ(ECANCELED, read(other, 0, 10).second);
	EXPECT_EQ(ECANCELED, write(other, 0, Bytes(10)));
	EXPECT_EQ(Names{"error 2"}, list("ctx/1/mem"));
}


/// A program that forgets a file of a buffer takes nothing from others.
TEST_F(TestMem, isNoLease) {
	beginHonest();
	mount({.maxContexts = 1});
	auto context = openContext();
	ASSERT_TRUE(context);
	ask(*context, "alloc 1000");
	auto const content = openBuffer(*context, 1);
	ASSERT_TRUE(content);
	context.reset();
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_EQ(ECANCELED, read(content, 0, 10).second);
	EXPECT_EQ(ECANCELED, write(content, 0, Bytes(10)));
	EXPECT_TRUE(isEmpty());
	EXPECT_TRUE(becomesTrue([&]() { return clone() != nullptr; })) << "Its place is free";
}


TEST_F(TestMem, tellsThatTheContextWasLost) {
	beginHonest();
	mount();
	auto context = openContext();
	ASSERT_TRUE(context);
	ask(*context, "alloc 1000");
	auto const content = openBuffer(*context, 1);
	ASSERT_TRUE(content);
	ASSERT_EQ(0, ::kill(processes.lastStarted, SIGKILL));
	EXPECT_TRUE(becomesTrue([&]() { return read(content, 0, 10).second == EIO; }));
	EXPECT_EQ(EIO, write(content, 0, Bytes(10)));
	EXPECT_EQ(Names{"1"}, list("ctx/1/mem")) << "Until it is closed";
	EXPECT_TRUE(open("ctx/1/mem/1"));
}


/// More threads than there are places in the shared memory, each with a part of its own.
TEST_F(TestMem, writesAtTheSameTime) {
	constexpr auto Threads = 8;
	constexpr auto Part	   = 2 * MiB + 1;
	for (auto const places : {1, 3}) {
		SCOPED_TRACE(places);
		beginHonest();
		mount({.sharedBytes = static_cast<uint64>(places) * MiB});
		auto context = openContext();
		ASSERT_TRUE(context);
		ask(*context, "alloc " + std::to_string(Threads * Part));
		auto const content = openBuffer(*context, 1);
		ASSERT_TRUE(content);
		auto wrong = std::atomic<int>{0};
		runMany(Threads, [&](int i) {
			for (auto round = uint32{0}; round < 4; ++round) {
				auto const data	  = makeRandom(Part, static_cast<uint32>(i) * 100 + round);
				auto const offset = static_cast<uint64>(i) * Part;
				wrong += write(content, offset, data) != 0;
				wrong += read(content, offset, Part).first != data;
			}
		});
		EXPECT_EQ(0, wrong);
		buffers.clear();
		context.reset();
		vfs.reset();
		ASSERT_TRUE(isEmpty());
		supervisor.reset();
	}
}


/// Whatever moment it is: either the transfer was done, or the buffer or the context is gone.
TEST_F(TestMem, endsDuringTransfers) {
	beginHonest();
	mount({.sharedBytes = 2 * MiB});
	for (auto const* const command : {"free 1", "destroy"}) {
		auto const expected = std::string_view{command} == "destroy" ? ECANCELED : ENOENT;
		for (auto round = 0; round < 15; ++round) {
			SCOPED_TRACE(command);
			auto context = openContext();
			ASSERT_TRUE(context);
			ask(*context, "alloc 3000000");
			auto const content = openBuffer(*context, 1);
			ASSERT_TRUE(content);
			auto done	= std::atomic<int>{0};
			auto others = std::atomic<int>{0};
			{
				auto const threads = runMany(4, [&](int i) {
					auto const data	 = Bytes(3000000, static_cast<byte>(i));
					auto	   error = 0;
					while (error == 0) {
						error = i % 2 ? write(content, 0, data) : read(content, 0, data.size()).second;
						++done;
					}
					others += error != expected;
				});
				EXPECT_TRUE(becomesTrue([&]() { return done > 3; }));
				std::this_thread::sleep_for(std::chrono::microseconds{round * 50});
				EXPECT_EQ("ok\n", ask(*context, command));
			}
			EXPECT_EQ(0, others);
			buffers.clear();
		}
	}
	EXPECT_TRUE(isEmpty());
}


TEST_F(TestMem, isNotDelayedByAnotherContext) {
	beginHonest();
	mount({.sharedBytes = 1 * MiB});
	auto hangs = openContext();
	ASSERT_TRUE(hangs);
	auto const hanging = processes.lastStarted.load();
	auto	   works   = openContext();
	ASSERT_TRUE(works);
	ask(*hangs, "alloc 2000000");
	ask(*works, "alloc 2000000");
	auto const stuck = openBuffer(*hangs, 1);
	auto const good	 = openBuffer(*works, 1);
	ASSERT_TRUE(stuck && good);

	ASSERT_EQ(0, ::kill(hanging, SIGSTOP));
	auto ended	 = std::atomic<int>{0};
	auto errors	 = std::atomic<int>{0};
	auto threads = runMany(6, [&](int) {  // One waits for the worker, and the others for the only place
		errors += read(stuck, 0, 2000000).second == ECANCELED;
		++ended;
	});
	std::this_thread::sleep_for(50ms);

	auto const begin = Clock::now();
	auto const data	 = makeRandom(2000000, 5);
	for (auto i = 0; i < 20; ++i) {
		ASSERT_EQ(0, write(good, 0, data));
		ASSERT_TRUE(read(good, 0, data.size()).first == data);
	}
	EXPECT_EQ(2000000U, sizeOf("ctx/1/mem/1")) << "Nor does this wait";
	EXPECT_EQ(Names{"1"}, list("ctx/1/mem"));
	EXPECT_GT(5s, Clock::now() - begin) << "Less than the time limit of a request";
	EXPECT_EQ(0, ended);

	EXPECT_EQ("ok\n", ask(*hangs, "destroy"));  // It does not wait for the worker, and wakes all
	threads.clear();
	EXPECT_EQ(6, errors);
}
