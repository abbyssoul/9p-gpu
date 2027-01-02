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
 * 9p-gpud unit tests: to do commands, close files of a share, and end waits takes no memory
 *	@file		test/test_gpuFsAllocation.cpp
 ******************************************************************************/
#include "failingAllocations.hpp"
#include "gpuFs.hpp"

#include <kasofs/vfs.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <sys/wait.h>

using namespace Solace;
using namespace gpud;
using namespace gpud::test;
using namespace std::chrono_literals;


namespace {

struct Listener final : public kasofs::FileWait::Listener {
	void onReady() noexcept override { ++calls; }

	int calls{0};
};

/// What is given up: a context that is ready and one that is not, each with a wait.
int
run(Supervisor& supervisor) {
	constexpr auto Count = size_t{10};
	constexpr auto Me	 = kasofs::User{1000, 1000};

	auto vfs	= kasofs::Vfs{kasofs::User{0, 0}, kasofs::FilePermissions{0755}};
	auto driver = GpuFS::make(
		supervisor,
		{.backend = "mock", .memory = {.total = 1000, .largestBuffer = 1000}, .vramLimit = 1000, .owner = Me});
	auto const fsId	   = vfs.registerFilesystem(driver.moveResult());
	auto const mounted = vfs.mount(vfs.rootId(), "gpu0", *fsId);
	auto const entry   = vfs.lookup(*mounted, "clone");
	if (!entry) {
		std::cerr << "There is no clone\n";
		return 1;
	}

	auto listener = Listener{};
	auto files	  = std::vector<kasofs::File>{};
	auto waits	  = std::vector<std::unique_ptr<kasofs::FileWait>>{};
	for (auto i = size_t{0}; i < Count; ++i) {
		auto opening = vfs.beginOpen(Me, (*entry).nodeId, kasofs::Permissions{kasofs::Permissions::READ});
		opening.run();
		auto file = std::move(opening).finish();
		if (!file) {
			std::cerr << "Can not open: " << file.getError().value() << '\n';
			return 1;
		}
		files.push_back(file.moveResult());
		waits.push_back(files.back().wait(kasofs::WaitKind::Data).moveResult());
	}

	auto ctl = [&]() {  // Of one that is ready
		while (!*files[0].readAtOnce(0, {})) {
			std::this_thread::sleep_for(1ms);
		}
		auto const contexts = vfs.lookup(*mounted, "ctx");
		auto const first	= vfs.lookup((*contexts).nodeId, "1");
		auto const node		= vfs.lookup((*first).nodeId, "ctl");
		return vfs.open(Me, (*node).nodeId,
						kasofs::Permissions{kasofs::Permissions::READ | kasofs::Permissions::WRITE});
	}();
	auto mem = [&]() {
		auto const command	= std::string_view{"alloc 100"};
		auto const made		= (*(*ctl).share(kasofs::Permissions{kasofs::Permissions::WRITE}))
								  ->write(0, wrapMemory(command.data(), command.size()));
		auto const contexts = vfs.lookup(*mounted, "ctx");
		auto const first	= vfs.lookup((*contexts).nodeId, "1");
		auto const buffers	= vfs.lookup((*first).nodeId, "mem");
		auto const node		= vfs.lookup((*buffers).nodeId, "1");
		return vfs.open(Me, (*node).nodeId,
						kasofs::Permissions{kasofs::Permissions::READ | kasofs::Permissions::WRITE});
	}();
	auto const openInQueue = [&](char const* name, kasofs::Permissions mode) {
		auto const contexts = vfs.lookup(*mounted, "ctx");
		auto const first	= vfs.lookup((*contexts).nodeId, "1");
		auto const queues	= vfs.lookup((*first).nodeId, "queue");
		auto const queue	= vfs.lookup((*queues).nodeId, "0");
		auto const node		= vfs.lookup((*queue).nodeId, StringView{name, static_cast<uint16>(std::strlen(name))});
		return vfs.open(Me, (*node).nodeId, mode);
	};
	auto const writes = kasofs::Permissions{kasofs::Permissions::WRITE};
	auto	   queue  = openInQueue("ctl", kasofs::Permissions{kasofs::Permissions::READ | kasofs::Permissions::WRITE});
	auto	   silent = openInQueue("ctl", writes);
	auto	   submit = openInQueue("submit", writes);
	auto	   dispatches = (*queue).share(writes).moveResult();
	auto	   unheard	  = (*silent).share(writes).moveResult();
	auto	   done		  = Listener{};
	auto	   syncs	  = std::vector<std::unique_ptr<kasofs::FileWait>>{};
	for (auto i = 0; i < 4; ++i) {
		syncs.push_back((*submit).wait(kasofs::WaitKind::Sync).moveResult());
	}
	auto bytes	 = (*mem).share(kasofs::Permissions{kasofs::Permissions::WRITE}).moveResult();
	auto content = (*ctl).share(kasofs::Permissions{kasofs::Permissions::WRITE}).moveResult();

	failsAllocations  = true;
	auto const canNot = cannotAllocate();  // Or this would test nothing
	failures		  = 0;
	auto	   wrong  = 0;
	auto	   data	  = std::array<char, 101>{"abc"};
	auto const view	  = [&](size_t size) { return wrapMemory(data.data(), size); };
	wrong += !bytes->write(97, view(3)) || bytes->write(0, view(101)) || bytes->write(100, view(1));
	data[0] = 'x';
	wrong += !bytes->read(97, view(100)) || data[0] != 'a' || !bytes->sync();
	auto const ask = [&](char const* command, std::string_view expected) {
		auto	   reply   = std::array<char, 100>{};
		auto const written = content->write(0, wrapMemory(command, std::strlen(command)));
		auto const read	   = (*ctl).readAtOnce(0, wrapMemory(reply.data(), reply.size()));
		wrong += !written || !read || std::string_view{reply.data()} != expected;
	};
	// To submit something allocates, and only fails if that does. It is not for the thread of the server
	auto const dispatch = [&](auto const& file, char const* command) {
		failsAllocations  = false;
		auto const isDone = file->write(0, wrapMemory(command, std::strlen(command))).isOk();
		failsAllocations  = true;
		return isDone;
	};
	auto const waitForSyncs = [&](int count) {
		auto const limit = std::chrono::steady_clock::now() + 5s;
		while (done.calls < count && std::chrono::steady_clock::now() < limit) {
			vfs.takeReady();
			std::this_thread::sleep_for(1ms);
		}
		wrong += done.calls != count;
	};
	// One wait ends with its command, one is given up, one ends with the context, and one begins after that
	wrong += !dispatch(dispatches, "dispatch 0 sleep_ms 1 --args u32:20\n");
	wrong += !dispatch(dispatches, "dispatch 0 fill 25 --args buf:1 u32:1\n");
	syncs[0]->start(done);
	waitForSyncs(1);
	wrong += !syncs[0]->take();
	wrong += dispatch(unheard, "dispatch 0 nothing 1\n") || dispatch(unheard, "dispatch 0 nothing 1\n") ||
			 !dispatch(dispatches, "reset\n") || !dispatch(dispatches, "nonsense\n");
	ask("free 1\n", "ok\n");
	ask("alloc 500\n", "ok 2\n");
	ask("alloc 501\n", "error ENOMEM vram-mib\n");
	ask("free 2\n", "ok\n");
	ask("nonsense\n", "error EINVAL there is no such command\n");
	wrong += !dispatch(dispatches, "dispatch 0 hang 1\n");
	syncs[1]->start(done);
	syncs[2]->start(done);
	syncs[1].reset();
	ask("destroy\n", "ok\n");
	ask("alloc 1\n", "error ECANCELED closed\n");
	waitForSyncs(2);
	syncs[3]->start(done);
	waitForSyncs(3);
	wrong += syncs[2]->take() || syncs[3]->take() || dispatch(unheard, "reset\n");
	syncs.clear();
	dispatches.reset();
	unheard.reset();
	{ auto const closed = std::array{queue.moveResult(), silent.moveResult(), submit.moveResult()}; }
	wrong += bool{bytes->read(0, view(1))};
	bytes.reset();
	{ auto const closed = mem.moveResult(); }
	content.reset();
	{ auto const closed = ctl.moveResult(); }
	for (auto const& wait : waits) {
		wait->start(listener);
	}
	for (auto i = size_t{0}; i < Count / 2; ++i) {  // Some while they start, and some later
		waits[i].reset();
		auto const closed = kasofs::File{mv(files[i])};
	}
	auto const end = std::chrono::steady_clock::now() + 5s;
	while (listener.calls < static_cast<int>(Count / 2) && std::chrono::steady_clock::now() < end) {
		vfs.takeReady();
		std::this_thread::sleep_for(1ms);
	}
	auto const calls = listener.calls;
	waits.clear();
	files.clear();
	auto areLeft = true;
	while (areLeft && std::chrono::steady_clock::now() < end) {
		auto info = siginfo_t{};
		areLeft	  = ::waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) == 0;
		std::this_thread::sleep_for(1ms);
	}
	failsAllocations = false;

	if (!canNot || failures != 0 || wrong != 0 || calls != static_cast<int>(Count / 2) || areLeft) {
		std::cerr << "Fails allocations: " << canNot << ", tried: " << failures << ", calls: " << calls
				  << ", wrong replies: " << wrong << ", processes left: " << areLeft << '\n';
		return 1;
	}

	return 0;
}

}  // anonymous namespace


int
main() {
	auto program = findWorkerProgram().then(openWorkerProgram);
	if (!program) {
		std::cerr << "There is no worker to test with\n";
		return 1;
	}
	auto processes	= WorkerProcesses{};
	auto supervisor = Supervisor::make(program.moveResult(), {}, processes, nullptr);

	return run(**supervisor);
}
