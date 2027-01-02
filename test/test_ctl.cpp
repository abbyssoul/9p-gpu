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
 * 9p-gpud unit tests: commands written to "ctl", with real processes
 *	@file		test/test_ctl.cpp
 ******************************************************************************/
#include "gpuFsFixture.hpp"

#include <set>
#include <string_view>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;

using Names = std::vector<std::string>;


namespace {

using Content = std::shared_ptr<kasofs::SharedContent>;

/// Write a command, as a thread of the server does. @return 0, or the error of the write.
int
send(Content const& content, std::string_view command, uint64 offset = 0) {
	auto const written = content->write(offset, wrapMemory(command.data(), command.size()));
	if (written) {
		EXPECT_EQ(command.size(), *written);
	}
	return errorOf(written);
}


class TestCtl : public TestShare {
protected:
	/// An open "ctl", with what threads use of it.
	struct Ctl {
		File	file;
		Content content;
	};

	std::unique_ptr<Ctl> openCtl(std::string const& path, kasofs::Permissions mode = ReadWrite) {
		auto file = open(path + "/ctl", mode);
		if (!file) {
			return {};
		}
		auto content = (*file).share(kasofs::Permissions{kasofs::Permissions::WRITE});
		if (!content || !*content) {
			return {};
		}
		return std::make_unique<Ctl>(Ctl{file.moveResult(), content.moveResult()});
	}

	/// What is to be read, by reads of some size.
	static std::string take(File& file, size_t atOnce = 300, uint64 offset = 0) {
		auto text = std::string{};
		while (true) {
			auto	   part	 = std::string(atOnce, '?');
			auto const count = file.readAtOnce(offset, wrapMemory(part.data(), part.size()));
			if (!count || !*count) {
				return "error " + std::to_string(errorOf(count));
			}
			if (**count == 0) {
				return text;
			}
			text += part.substr(0, **count);
		}
	}

	static std::string ask(Ctl& ctl, std::string_view command) {
		auto const error = send(ctl.content, command);
		return error == 0 ? take(ctl.file) : "write failed: " + std::to_string(error);
	}

	std::string lineOf(std::string const& path, std::string const& key) {
		auto const text	 = textOf(path + "/status");
		auto const begin = text.find(key + ": ");
		if (begin == std::string::npos) {
			return "missing in: " + text;
		}
		return text.substr(begin, text.find('\n', begin) - begin);
	}
};

}  // anonymous namespace


TEST_F(TestCtl, doesCommands) {
	beginHonest();
	mount();
	auto const context = clone();
	ASSERT_TRUE(context);
	auto ctl = openCtl(context->path);
	ASSERT_TRUE(ctl);
	EXPECT_EQ("ok 1\n", ask(*ctl, "alloc 1000\n"));
	EXPECT_EQ("ok 2\n", ask(*ctl, "alloc 24 ro"));
	EXPECT_EQ("vram-allocated-bytes: 1024", lineOf(context->path, "vram-allocated-bytes"));
	EXPECT_EQ("buffers: 2", lineOf(context->path, "buffers"));
	EXPECT_EQ("ok\n", ask(*ctl, "free 1\n"));
	EXPECT_EQ("ok 3\n", ask(*ctl, "alloc 1 wo\n")) << "Numbers are not used again";
	EXPECT_EQ("vram-allocated-bytes: 25", lineOf(context->path, "vram-allocated-bytes"));
	EXPECT_EQ("last-error: none", lineOf(context->path, "last-error"));
	EXPECT_EQ("ok\n", ask(*ctl, "destroy\n"));
}


TEST_F(TestCtl, givesRepliesInParts) {
	beginHonest();
	mount();
	auto const context = clone();
	ASSERT_TRUE(context);
	auto ctl   = openCtl(context->path);
	auto other = openCtl(context->path);
	ASSERT_TRUE(ctl && other);
	EXPECT_EQ("", take(ctl->file)) << "There was no command";

	for (auto const offset : {uint64{0}, uint64{3}, uint64{12}, ~uint64{0}}) {  // A shell goes on after what it wrote
		for (auto const size : {size_t{1}, size_t{2}, size_t{1000}}) {
			ASSERT_EQ(0, send(ctl->content, "alloc 1\n", offset));
			EXPECT_TRUE(take(ctl->file, size, offset).starts_with("ok "));
			EXPECT_EQ("", take(ctl->file)) << "It was read";
		}
	}
	EXPECT_EQ("", take(other->file)) << "Each has its own";

	auto first = std::string(1, '?');
	ASSERT_EQ(0, send(ctl->content, "nonsense\n"));
	ASSERT_TRUE(ctl->file.readAtOnce(0, wrapMemory(first.data(), 1)));
	EXPECT_EQ("e", first);
	EXPECT_EQ("ok\n", ask(*ctl, "free 1\n")) << "The rest of the one before is gone";

	// The same, where the server has a thread read
	ASSERT_EQ(0, send(ctl->content, "free 2\n"));
	auto text = std::string(10, '?');
	EXPECT_EQ(3U, *ctl->content->read(7, wrapMemory(text.data(), text.size())));
	EXPECT_EQ("ok\n", text.substr(0, 3));
	EXPECT_TRUE(ctl->content->sync());
}


TEST_F(TestCtl, tellsWhatFailed) {
	beginHonest();
	mount({.vramLimit = 1000, .maxBuffers = 2});
	auto const context = clone();
	ASSERT_TRUE(context);
	auto ctl	 = openCtl(context->path);
	auto written = openCtl(context->path, WriteOnly);
	ASSERT_TRUE(ctl && written);
	ASSERT_EQ("ok 1\n", ask(*ctl, "alloc 600\n"));

	auto const expectError = [&](std::string const& command, int error, std::string const& words) {
		SCOPED_TRACE(command);
		EXPECT_EQ("error " + words + "\n", ask(*ctl, command));
		EXPECT_EQ("last-error: " + words, lineOf(context->path, "last-error"));
		ASSERT_EQ("error EINVAL there is no command\n", ask(*ctl, "\n"));

		EXPECT_EQ(error, send(written->content, command)) << "Nobody could read a reply";
		EXPECT_EQ("last-error: " + words, lineOf(context->path, "last-error"));
	};
	expectError("alloc 401\n", ENOMEM, "ENOMEM vram-mib");
	expectError("alloc 0\n", EINVAL, "EINVAL the size has to be from 1 to max-alloc-bytes");
	expectError("alloc 18446744073709551615\n", EINVAL, "EINVAL the size has to be from 1 to max-alloc-bytes");
	expectError("alloc 1k\n", EINVAL, "EINVAL it has to be: alloc <bytes> [rw|ro|wo]");
	expectError("free 2\n", ENOENT, "ENOENT there is no such buffer");
	expectError("free 0\n", ENOENT, "ENOENT there is no such buffer");
	expectError("queue\n", EINVAL, "EINVAL there is no such command");
	expectError("free 1\nfree 1\n", EINVAL, "EINVAL only one command can be written at once");
	expectError(std::string(100'000, 'x'), EINVAL, "EINVAL the command is too long");

	ASSERT_EQ("ok 2\n", ask(*ctl, "alloc 400\n")) << "Nothing was charged for those that failed";
	EXPECT_NE("last-error: none", lineOf(context->path, "last-error")) << "It stays";
	expectError("alloc 1\n", ENOSPC, "ENOSPC max-buffers-per-context");
	EXPECT_EQ("buffers: 2", lineOf(context->path, "buffers"));

	auto text = std::string(10, '?');
	EXPECT_FALSE(written->file.readAtOnce(0, wrapMemory(text.data(), text.size())));
}


TEST_F(TestCtl, tellsErrorsOfTheDevice) {
	begin(LYING_WORKER);
	mount({.backend = "answers-refuses"});
	auto const context = clone();
	ASSERT_TRUE(context);
	auto ctl = openCtl(context->path);
	ASSERT_TRUE(ctl);
	EXPECT_EQ("error ENOMEM the device has refused it\n", ask(*ctl, "alloc 10\n"));
	EXPECT_EQ("vram-allocated-bytes: 0", lineOf(context->path, "vram-allocated-bytes"));
}


TEST_F(TestCtl, sharesTheMemoryOfAllContexts) {
	beginHonest();
	mount({.vramLimit = 1000});
	auto	   first  = clone();
	auto const second = clone();
	ASSERT_TRUE(first && second);
	auto one = openCtl(first->path);
	auto two = openCtl(second->path);
	ASSERT_TRUE(one && two);
	EXPECT_EQ("ok 1\n", ask(*one, "alloc 700\n"));
	EXPECT_EQ("error ENOMEM vram-mib\n", ask(*two, "alloc 400\n"));
	EXPECT_EQ("error ENOENT there is no such buffer\n", ask(*two, "free 1\n")) << "It is not theirs";
	EXPECT_EQ("last-error: none", lineOf(first->path, "last-error"));

	one.reset();
	first.reset();
	EXPECT_TRUE(becomesTrue([&]() { return ask(*two, "alloc 400\n") == "ok 1\n"; })) << "It is given back at the end";
}


TEST_F(TestCtl, knowsTheStateOfItsContext) {
	begin(LYING_WORKER);
	mount({.backend = "is-slow"});
	auto clone = open("clone");
	ASSERT_TRUE(clone);
	auto ctl = openCtl("ctx/1");
	ASSERT_TRUE(ctl) << "'ls' tells its number";
	EXPECT_EQ("error EAGAIN the context still starts\n", ask(*ctl, "alloc 1\n"));
	EXPECT_EQ("error EAGAIN the context still starts\n", ask(*ctl, "free 1\n"));
	EXPECT_EQ("ok\n", ask(*ctl, "destroy\n")) << "That does not have to wait";
	EXPECT_EQ((std::pair<std::string, int>{"", ECANCELED}), readNumber(*clone));
}


TEST_F(TestCtl, hidesWhatWasDestroyed) {
	beginHonest();
	mount();
	auto context = clone();
	ASSERT_TRUE(context);
	auto const path	  = context->path;
	auto	   ctl	  = openCtl(path);
	auto	   other  = openCtl(path);
	auto const status = open(path + "/status");
	ASSERT_TRUE(ctl && other && status);

	ASSERT_EQ(0, send(ctl->content, "destroy\n"));
	EXPECT_TRUE(isEmpty()) << "Although three have it open";
	EXPECT_EQ("ok\n", take(ctl->file));
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_EQ(ENOENT, errorOf(find(path)));
	EXPECT_EQ(0U, (*ctl->file.stat()).nLinks);
	EXPECT_EQ(0U, (*(*status).stat()).nLinks);
	for (auto const* const command : {"alloc 1\n", "free 1\n", "destroy\n"}) {
		EXPECT_EQ("error ECANCELED closed\n", ask(*ctl, command));
		EXPECT_EQ("error ECANCELED closed\n", ask(*other, command));
	}
	context.reset();
	ctl.reset();
	other.reset();
	EXPECT_TRUE(clone());
}


TEST_F(TestCtl, tellsThatAContextWasLost) {
	begin(LYING_WORKER);
	mount({.backend = "answers-exits"});
	auto const context = clone();
	ASSERT_TRUE(context);
	auto ctl = openCtl(context->path);
	ASSERT_TRUE(ctl);
	EXPECT_EQ("error EIO worker-exit\n", ask(*ctl, "alloc 1\n"));
	EXPECT_EQ("error EIO worker-exit\n", ask(*ctl, "free 1\n"));
	EXPECT_EQ("state: lost", lineOf(context->path, "state"));
	EXPECT_EQ("lost-reason: worker-exit", lineOf(context->path, "lost-reason"));
	EXPECT_EQ("last-error: EIO worker-exit", lineOf(context->path, "last-error"));
	EXPECT_TRUE(openCtl(context->path)) << "It is there until it is closed or destroyed";

	EXPECT_EQ("ok\n", ask(*ctl, "destroy\n"));
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_EQ("error ECANCELED closed\n", ask(*ctl, "destroy\n"));
}


/// A command can wait for a worker for long. The thread of the server must not, and who closes ends it.
TEST_F(TestCtl, waitsInTheThreadOfTheCommandOnly) {
	begin(LYING_WORKER);
	mount({.backend = "answers-never"});
	auto context = clone();
	ASSERT_TRUE(context);
	auto ctl = openCtl(context->path);
	ASSERT_TRUE(ctl);
	ASSERT_EQ("error EINVAL there is no command\n", ask(*ctl, ""));

	auto result	 = std::atomic<int>{-1};
	auto waiting = std::jthread{[&, content = ctl->content]() { result = send(content, "alloc 1\n"); }};
	ASSERT_TRUE(becomesTrue([&]() { return lineOf(context->path, "buffers") == "buffers: 1"; }));
	auto const began = Clock::now();
	EXPECT_EQ("", take(ctl->file));
	EXPECT_EQ("last-error: EINVAL there is no command", lineOf(context->path, "last-error"));
	auto const content = ctl->content;
	context.reset();
	ctl.reset();
	EXPECT_GT(20ms, Clock::now() - began);
	waiting.join();
	EXPECT_GT(1s, Clock::now() - began);
	EXPECT_EQ(0, result) << "There would be a reply";
	auto text = std::string(100, '?');
	EXPECT_EQ(23U, *content->read(0, wrapMemory(text.data(), text.size())));
	EXPECT_EQ("error ECANCELED closed\n", text.substr(0, 23)) << "A command does not keep a context";
	EXPECT_TRUE(isEmpty());
}


TEST_F(TestCtl, doesCommandsAtTheSameTime) {
	constexpr auto Threads = 8;
	constexpr auto Each	   = 200;
	beginHonest();
	mount({.vramLimit = 3000, .maxBuffers = 40});
	auto const context = clone();
	ASSERT_TRUE(context);
	auto all	= std::vector<std::unique_ptr<Ctl>>{};
	auto shared = openCtl(context->path);
	ASSERT_TRUE(shared);
	for (auto t = 0; t < Threads; ++t) {
		all.push_back(openCtl(context->path));
		ASSERT_TRUE(all.back());
	}

	auto mutex	 = std::mutex{};
	auto numbers = std::set<std::string>{};
	auto made	 = std::atomic<int>{0};
	auto refused = std::atomic<int>{0};
	runMany(Threads, [&](int t) {
		auto&	   content = all[static_cast<size_t>(t)]->content;
		auto const getText = [&]() {
			auto	   text	 = std::string(300, '?');
			auto const count = content->read(0, wrapMemory(text.data(), text.size()));
			return text.substr(0, count ? *count : 0);
		};
		for (auto i = 0; i < Each; ++i) {
			EXPECT_EQ(0, send(content, "alloc 500\n"));
			auto const text = getText();
			EXPECT_EQ(0, send(shared->content, "free 999999\n")) << "Several use this one";
			if (!text.starts_with("ok ")) {
				EXPECT_EQ("error ENOMEM vram-mib\n", text);
				++refused;
				continue;
			}
			++made;
			auto const number = text.substr(3);
			{
				auto const lock = std::lock_guard{mutex};
				EXPECT_TRUE(numbers.insert(number).second) << number << " was used twice";
			}
			EXPECT_EQ(0, send(content, "free " + number));
			EXPECT_EQ("ok\n", getText());
		}
	});
	EXPECT_EQ("error ENOENT there is no such buffer\n", take(shared->file)) << "One whole reply";
	EXPECT_EQ("vram-allocated-bytes: 0", lineOf(context->path, "vram-allocated-bytes"));
	EXPECT_LT(0, made);
	EXPECT_LT(0, refused);
}


/// The end comes at any moment of commands, by who closes, or by a command.
TEST_F(TestCtl, endsAtAnyMoment) {
	beginHonest();
	mount();
	auto random = std::minstd_rand{1};
	auto done	= std::atomic<int>{0};
	for (auto i = 0; i < 150; ++i) {
		auto context = std::unique_ptr<Cloned>{};
		ASSERT_TRUE(becomesTrue([&]() {
			context = clone();
			return context != nullptr;
		}));
		auto ctl = openCtl(context->path);
		ASSERT_TRUE(ctl);
		auto threads = runMany(3, [&, content = ctl->content](int t) {
			while (true) {
				EXPECT_EQ(0, send(content, t == 0 ? "free 1\n" : "alloc 100\n"));
				auto	   text	 = std::string(300, '?');
				auto const count = content->read(0, wrapMemory(text.data(), text.size()));
				text.resize(count ? *count : 0);
				if (text.ends_with("ECANCELED closed\n")) {
					return;
				}
				// Or another one has read it
				EXPECT_TRUE(text.empty() || text.starts_with("ok") || text.starts_with("error ENO")) << text;
				++done;
			}
		});
		std::this_thread::sleep_for(std::chrono::microseconds{random() / 7 % 1500});
		if (i % 2 == 0) {
			EXPECT_EQ(0, send(ctl->content, "destroy\n"));
		}
		context.reset();
		ctl.reset();
		threads.clear();
	}
	EXPECT_EQ(Names{}, list("ctx"));
	EXPECT_TRUE(isEmpty());
	EXPECT_LT(100, done);
}


TEST_F(TestCtl, sharesNothingElse) {
	beginHonest();
	mount();
	auto const context = clone();
	ASSERT_TRUE(context);
	for (auto const* const path : {"version", "info", "ctx/1/status"}) {
		auto file = open(path);
		ASSERT_TRUE(file);
		auto const content = (*file).share(ReadOnly);
		ASSERT_TRUE(content);
		EXPECT_FALSE(*content) << "The server reads it itself";
	}
	auto ctl = openCtl(context->path);
	ASSERT_TRUE(ctl);
	auto const text = std::string_view{"alloc 1\n"};
	EXPECT_EQ(EOPNOTSUPP, errorOf(ctl->file.write(wrapMemory(text.data(), text.size()))))
		<< "The thread of the server would wait";
	EXPECT_EQ("buffers: 0", lineOf(context->path, "buffers"));
}
