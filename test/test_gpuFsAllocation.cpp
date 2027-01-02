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
 * 9p-gpud unit tests: to close files of a share, and to end waits, takes no memory
 *	@file		test/test_gpuFsAllocation.cpp
 ******************************************************************************/
#include "failingAllocations.hpp"
#include "gpuFs.hpp"

#include <kasofs/vfs.hpp>

#include <chrono>
#include <iostream>
#include <memory>
#include <thread>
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

	failsAllocations  = true;
	auto const canNot = cannotAllocate();  // Or this would test nothing
	failures		  = 0;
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

	if (!canNot || failures != 0 || calls != static_cast<int>(Count / 2) || areLeft) {
		std::cerr << "Fails allocations: " << canNot << ", tried: " << failures << ", calls: " << calls
				  << ", processes left: " << areLeft << '\n';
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
