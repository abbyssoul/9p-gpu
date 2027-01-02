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
 * 9p-gpud unit tests: a context with its queue
 *	@file		test/queueFixture.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_TEST_QUEUEFIXTURE_HPP
#define GPUD_TEST_QUEUEFIXTURE_HPP

#include "gpuFsFixture.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <vector>


namespace gpud::test {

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
		return std::make_unique<Opened>(
			Opened{Solace::mv(context), Solace::mv(ctl), Solace::mv(queue), submit.moveResult()});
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
	int finish(File const& file, Waiting& waiting, std::chrono::milliseconds limit = std::chrono::seconds{5}) {
		auto const end = Clock::now() + limit;
		while (!waiting.isOver()) {
			auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now());
			if (left.count() <= 0 || !takeReady(file, left)) {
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
		return file ? errorOf(
						  (*(*file).share(WriteOnly))->write(0, Solace::wrapMemory(values.data(), values.size() * 4)))
					: errorOf(file);
	}

	template <typename T>
	std::vector<T> load(Opened const& context, int buffer, size_t count) {
		auto values = std::vector<T>(count);
		auto file	= open(context.context->path + "/mem/" + std::to_string(buffer), ReadWrite);
		auto read	= (*(*file).share(ReadOnly))->read(0, Solace::wrapMemory(values.data(), count * 4));
		EXPECT_TRUE(read && *read == count * 4);
		return values;
	}
};

constexpr auto Broken = "error ECANCELED the queue is broken, and needs a reset\n";

}  // End of namespace gpud::test
#endif  // GPUD_TEST_QUEUEFIXTURE_HPP
