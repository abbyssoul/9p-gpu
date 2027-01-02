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
 * 9p-gpud unit tests: daemon startup checks
 *	@file		test/test_daemon.cpp
 ******************************************************************************/
#include "daemon.hpp"

#include <gtest/gtest.h>

#include <unistd.h>

using namespace Solace;
using namespace gpud;


namespace {

constexpr StringLiteral ValidConfig{"listen: unix:/tmp/9p-gpud-unit-test-unused.sock\n"
									"share: gpu0 mock:0\n"
									"auth: local\n"};

/// The mock device has 8 GiB
constexpr StringLiteral AllOfTheMemory{"listen: unix:/tmp/9p-gpud-unit-test-unused.sock\n"
									   "share: gpu0 mock:0\n"
									   "auth: local\n"
									   "vram-mib: 8192\n"};
constexpr StringLiteral TooMuchMemory{"listen: unix:/tmp/9p-gpud-unit-test-unused.sock\n"
									  "share: gpu0 mock:0\n"
									  "auth: local\n"
									  "vram-mib: 8193\n"};

}  // anonymous namespace


TEST(TestDaemon, checkModeSucceedsForUnprivilegedUserWithoutBindingSocket) {
	if (::geteuid() == 0) {
		GTEST_SKIP() << "Running as root";
	}

	auto const parsed = parseConfig(ValidConfig);
	ASSERT_TRUE(parsed);

	auto	   log	   = Log{apsio::LogLevel::Failure};
	auto const checked = Daemon::make(*parsed, log, Daemon::Mode::Check);
	ASSERT_TRUE(checked);
	EXPECT_NE(nullptr, (*checked).get());
}


TEST(TestDaemon, refusesLimitThatLimitsNothing) {
	if (::geteuid() == 0) {
		GTEST_SKIP() << "Running as root";
	}

	auto log = Log{apsio::LogLevel::Failure};

	auto const possible = parseConfig(AllOfTheMemory);
	ASSERT_TRUE(possible);
	EXPECT_TRUE(Daemon::make(*possible, log, Daemon::Mode::Check));

	auto const tooMuch = parseConfig(TooMuchMemory);
	ASSERT_TRUE(tooMuch);
	EXPECT_FALSE(Daemon::make(*tooMuch, log, Daemon::Mode::Check));
}
