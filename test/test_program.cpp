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
 * 9p-gpud unit tests: programs as files
 *	@file		test/test_program.cpp
 ******************************************************************************/
#include "context.hpp"
#include "gpuFsFixture.hpp"

#include <array>
#include <thread>
#include <tuple>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;

using Names = std::vector<std::string>;


namespace {

constexpr auto VecAdd =
	std::string_view{"// kernel void fill(\n"
					 "__kernel void vec_add(global float const* a, global float const* b, global float* c) {\n"
					 "	size_t i = get_global_id(0);\n"
					 "	c[i] = a[i] + b[i];\n"
					 "}\n"};

class TestProgram : public TestCommands {
protected:
	struct Opened {
		std::unique_ptr<Cloned> context;
		std::unique_ptr<Ctl>	ctl;
		std::unique_ptr<Ctl>	queue;
		std::string				path;  //!< Of the first program
	};

	std::unique_ptr<Opened> openProgram() {
		auto context = clone();
		if (!context) {
			return {};
		}
		auto ctl   = openCtl(context->path);
		auto queue = openCtl(context->path + "/queue/0");
		EXPECT_EQ("ok 1\n", ask(*ctl, "prog\n"));
		auto const path = context->path + "/prog/1";
		return std::make_unique<Opened>(Opened{mv(context), mv(ctl), mv(queue), path});
	}

	/// What is opened with ">", and written as one.
	int write(std::string const& path, std::string_view text, bool truncates = true) {
		auto file = open(path, WriteOnly, truncates);
		return file ? send(*(*file).share(WriteOnly), text) : errorOf(file);
	}

	/// As `cat` does, with another thread.
	std::string source(std::string const& path) {
		auto	   file	   = open(path + "/source");
		auto const content = (*file).share(ReadOnly);
		auto	   text	   = std::string{};
		while (true) {
			auto	   part = std::string(3'000'000, '?');
			auto const read = (*content)->read(text.size(), wrapMemory(part.data(), part.size()));
			if (!read || *read == 0) {
				return read ? text : "error " + std::to_string(errorOf(read));
			}
			text += part.substr(0, *read);
		}
	}

	uint64 sizeOf(std::string const& path) { return (*find(path + "/source")).attributes.dataSize; }
};

}  // anonymous namespace


TEST_F(TestProgram, isMadeAndFreed) {
	beginHonest();
	mount({.maxPrograms = 2});
	auto const opened = openProgram();
	ASSERT_TRUE(opened);
	auto const& path = opened->path;
	EXPECT_EQ((Names{"1"}), list("ctx/1/prog"));
	EXPECT_EQ((Names{"source", "build", "log", "kernels"}), list(path));
	EXPECT_EQ((Names{"source", "build", "log", "kernels"}), listOneByOne(path));
	for (auto const& [name, kind, mode] :
		 {std::tuple{"", kasofs::NodeKind::Directory, 0555U}, std::tuple{"/source", kasofs::NodeKind::File, 0666U},
		  std::tuple{"/build", kasofs::NodeKind::File, 0666U}, std::tuple{"/log", kasofs::NodeKind::File, 0444U}}) {
		auto const node = find(path + name);
		ASSERT_TRUE(node) << name;
		EXPECT_EQ(kind, (*node).attributes.kind);
		EXPECT_EQ(mode, (*node).attributes.permissions.value);
	}
	EXPECT_EQ("programs: 1", lineOf("ctx/1", "programs"));
	EXPECT_EQ("ok 2\n", ask(*opened->ctl, "prog"));
	EXPECT_EQ("error ENOSPC max-programs-per-context\n", ask(*opened->ctl, "prog\n"));
	auto build = open(path + "/build", ReadWrite);
	auto text  = open(path + "/source", ReadWrite);
	EXPECT_EQ("ok\n", ask(*opened->ctl, "free-prog 1\n"));
	EXPECT_EQ((Names{"2"}), listOneByOne("ctx/1/prog"));
	EXPECT_EQ("ok 3\n", ask(*opened->ctl, "prog\n")) << "Numbers are not used again";
	EXPECT_EQ("error ENOENT there is no such program\n", ask(*opened->ctl, "free-prog 1\n"));
	EXPECT_EQ(ENOENT, errorOf(find(path)));
	EXPECT_EQ(ENOENT, errorOf(find("ctx/1/prog/0"))) << "That of the backend has no files";
	EXPECT_EQ(ENOENT, errorOf(find("ctx/1/prog/02")));

	// Files that were opened before
	EXPECT_EQ(ENOENT, send(*(*text).share(WriteOnly), "x"));
	EXPECT_EQ(0, send(*(*build).share(WriteOnly), "format=opencl-c\n"));
	EXPECT_EQ("error ENOENT there is no such program\n", take(*build));
	EXPECT_EQ("ok\n", ask(*opened->ctl, "destroy\n"));
	EXPECT_EQ(ECANCELED, send(*(*text).share(WriteOnly), "x"));
}


TEST_F(TestProgram, hasASource) {
	beginHonest();
	mount();
	auto const opened = openProgram();
	ASSERT_TRUE(opened);
	auto const& path = opened->path;
	EXPECT_EQ("", source(path));
	EXPECT_EQ(0, write(path + "/source", VecAdd));
	EXPECT_EQ(VecAdd, source(path));
	EXPECT_EQ(VecAdd.size(), sizeOf(path));
	EXPECT_EQ(0, write(path + "/source", "short"));
	EXPECT_EQ("short", source(path)) << "What is longer is gone";
	EXPECT_EQ(0, write(path + "/source", "S", false));
	EXPECT_EQ("Short", source(path));

	// With a hole, and larger than a place of the shared memory
	auto const large = std::string(2'500'000, 'a') + 'b';
	auto	   file	 = open(path + "/source", WriteOnly);
	auto const to	 = (*file).share(WriteOnly);
	EXPECT_EQ(0, send(*to, large, 10));
	EXPECT_EQ((std::string{"Short\0\0\0\0\0", 10} + large), source(path));
	EXPECT_EQ(EFBIG, send(*to, "ab", GpuContext::MaxSource - 1));
	EXPECT_EQ(EFBIG, send(*to, "a", ~uint64{0}));
	EXPECT_EQ(0, send(*to, "a", GpuContext::MaxSource - 1));
	EXPECT_EQ(GpuContext::MaxSource, sizeOf(path));

	// All sources together
	for (auto i = 2; i <= 5; ++i) {
		ASSERT_EQ("ok " + std::to_string(i) + "\n", ask(*opened->ctl, "prog\n"));
		auto other = open("ctx/1/prog/" + std::to_string(i) + "/source", WriteOnly);
		EXPECT_EQ(i < 5 ? 0 : ENOMEM, send(*(*other).share(WriteOnly), "a", GpuContext::MaxSource - 1));
	}
	EXPECT_EQ(0, write(path + "/source", "")) << "Now there is room";
	EXPECT_EQ(0, write("ctx/1/prog/5/source", "abc"));
	auto	   last	  = open("ctx/1/prog/5/source", WriteOnly);
	auto const toLast = (*last).share(WriteOnly);
	EXPECT_EQ(0, write(path + "/source", "a"));
	EXPECT_EQ(ENOMEM, send(*toLast, "a", GpuContext::MaxSource - 1));
	EXPECT_EQ("ok\n", ask(*opened->ctl, "free-prog 2\n"));
	EXPECT_EQ(0, send(*toLast, "a", GpuContext::MaxSource - 1));
}


TEST_F(TestProgram, isBuiltAndRuns) {
	beginHonest();
	mount();
	auto const opened = openProgram();
	ASSERT_TRUE(opened);
	auto const& path = opened->path;
	EXPECT_EQ("state: unbuilt\n", textOf(path + "/build"));
	EXPECT_EQ("error EINVAL the program is not built\n", ask(*opened->queue, "dispatch 1 vec_add 1\n"));
	ASSERT_EQ(0, write(path + "/source", VecAdd));
	EXPECT_EQ(0, write(path + "/build", "format=opencl-c\n"));
	EXPECT_EQ("state: ready\nformat: opencl-c\nkernels: vec_add\n", textOf(path + "/build"));
	EXPECT_EQ("kernel vec_add: 3 arguments\n", textOf(path + "/log"));

	// Any change makes it another one: a part that is written, and what only empties it
	EXPECT_EQ(0, write(path + "/source", "/", false));
	EXPECT_EQ("state: unbuilt\n", textOf(path + "/build"));
	EXPECT_EQ(0, write(path + "/build", "format=opencl-c\n"));
	EXPECT_TRUE(open(path + "/source", WriteOnly, true));
	EXPECT_EQ("state: unbuilt\n", textOf(path + "/build"));
	ASSERT_EQ(0, write(path + "/source", VecAdd));
	EXPECT_EQ(0, write(path + "/build", "format=opencl-c\n"));

	auto& gpu = *opened->ctl;
	for (auto i = 1; i <= 3; ++i) {
		ASSERT_EQ("ok " + std::to_string(i) + "\n", ask(gpu, "alloc 8\n"));
	}
	auto const values = std::array{1.5F, 2.5F};
	for (auto const* const name : {"ctx/1/mem/1", "ctx/1/mem/2"}) {
		ASSERT_EQ(0, write(name, {reinterpret_cast<char const*>(values.data()), 8}));
	}
	EXPECT_EQ("ok 1\n", ask(*opened->queue, "dispatch 1 vec_add 2 --args buf:1 buf:2 buf:3\n"));
	EXPECT_EQ("error ENOENT there is no such kernel\n", ask(*opened->queue, "dispatch 1 fill 2 --args buf:3 u32:1\n"))
		<< "It is not in this program";
	EXPECT_EQ("error ENOENT there is no such buffer\n",
			  ask(*opened->queue, "dispatch 1 vec_add 2 --args buf:1 buf:2 buf:4\n"));
	EXPECT_EQ("error ENOENT there is no such program\n", ask(*opened->queue, "dispatch 2 vec_add 2\n"));
	auto result = open("ctx/1/mem/3");
	EXPECT_TRUE(becomesTrue([&]() {
		auto found = std::array{0.F, 0.F};
		EXPECT_TRUE((*(*result).share(ReadOnly))->read(0, wrapMemory(found.data(), 8)));
		return found == std::array{3.F, 5.F};
	}));

	// A command that was accepted keeps its program
	ASSERT_EQ(0,
			  write(path + "/source", "kernel void sleep_ms(uint t) {} kernel void fill(global uint* a, uint b) {}"));
	EXPECT_EQ("state: unbuilt\n", textOf(path + "/build")) << "The source is another one now";
	EXPECT_EQ(0, write(path + "/build", "format=opencl-c options=-cl-fast-relaxed-math -DX=1\n"));
	EXPECT_EQ("state: ready\nformat: opencl-c\nkernels: sleep_ms fill\n", textOf(path + "/build"));
	EXPECT_EQ("kernel: sleep_ms 1024 1 0 0 0 0 0\n"
			  "argument: private none none x0 uint\n"
			  "kernel: fill 1024 1 0 0 0 0 0\n"
			  "argument: global none none x0 uint*\n"
			  "argument: private none none x1 uint\n",
			  textOf(path + "/kernels"));
	EXPECT_EQ("ok 2\n", ask(*opened->queue, "dispatch 1 sleep_ms 1 --args u32:100\n"));
	EXPECT_EQ("ok 3\n", ask(*opened->queue, "dispatch 1 fill 2 --args buf:3 u32:0\n"));
	EXPECT_EQ("ok\n", ask(gpu, "free-prog 1\n"));
	EXPECT_TRUE(becomesTrue([&]() {
		auto found = std::array{1.F, 1.F};
		EXPECT_TRUE((*(*result).share(ReadOnly))->read(0, wrapMemory(found.data(), 8)));
		return found == std::array{0.F, 0.F};
	}));
}


TEST_F(TestProgram, saysWhyItCanNotBeBuilt) {
	beginHonest();
	mount();
	auto const opened = openProgram();
	ASSERT_TRUE(opened);
	auto const& path  = opened->path;
	auto const	build = [&](std::string_view text, std::string_view how = "format=opencl-c") {
		EXPECT_EQ(0, write(path + "/source", text));
		return write(path + "/build", how);
	};
	EXPECT_EQ(EINVAL, build(""));
	EXPECT_EQ("error: there is no kernel\n", textOf(path + "/log"));
	EXPECT_EQ("last-error: EINVAL the compiler has refused it, see log", lineOf("ctx/1", "last-error"));
	EXPECT_EQ(EINVAL, build("kernel void other()"));
	EXPECT_EQ("error: the mock has no kernel 'other'\n", textOf(path + "/log"));
	EXPECT_EQ("state: failed\n", textOf(path + "/build"));
	EXPECT_EQ("error EINVAL the program is not built\n", ask(*opened->queue, "dispatch 1 hang 1\n"));
	EXPECT_EQ(EINVAL, build("kernel void hang()\n#error \"No\"\n"));
	EXPECT_EQ("error: #error \"No\"\nkernel hang: 0 arguments\n", textOf(path + "/log"));
	EXPECT_EQ(EINVAL, build("kernel void hang()", "format=spirv"));
	EXPECT_EQ(EINVAL, build("/* kernel void hang() */"));
	EXPECT_EQ(0, build("/**//*/*/kernel/**/void  // \n hang(")) << textOf(path + "/log");

	// With a reply
	auto	   file	   = open(path + "/build", ReadWrite);
	auto const content = *(*file).share(WriteOnly);
	auto&	   reader  = *file;
	EXPECT_EQ("state: ready\nformat: opencl-c\nkernels: hang\n", readAll(reader).first);
	for (auto const* const wrong : {"", "\n", "format", "format=", "format=opencl", "options=-w format=spirv",
									"format=spirv x", "format=spirv\nformat=spirv\n", "format=opencl-c option=1"}) {
		EXPECT_EQ(0, send(content, wrong));
		EXPECT_TRUE(take(reader).starts_with("error EINVAL ")) << wrong;
	}
	EXPECT_EQ("state: ready\nformat: opencl-c\nkernels: hang\n", textOf(path + "/build")) << "Nothing was built";
	EXPECT_EQ(0, send(content, "format=opencl-c"));
	EXPECT_EQ("ok\n", take(reader));
	EXPECT_EQ(0, write(path + "/source", ""));
	EXPECT_EQ(0, send(content, "format=opencl-c"));
	EXPECT_EQ("error EINVAL the compiler has refused it, see log\n", take(reader));
	EXPECT_EQ(0, send(content, "format=opencl-c options=" + std::string(3000, 'x')));
	EXPECT_EQ("error EINVAL the command is too long\n", take(reader));
}


TEST_F(TestProgram, isBuiltWhileOthersGoOn) {
	beginHonest();
	mount();
	auto const opened = openProgram();
	ASSERT_TRUE(opened);
	auto const& path = opened->path;
	ASSERT_EQ(0, write(path + "/source", "kernel void fill("));
	ASSERT_EQ("ok 2\n", ask(*opened->ctl, "prog\n"));
	ASSERT_EQ("ok 1\n", ask(*opened->ctl, "alloc 4\n"));
	auto	   source = open(path + "/source", WriteOnly);
	auto	   build  = open(path + "/build", ReadWrite);
	auto const shared = *(*build).share(WriteOnly);  // Only this thread may use the files
	auto const began  = Clock::now();
	auto	   result = -1;
	auto	   thread = std::thread{[&]() noexcept { result = send(shared, "format=opencl-c options=-mock-sleep\n"); }};
	EXPECT_TRUE(becomesTrue([&]() { return textOf(path + "/build") == "state: building\n"; }));
	EXPECT_EQ("error EBUSY the program is being built\n", ask(*opened->ctl, "free-prog 1\n"));
	EXPECT_EQ(EBUSY, send(*(*source).share(WriteOnly), "x"));
	EXPECT_EQ(EBUSY, errorOf(open(path + "/source", WriteOnly, true)));
	EXPECT_EQ(EBUSY, write(path + "/build", "format=opencl-c"));
	EXPECT_EQ("error EINVAL the program is not built\n", ask(*opened->queue, "dispatch 1 fill 1 --args buf:1 u32:1\n"));
	EXPECT_EQ("ok 1\n", ask(*opened->queue, "dispatch 0 fill 1 --args buf:1 u32:1\n"));
	EXPECT_EQ(0, write("ctx/1/mem/1", "abcd"));
	EXPECT_EQ(0, write("ctx/1/prog/2/source", "kernel void hang("));
	EXPECT_EQ("ok\n", ask(*opened->ctl, "free 1\n"));
	EXPECT_GT(400ms, Clock::now() - began) << "Something has waited for the compiler";
	thread.join();
	EXPECT_EQ(0, result);
	EXPECT_LE(500ms, Clock::now() - began);
	EXPECT_EQ("state: ready\nformat: opencl-c\nkernels: fill\n", textOf(path + "/build"));
}


/// Each has the time for itself, and the last one never ends.
TEST_F(TestProgram, hasALimitForItsBuild) {
	beginHonest({.request = 300ms, .command = 300ms, .build = 900ms});
	mount();
	auto const opened = openProgram();
	ASSERT_TRUE(opened);
	auto const& path = opened->path;
	ASSERT_EQ(0, write(path + "/source", "kernel void fill("));
	ASSERT_EQ("ok 2\n", ask(*opened->ctl, "prog\n"));
	ASSERT_EQ("ok 3\n", ask(*opened->ctl, "prog\n"));
	ASSERT_EQ(0, write("ctx/1/prog/2/source", "kernel void fill("));
	auto results = std::array<int, 3>{-1, -1, -1};
	auto files	 = std::vector<Content>{};
	for (auto i = 1; i <= 3; ++i) {
		files.push_back(*(*open("ctx/1/prog/" + std::to_string(i) + "/build", WriteOnly)).share(WriteOnly));
	}
	runMany(3, [&](int i) {
		std::this_thread::sleep_for(i == 2 ? 750ms : i * 50ms);  // The last one only when the second is being built
		auto const index = static_cast<size_t>(i);
		results[index] =
			send(files[index], i < 2 ? "format=opencl-c options=-mock-sleep" : "format=opencl-c options=-mock-hang");
	});
	EXPECT_EQ((std::array{0, 0, EIO}), results);
	EXPECT_EQ("lost-reason: build-timeout", lineOf("ctx/1", "lost-reason"));
	EXPECT_EQ("error EIO build-timeout\n", ask(*opened->ctl, "prog\n"));
	EXPECT_EQ(EIO, write(path + "/source", "x"));
}


TEST_F(TestProgram, endsWithItsContext) {
	for (auto const* const how : {"destroy", "kill", "close"}) {
		SCOPED_TRACE(how);
		beginHonest();
		mount();
		auto opened = openProgram();
		ASSERT_TRUE(opened);
		ASSERT_EQ(0, write(opened->path + "/source", "kernel void fill("));
		auto const build  = *(*open(opened->path + "/build", WriteOnly)).share(WriteOnly);
		auto	   error  = 0;
		auto	   thread = std::thread{[&]() noexcept { error = send(build, "format=opencl-c options=-mock-hang"); }};
		EXPECT_TRUE(becomesTrue([&]() { return textOf(opened->path + "/build") == "state: building\n"; }));
		auto const name = std::string_view{how};
		if (name == "destroy") {
			EXPECT_EQ("ok\n", ask(*opened->ctl, "destroy\n"));
		} else if (name == "kill") {
			ASSERT_EQ(0, ::kill(processes.lastStarted, SIGKILL));
		} else {
			opened.reset();
		}
		thread.join();
		EXPECT_EQ(name == "kill" ? EIO : ECANCELED, error);
		opened.reset();
		EXPECT_TRUE(isEmpty());
	}
}


/// The worker runs a compiler on what clients send. Nothing that it says may harm the daemon.
TEST_F(TestProgram, doesNotTrustTheWorker) {
	for (auto const* const fault : {"builds-other-flag", "builds-long-log", "builds-long-kernels",
									"builds-long-details", "builds-odd-names", "builds-refuses"}) {
		SCOPED_TRACE(fault);
		begin(LYING_WORKER);
		mount({.backend = fault});
		auto const opened = openProgram();
		ASSERT_TRUE(opened);
		auto const name	 = std::string_view{fault};
		auto const error = write(opened->path + "/build", "format=opencl-c");
		if (name == "builds-odd-names") {
			EXPECT_EQ(0, error);
			EXPECT_EQ("state: ready\nformat: opencl-c\nkernels: a?b??c\n", textOf(opened->path + "/build"));
			EXPECT_EQ(std::string("a\0b", 3), textOf(opened->path + "/log"));
			EXPECT_EQ("d", textOf(opened->path + "/kernels"));
		} else if (name == "builds-refuses") {
			EXPECT_EQ(ENOMEM, error);
			EXPECT_EQ("state: failed\n", textOf(opened->path + "/build"));
			EXPECT_EQ("state: active", lineOf("ctx/1", "state"));
		} else {
			EXPECT_EQ(EIO, error);
			EXPECT_EQ("lost-reason: protocol", lineOf("ctx/1", "lost-reason"));
		}
	}
}


/// All at once, in any order. Only what is said to be ready may run.
TEST_F(TestProgram, isUsedByManyThreads) {
	beginHonest();
	mount();
	auto const opened = openProgram();
	ASSERT_TRUE(opened);
	auto files = std::vector<std::array<Content, 3>>{};
	for (auto i = 1; i <= 4; ++i) {
		if (i > 1) {
			ASSERT_EQ("ok " + std::to_string(i) + "\n", ask(*opened->ctl, "prog\n"));
		}
		auto const path = "ctx/1/prog/" + std::to_string(i);
		files.push_back({*(*open(path + "/source", WriteOnly)).share(WriteOnly),
						 *(*open(path + "/build", WriteOnly)).share(WriteOnly),
						 *(*open("ctx/1/queue/0/ctl", WriteOnly)).share(WriteOnly)});
	}
	auto accepted = std::atomic<int>{0};
	runMany(8, [&](int t) {
		auto random = std::minstd_rand{static_cast<uint32>(t + 1)};
		for (auto i = 0; i < 400; ++i) {
			auto const	program = random() % files.size();
			auto const& file	= files[program];
			auto const	what	= random() % 4;
			auto const	error =
				what == 0	? send(file[0], "kernel void sleep_ms(")
				: what == 1 ? send(file[1], "format=opencl-c")
				: what == 2 ? send(file[2], "reset")
							: send(file[2], "dispatch " + std::to_string(program + 1) + " sleep_ms 1 --args u32:0\n");
			accepted += what == 3 && error == 0 ? 1 : 0;
			EXPECT_TRUE(error == 0 || error == EBUSY || error == EINVAL || error == ECANCELED) << error;
		}
	});
	EXPECT_LT(20, accepted) << "This tested little";
	EXPECT_EQ("state: active", lineOf("ctx/1", "state"));
}
