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
 * 9p-gpud unit tests: configuration parser
 *	@file		test/test_config.cpp
 ******************************************************************************/
#include "config.hpp"

#include <apsio/server.hpp>

#include <gtest/gtest.h>

#include <sstream>
#include <string>

using namespace Solace;
using namespace gpud;


namespace {

constexpr StringLiteral Minimal{"listen: unix:/run/9p-gpu/socket\n"
								"share: gpu0 mock:0\n"
								"auth: local\n"};


std::string
describe(Problem const& problem) {
	auto text = std::ostringstream{};
	text << problem;
	return text.str();
}

void
expectProblem(StringView text, uint32 expectedLine, StringView expectedKey) {
	auto const parsed = parseConfig(text);
	ASSERT_FALSE(parsed) << "Expected configuration to be rejected:\n" << std::string{text.data(), text.size()};
	auto const& problem = parsed.getError();
	EXPECT_EQ(expectedLine, problem.line) << describe(problem);
	EXPECT_TRUE(problem.key.equals(expectedKey)) << describe(problem);
	EXPECT_FALSE(problem.reason.empty()) << describe(problem);
}

void
expectProblemWithMinimal(char const* extraLine, uint32 expectedLine, StringView expectedKey) {
	auto const text = std::string{Minimal.data(), Minimal.size()} + extraLine;
	expectProblem(StringView{text.data(), text.size()}, expectedLine, expectedKey);
}

}  // anonymous namespace


TEST(TestConfig, parsesMinimalValidConfigWithDefaults) {
	auto const parsed = parseConfig(Minimal);
	ASSERT_TRUE(parsed) << describe(parsed.getError());

	auto const& config = *parsed;
	ASSERT_EQ(1U, config.endpoints.size());
	EXPECT_EQ(kProtocolUnix, config.endpoints[0].protocol);
	EXPECT_TRUE(config.endpoints[0].address.equals("/run/9p-gpu/socket"));

	ASSERT_EQ(1U, config.shares.size());
	EXPECT_TRUE(config.shares[0].name.equals("gpu0"));
	EXPECT_TRUE(config.shares[0].backend.equals("mock"));
	EXPECT_EQ(0U, config.shares[0].device);

	EXPECT_TRUE(config.acceptsLocalUsers);
	EXPECT_EQ(16U, config.maxClients);
	EXPECT_EQ(512U, config.memoryMiB);
	EXPECT_FALSE(config.gpuThreads);
	EXPECT_FALSE(config.vramMiB);
	EXPECT_FALSE(config.vramPerContextMiB);
	EXPECT_EQ(16U, config.maxContexts);
	EXPECT_EQ(256U, config.maxBuffers);
	EXPECT_EQ(32U, config.stagingMiB);
	EXPECT_EQ(10000U, config.kernelTimeoutMs);
	EXPECT_TRUE(config.confinesWorkers);
	EXPECT_EQ(apsio::LogLevel::Info, config.logLevel);
}


TEST(TestConfig, parsesAllSupportedSettings) {
	auto const text = StringLiteral{"# Comment line\n"
									"\n"
									"listen: unix:/run/9p-gpu/a.sock\n"
									"listen: unix:/run/9p-gpu/b.sock  # trailing comment\n"
									"share: gpu0 mock:0\n"
									"share: gpu1 mock:1\n"
									"auth: local\n"
									"max-clients: 64\n"
									"memory-mib: 128\n"
									"gpu-threads: 8\n"
									"vram-mib: 1024\n"
									"vram-per-context-mib: 512\n"
									"max-contexts: 8\n"
									"max-buffers-per-context: 64\n"
									"max-programs-per-context: 5\n"
									"max-queues-per-context: 3\n"
									"build-timeout-ms: 3000\n"
									"staging-mib: 16\n"
									"kernel-timeout-ms: 2500\n"
									"log-level: debug\n"};

	auto const parsed = parseConfig(text);
	ASSERT_TRUE(parsed) << describe(parsed.getError());

	auto const& config = *parsed;
	EXPECT_EQ(2U, config.endpoints.size());
	ASSERT_EQ(2U, config.shares.size());
	EXPECT_EQ(1U, config.shares[1].device);
	EXPECT_EQ(64U, config.maxClients);
	EXPECT_EQ(128U, config.memoryMiB);
	ASSERT_TRUE(config.gpuThreads);
	EXPECT_EQ(8U, *config.gpuThreads);
	ASSERT_TRUE(config.vramMiB);
	EXPECT_EQ(1024U, *config.vramMiB);
	ASSERT_TRUE(config.vramPerContextMiB);
	EXPECT_EQ(512U, *config.vramPerContextMiB);
	EXPECT_EQ(8U, config.maxContexts);
	EXPECT_EQ(64U, config.maxBuffers);
	EXPECT_EQ(16U, config.stagingMiB);
	EXPECT_EQ(2500U, config.kernelTimeoutMs);
	EXPECT_EQ(apsio::LogLevel::Debug, config.logLevel);
}


TEST(TestConfig, parsesAllLogLevels) {
	struct Case {
		StringLiteral	name;
		apsio::LogLevel level;
	};
	constexpr Case Cases[] = {
		{"error", apsio::LogLevel::Failure},
		{"warning", apsio::LogLevel::Warning},
		{"info", apsio::LogLevel::Info},
		{"debug", apsio::LogLevel::Debug},
	};

	for (auto const& c : Cases) {
		auto const text	  = std::string{Minimal.data(), Minimal.size()} + "log-level: " + c.name.data() + "\n";
		auto const parsed = parseConfig(StringView{text.data(), text.size()});
		ASSERT_TRUE(parsed) << describe(parsed.getError());
		EXPECT_EQ(c.level, (*parsed).logLevel);
	}
}


TEST(TestConfig, acceptsSmallestAndLargestNumbers) {
	for (auto const count : {1, 256}) {
		auto const text = std::string{Minimal.data(), Minimal.size()} + "gpu-threads: " + std::to_string(count) + "\n";
		auto const parsed = parseConfig(StringView{text.data(), text.size()});
		ASSERT_TRUE(parsed) << describe(parsed.getError());
		ASSERT_TRUE((*parsed).gpuThreads);
		EXPECT_EQ(count, *(*parsed).gpuThreads);
	}

	auto const parsed = parseConfig("listen: unix:/run/s\nshare: gpu0 mock:255\nauth: local\n");
	ASSERT_TRUE(parsed) << describe(parsed.getError());
	EXPECT_EQ(255U, (*parsed).shares[0].device);
}


TEST(TestConfig, rejectsSocketsThatCanNotBeMade) {
	auto const withPath = [](size_t size) {
		return "listen: unix:/" + std::string(size - 1, 'x') + "\nshare: gpu0 mock:0\nauth: local\n";
	};
	auto const longest = withPath(107);
	auto const parsed  = parseConfig(StringView{longest.data(), longest.size()});
	EXPECT_TRUE(parsed) << describe(parsed.getError());

	auto const tooLong = withPath(108);
	expectProblem(StringView{tooLong.data(), tooLong.size()}, 1, "listen");

	expectProblem("listen: unix:/run/s\nlisten: unix:/run/t\nlisten: unix:/run/s\n", 3, "listen");
}


TEST(TestConfig, rejectsUnknownAndUnimplementedSettingsWithLineNumber) {
	for (StringLiteral const key : {
			 StringLiteral{"unknown-setting"},
			 StringLiteral{"telemetry"},
			 StringLiteral{"gateway-user"},
		 }) {
		auto const text = std::string{Minimal.data(), Minimal.size()} + "\n" + key.data() + ": 123\n";
		expectProblem(StringView{text.data(), text.size()}, 5, key);
	}
}


TEST(TestConfig, rejectsDuplicateNonRepeatableSettings) {
	for (StringLiteral const line : {
			 StringLiteral{"auth: local"},
			 StringLiteral{"max-clients: 8"},
			 StringLiteral{"memory-mib: 64"},
			 StringLiteral{"gpu-threads: 4"},
			 StringLiteral{"vram-mib: 4"},
			 StringLiteral{"max-contexts: 4"},
			 StringLiteral{"max-buffers-per-context: 4"},
			 StringLiteral{"staging-mib: 4"},
			 StringLiteral{"kernel-timeout-ms: 4000"},
			 StringLiteral{"log-level: warning"},
		 }) {
		auto const text	 = std::string{Minimal.data(), Minimal.size()} +
						   "max-clients: 16\nmemory-mib: 256\ngpu-threads: 8\nlog-level: info\nvram-mib: 8\n"
						   "max-contexts: 8\nmax-buffers-per-context: 8\nstaging-mib: 8\nkernel-timeout-ms: 8000\n" +
						   line.data() + "\n";
		auto const colon = StringView{line}.indexOf(':');
		ASSERT_TRUE(colon);
		expectProblem(StringView{text.data(), text.size()}, 13, StringView{line}.substring(0, *colon));
	}
}


TEST(TestConfig, rejectsMalformedSyntax) {
	auto const nulText = std::string{"listen: unix:/tmp/s\0\n", 21};
	expectProblem(StringView{nulText.data(), nulText.size()}, 0, "");

	expectProblem("\n: local\n", 2, "");
	expectProblem("listen: unix:/run/a\nshare:\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/a#b\nshare: gpu0 mock:0\nauth: local\n", 1, "listen");
	expectProblem("no_colon_on_this_line\nshare: gpu0 mock:0\nauth: local\n", 1, "");
}


TEST(TestConfig, rejectsUnsupportedAndInvalidEndpoints) {
	expectProblem("listen: tls:[::]\nshare: gpu0 mock:0\nauth: certificate\n", 1, "listen");
	expectProblem("listen: tls::5641\nshare: gpu0 mock:0\nauth: certificate\n", 1, "listen");
	expectProblem("listen: tls:[::]:5641\nlisten: tls:[::]:5641\n", 2, "listen");
	expectProblem("listen: tcp:127.0.0.1:5641\nshare: gpu0 mock:0\nauth: local\n", 1, "listen");
	expectProblem("listen: systemd\nshare: gpu0 mock:0\nauth: local\n", 1, "listen");
	expectProblem("listen: unix:relative/socket\nshare: gpu0 mock:0\nauth: local\n", 1, "listen");
	expectProblem("listen: unix:\nshare: gpu0 mock:0\nauth: local\n", 1, "listen");

	auto tooMany = std::string{"share: gpu0 mock:0\nauth: local\n"};
	for (uint32 i = 0; i <= Config::MaxEndpoints; ++i) {
		tooMany += "listen: unix:/run/s" + std::to_string(i) + "\n";
	}
	expectProblem(StringView{tooMany.data(), tooMany.size()}, 2 + Config::MaxEndpoints + 1, "listen");
}


TEST(TestConfig, rejectsUnsupportedAndInvalidShares) {
	expectProblem("listen: unix:/run/s\nshare: gpu0 cuda:0\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0 vulkan:0\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock0\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/s\nshare: a/b mock:0\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/s\nshare: .. mock:0\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0 extra\nauth: local\n", 2, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0\nshare: gpu0 mock:1\nauth: local\n", 3, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0\nshare: gpu1 mock:0\nauth: local\n", 3, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0\nshare: gpu1 mock:00\nauth: local\n", 3, "share");
	for (auto const* const device : {"banana", "-1", "+1", "0x1", "1:2", "1,2", "256", "99999999999"}) {
		auto const text = std::string{"listen: unix:/run/s\nshare: gpu0 mock:"} + device + "\nauth: local\n";
		expectProblem(StringView{text.data(), text.size()}, 2, "share");
	}
}


TEST(TestConfig, rejectsUnsupportedAuth) {
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0\nauth: certificate\n", 0, "auth");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0\nauth: gateway\n", 3, "auth");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0\nauth: local,\n", 3, "auth");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0\nauth: local, certificate\n", 0, "auth");
	expectProblem("listen: tls:[::]:5641\nshare: gpu0 mock:0\nauth: local\n", 0, "auth");
	expectProblem("listen: tls:[::]:5641\nshare: gpu0 mock:0\nauth: local, certificate\n", 0, "auth");
	expectProblem("listen: unix:/run/s\nlisten: tls:[::]:5641\nshare: gpu0 mock:0\nauth: certificate\n", 0, "auth");
}


TEST(TestConfig, parsesTls) {
	auto const parsed = parseConfig(
		"listen: unix:/run/s\nlisten: tls:[::]:5641\nlisten: tls:127.0.0.1:5641\nshare: gpu0 mock:0\n"
		"auth: local, certificate\ntls-certificate: /a\ntls-key: /b\ntls-user-ca: /c\ntls-user-domain: example.org\n"
		"tls-revoked: /d\ntls-pinned-keys: /e\ntls-kernel: no\nsend-threads: 0\nreserve-mib: 0\nworker-confinement: "
		"no\n");
	ASSERT_TRUE(parsed) << describe(parsed.getError());
	auto const& config = *parsed;
	EXPECT_EQ(3U, config.endpoints.size());
	EXPECT_EQ(apsio::kProtocolTLS, config.endpoints[1].protocol);
	EXPECT_TRUE(config.endpoints[1].service.equals("5641"));
	EXPECT_TRUE(config.acceptsLocalUsers);
	EXPECT_TRUE(config.acceptsCertificates);
	EXPECT_TRUE(config.tls.certificate.equals("/a"));
	EXPECT_TRUE(config.tls.key.equals("/b"));
	EXPECT_TRUE(config.tls.userAuthorities.equals("/c"));
	EXPECT_TRUE(config.tls.userDomain.equals("example.org"));
	EXPECT_TRUE(config.tls.revoked.equals("/d"));
	EXPECT_TRUE(config.tls.pinnedKeys.equals("/e"));
	ASSERT_TRUE(config.usesKernelTls);
	EXPECT_FALSE(*config.usesKernelTls);
	ASSERT_TRUE(config.sendThreads);
	EXPECT_EQ(0U, *config.sendThreads);
	ASSERT_TRUE(config.reserveMiB);
	EXPECT_EQ(0U, *config.reserveMiB);
	EXPECT_FALSE(config.confinesWorkers);
}


/// Nobody is to think that files protect a server that does not use them.
TEST(TestConfig, rejectsFilesOfTlsThatDoNotFit) {
	auto const with = [](std::string const& lines, uint32 line, StringView key) {
		auto const text = "listen: tls:[::]:5641\nshare: gpu0 mock:0\nauth: certificate\n" + lines;
		expectProblem(StringView{text.data(), text.size()}, line, key);
	};
	auto const files = std::string{"tls-certificate: /a\ntls-key: /b\n"};
	with("", 0, "tls-certificate");
	with("tls-certificate: /a\n", 0, "tls-key");
	with(files, 0, "tls-user-ca");
	with(files + "tls-user-ca: /c\n", 0, "tls-user-domain");
	with(files + "tls-pinned-keys: /c\ntls-user-domain: a\n", 0, "tls-user-domain");
	with(files + "tls-pinned-keys: /c\ntls-revoked: /d\n", 0, "tls-revoked");
	with("tls-key: b\n", 4, "tls-key");
	with("tls-kernel: maybe\n", 4, "tls-kernel");
	with("tls-key: /a\ntls-key: /b\n", 5, "tls-key");
	for (auto const* const line : {"tls-certificate: /a", "tls-user-domain: a", "tls-kernel: yes"}) {
		auto const colon = StringView{line}.indexOf(':');
		expectProblemWithMinimal(line, 0, StringView{line}.substring(0, *colon));
	}
}


TEST(TestConfig, rejectsInvalidNumbersAndLogLevels) {
	expectProblemWithMinimal("max-clients: 0\n", 4, "max-clients");
	expectProblemWithMinimal("max-clients: -1\n", 4, "max-clients");
	expectProblemWithMinimal("memory-mib: 15\n", 4, "memory-mib");
	expectProblemWithMinimal("memory-mib: 2000000\n", 4, "memory-mib");
	expectProblemWithMinimal("gpu-threads: 0\n", 4, "gpu-threads");  // The server's thread would wait for workers
	expectProblemWithMinimal("gpu-threads: 257\n", 4, "gpu-threads");
	expectProblemWithMinimal("gpu-threads: lots\n", 4, "gpu-threads");
	expectProblemWithMinimal("send-threads: 257\n", 4, "send-threads");
	expectProblemWithMinimal("reserve-mib: -1\n", 4, "reserve-mib");
	expectProblemWithMinimal("worker-confinement: maybe\n", 4, "worker-confinement");
	expectProblemWithMinimal("log-level: verbose\n", 4, "log-level");
}


TEST(TestConfig, limitsQuotas) {
	struct Quota {
		StringLiteral name;
		uint32		  smallest;
		uint32		  largest;
		uint32 (*read)(Config const&);
	};
	constexpr Quota Quotas[] = {
		{"vram-mib", 1, 16 * 1024 * 1024, [](Config const& config) { return config.vramMiB ? *config.vramMiB : 0; }},
		{"vram-per-context-mib", 1, 16 * 1024 * 1024,
		 [](Config const& config) { return config.vramPerContextMiB ? *config.vramPerContextMiB : 0; }},
		{"max-contexts", 1, 1024, [](Config const& config) { return config.maxContexts; }},
		{"max-programs-per-context", 1, 1024, [](Config const& config) { return config.maxPrograms; }},
		{"max-queues-per-context", 1, 64, [](Config const& config) { return config.maxQueues; }},
		{"build-timeout-ms", 100, 3600000, [](Config const& config) { return config.buildTimeoutMs; }},
		{"max-buffers-per-context", 1, 65536, [](Config const& config) { return config.maxBuffers; }},
		{"staging-mib", 1, 1024, [](Config const& config) { return config.stagingMiB; }},
		{"kernel-timeout-ms", 100, 3600000, [](Config const& config) { return config.kernelTimeoutMs; }},
	};
	for (auto const& quota : Quotas) {
		auto const lineWith = [&](std::string const& value) { return quota.name.data() + (": " + value + "\n"); };
		for (auto const number : {quota.smallest, quota.largest}) {
			auto const text	  = std::string{Minimal.data(), Minimal.size()} + lineWith(std::to_string(number));
			auto const parsed = parseConfig(StringView{text.data(), text.size()});
			ASSERT_TRUE(parsed) << describe(parsed.getError());
			EXPECT_EQ(number, quota.read(*parsed)) << quota.name.data();
		}
		for (auto const& value :
			 {std::string{"0"}, std::to_string(quota.smallest - 1), std::to_string(quota.largest + 1),
			  std::string{"-1"}, std::string{"4294967297"}, std::string{"1k"}, std::string{"1 2"}}) {
			expectProblemWithMinimal(lineWith(value).c_str(), 4, quota.name);
		}
	}
}


TEST(TestConfig, rejectsMissingRequiredSettings) {
	expectProblem("share: gpu0 mock:0\nauth: local\n", 0, "listen");
	expectProblem("listen: unix:/run/s\nauth: local\n", 0, "share");
	expectProblem("listen: unix:/run/s\nshare: gpu0 mock:0\n", 0, "auth");
}


TEST(TestConfig, formatsProblemWithAndWithoutLine) {
	EXPECT_EQ("line 3: 'auth': bad", describe(Problem{3, "auth", "bad"}));
	EXPECT_EQ("'listen': missing", describe(Problem{0, "listen", "missing"}));
	EXPECT_EQ("line 2: bad", describe(Problem{2, {}, "bad"}));
}
