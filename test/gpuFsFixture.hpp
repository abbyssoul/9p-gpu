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
 * 9p-gpud unit tests: a share in a Vfs, used as libapsio does
 *	@file		test/gpuFsFixture.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_TEST_GPUFSFIXTURE_HPP
#define GPUD_TEST_GPUFSFIXTURE_HPP

#include "gpuFs.hpp"
#include "workersFixture.hpp"

#include <kasofs/vfs.hpp>

#include <algorithm>
#include <cerrno>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <poll.h>


namespace gpud::test {

constexpr auto Me		  = kasofs::User{1000, 1000};
constexpr auto ReadOnly	  = kasofs::Permissions{kasofs::Permissions::READ};
constexpr auto WriteOnly  = kasofs::Permissions{kasofs::Permissions::WRITE};
constexpr auto ReadWrite  = kasofs::Permissions{kasofs::Permissions::READ | kasofs::Permissions::WRITE};
constexpr auto SomeMemory = DeviceMemory{.total = 8 * GiB, .largestBuffer = 2 * GiB};

inline Solace::StringView
toView(std::string const& text) {
	return {text.data(), static_cast<Solace::StringView::size_type>(text.size())};
}

/// Learns that a wait is over.
struct Listener final : public kasofs::FileWait::Listener {
	void onReady() noexcept override { ++calls; }

	int calls{0};
};


class TestShare : public TestWorkers {
protected:
	using File	  = kasofs::File;
	using Opening = kasofs::Vfs::Operation<File>;

	/// What is found with a path.
	struct Node {
		kasofs::INode::Id id;
		kasofs::INode	  attributes;
	};

	void TearDown() override {
		vfs.reset();
		TestWorkers::TearDown();
	}

	void mount(GpuFS::Settings settings = {}) {
		settings.owner = Me;
		if (settings.backend.empty()) {
			settings.backend = "mock";
		}
		if (settings.vramLimit == 0) {
			settings.vramLimit = GiB;
		}
		settings.memory = SomeMemory;
		auto driver		= GpuFS::make(*supervisor, settings);
		ASSERT_TRUE(driver);
		vfs		= std::make_unique<kasofs::Vfs>(kasofs::User{0, 0}, kasofs::FilePermissions{0755});
		auto id = vfs->registerFilesystem(driver.moveResult());
		ASSERT_TRUE(id && vfs->mount(vfs->rootId(), "gpu0", *id));
	}

	/// @return Or the error.
	Result<Node> find(std::string const& path) const {
		auto parts = std::vector<std::string>{"gpu0"};
		for (auto const c : path) {
			if (c == '/') {
				parts.emplace_back();
			} else if (parts.size() == 1) {
				parts.emplace_back(1, c);
			} else {
				parts.back() += c;
			}
		}
		auto views = std::vector<Solace::StringView>{};
		for (auto const& part : parts) {
			views.push_back(toView(part));
		}
		auto last = kasofs::INode{0, Me, kasofs::FilePermissions{0}};
		auto entry =
			vfs->walk(Me, vfs->rootId(), views, [&](kasofs::Entry const&, kasofs::INode const& node) { last = node; });
		if (!entry) {
			return entry.moveError();
		}
		return Solace::Ok(Node{(*entry).nodeId, last});
	}

	Opening beginOpen(std::string const& path, kasofs::Permissions mode = ReadOnly, bool truncates = false) {
		auto const node = find(path);
		return node ? vfs->beginOpen(Me, (*node).id, mode, truncates)
					: Opening{Result<File>{Solace::Error{node.getError()}}};
	}

	Result<File> open(std::string const& path, kasofs::Permissions mode = ReadOnly, bool truncates = false) {
		auto opening = beginOpen(path, mode, truncates);
		opening.run();
		return std::move(opening).finish();
	}

	/// What a program reads until the end, or its error. A wait is an error too.
	static std::pair<std::string, int> readAll(File& file, size_t atOnce = 7) {
		auto text = std::string{};
		while (true) {
			auto	   part	 = std::string(atOnce, '?');
			auto const count = file.readAtOnce(text.size(), Solace::wrapMemory(part.data(), part.size()));
			if (!count) {
				return {text, count.getError().value()};
			}
			if (!*count) {
				return {text, EAGAIN};
			}
			if (**count == 0) {
				return {text, 0};
			}
			text += part.substr(0, **count);
		}
	}

	std::string textOf(std::string const& path) {
		auto file = open(path);
		return file ? readAll(*file).first : "error " + std::to_string(errorOf(file));
	}

	/// Whether the descriptor of the waits becomes readable. Then, listeners are called, as the server does.
	bool takeReady(File const& file, std::chrono::milliseconds limit = std::chrono::seconds{3}) {
		auto	   item	   = pollfd{.fd = file.readyDescriptor(), .events = POLLIN, .revents = 0};
		auto const isReady = ::poll(&item, 1, static_cast<int>(limit.count())) == 1;
		if (isReady) {
			vfs->takeReady();
		}
		return isReady;
	}

	/// Wait until the start of a context is over. @return Its number, or the error of the read.
	std::pair<std::string, int> readNumber(File& file) {
		auto listener = Listener{};
		auto wait	  = file.wait(kasofs::WaitKind::Data);
		if (!wait || !*wait) {
			return {"no wait", -1};
		}
		(*wait)->start(listener);
		while (listener.calls == 0) {
			if (!takeReady(file)) {
				return {"waited too long", -1};
			}
		}
		return (*wait)->take() ? readAll(file) : std::pair{std::string{"failed"}, -1};
	}

	/// A context that is ready. @return Its file, and the path of its directory.
	struct Cloned {
		File		file;
		std::string path;
	};

	std::unique_ptr<Cloned> clone() {
		auto file = open("clone");
		if (!file) {
			return {};
		}
		auto const [number, error] = readNumber(*file);
		if (error != 0 || number.empty()) {
			return {};
		}
		return std::make_unique<Cloned>(Cloned{file.moveResult(), "ctx/" + number.substr(0, number.size() - 1)});
	}

	std::vector<std::string> list(std::string const& path, Solace::uint64 offset = 0, size_t count = 1000) {
		auto	   names = std::vector<std::string>{};
		auto const dir	 = find(path);
		if (!dir) {
			return {"error " + std::to_string(errorOf(dir))};
		}
		auto const read = vfs->readDirectory(Me, (*dir).id, offset,
											 [&](kasofs::Entry const& entry, kasofs::INode const&, Solace::uint64) {
												 names.emplace_back(entry.name.data(), entry.name.size());
												 return names.size() < count;
											 });
		return read ? names : std::vector<std::string>{"error " + std::to_string(errorOf(read))};
	}

	/// Each read goes on where the one before it ended.
	std::vector<std::string> listOneByOne(std::string const& path) {
		auto names	= std::vector<std::string>{};
		auto offset = Solace::uint64{0};
		auto more	= true;
		while (more && names.size() < 100) {
			more = false;
			auto const read =
				vfs->readDirectory(Me, (*find(path)).id, offset,
								   [&](kasofs::Entry const& entry, kasofs::INode const&, Solace::uint64 next) {
									   names.emplace_back(entry.name.data(), entry.name.size());
									   offset = next;
									   more	  = true;
									   return false;
								   });
			EXPECT_TRUE(read);
		}
		return names;
	}

	/// No worker is left, and there is room for as many contexts as at first.
	static bool isEmpty() {
		return becomesTrue([]() {
			auto info = siginfo_t{};
			return ::waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) == -1 && errno == ECHILD;
		});
	}

	std::unique_ptr<kasofs::Vfs> vfs;
};


using Content = std::shared_ptr<kasofs::SharedContent>;

/// Write a command, as a thread of the server does. @return 0, or the error of the write.
inline int
send(Content const& content, std::string_view command, Solace::uint64 offset = 0) {
	auto const written = content->write(offset, Solace::wrapMemory(command.data(), command.size()));
	if (written) {
		EXPECT_EQ(command.size(), *written);
	}
	return errorOf(written);
}


/// Tests of files that take commands.
class TestCommands : public TestShare {
protected:
	/// An open "ctl", with what threads use of it.
	struct Ctl {
		File	file;
		Content content;
	};

	std::unique_ptr<Ctl> openCtl(std::string const& path, kasofs::Permissions mode = ReadWrite,
								 bool truncates = false) {
		auto file = open(path + "/ctl", mode, truncates);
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
	static std::string take(File& file, size_t atOnce = 300, Solace::uint64 offset = 0) {
		auto text = std::string{};
		while (true) {
			auto	   part	 = std::string(atOnce, '?');
			auto const count = file.readAtOnce(offset, Solace::wrapMemory(part.data(), part.size()));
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

}  // End of namespace gpud::test
#endif  // GPUD_TEST_GPUFSFIXTURE_HPP
