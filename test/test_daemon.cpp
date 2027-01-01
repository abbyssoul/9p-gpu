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

#include <solace/posixErrorDomain.hpp>

#include <unistd.h>

using namespace Solace;
using namespace gpud;


namespace {

constexpr StringLiteral ValidConfig{"listen: unix:/tmp/9p-gpud-unit-test-unused.sock\n"
									"share: gpu0 mock:0\n"
									"auth: local\n"};

}  // anonymous namespace


TEST(TestDaemon, refusesRootInCheckAndServeModes) {
	auto const parsed = parseConfig(ValidConfig);
	ASSERT_TRUE(parsed);

	auto log = Log{apsio::LogLevel::Failure};

	auto const checked = Daemon::make(*parsed, log, Daemon::Mode::Check, uid_t{0});
	ASSERT_FALSE(checked);
	EXPECT_EQ(makeError(GenericError::PERM, "user"), checked.getError());

	auto const served = Daemon::make(*parsed, log, Daemon::Mode::Serve, uid_t{0});
	ASSERT_FALSE(served);
	EXPECT_EQ(makeError(GenericError::PERM, "user"), served.getError());
}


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
