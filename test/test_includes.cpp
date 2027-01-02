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
 * lib9pgpu-ocl: unit tests of files that programs include
 *	@file		test/test_includes.cpp
 ******************************************************************************/
#include "../lib/ocl/includes.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

using namespace ninepgpu::ocl;


namespace {

class TestIncludes : public ::testing::Test {
public:
	TestIncludes() {
		auto name = (std::filesystem::temp_directory_path() / "9p-gpu-XXXXXX").string();
		directory = ::mkdtemp(name.data());
		std::filesystem::create_directory(directory / "a b");
	}
	~TestIncludes() override { std::filesystem::remove_all(directory); }

	TestIncludes(TestIncludes const&)			  = delete;
	TestIncludes& operator= (TestIncludes const&) = delete;

	void write(std::string const& name, std::string const& text) const { std::ofstream{directory / name} << text; }

	/// Without the lines that say where others come from.
	std::string expand(std::string const& source, std::string const& options = {}, Headers const& headers = {}) const {
		auto const from	  = "-I '" + directory.string() + "' " + options;
		auto	   text	  = withIncludes(source, readOptions(from), headers);
		auto	   result = std::string{};
		while (!text.empty()) {
			auto const end = text.find('\n') + 1;
			if (!text.starts_with("#line ")) {
				result += text.substr(0, end);
			}
			text.erase(0, end);
		}
		return result;
	}

	std::filesystem::path directory{};
};


// cppcheck-suppress syntaxError ; it does not know this macro behind a class
TEST_F(TestIncludes, readsOptions) {
	auto const options = readOptions(" -I/a -I \"/b c\" -DX -D Y=2 -D 'Z=a b'  -cl-mad-enable -DQ=\\\"q.h\\\" ");
	EXPECT_EQ((std::vector<std::string>{"/a", "/b c"}), options.directories);
	EXPECT_EQ((std::map<std::string, std::string>{{"X", "1"}, {"Y", "2"}, {"Z", "a b"}, {"Q", "\"q.h\""}}),
			  options.macros);
	EXPECT_EQ("-DX -D Y=2 -D 'Z=a b' -cl-mad-enable -DQ=\\\"q.h\\\"", options.rest);
	EXPECT_EQ("", readOptions("").rest);
	EXPECT_EQ("-D", readOptions("-I x -D").rest);
}


TEST_F(TestIncludes, putsFilesInPlace) {
	write("one.h", "#pragma once\none\n#include \"a b/two.h\"\n");
	write("a b/two.h", "two\n#include \"three.h\"\n");
	write("a b/three.h", "three");
	EXPECT_EQ("x\n#ifndef NINEPGPU_ONCE_0\n#define NINEPGPU_ONCE_0\n#pragma once\none\ntwo\nthree\n#endif\ny\n",
			  expand("x\n  #  include <one.h>  // why\ny\n"));
	EXPECT_EQ("three\n", expand("#include \"three.h\"", "-I \"" + (directory / "a b").string() + '"'));
	EXPECT_EQ("given\n", expand("#include \"one.h\"", "", {{"one.h", "given"}}));
	auto const text =
		withIncludes("x\n#include \"three.h\"\ny", readOptions("-I'" + (directory / "a b").string() + "'"));
	EXPECT_EQ("x\n#line 1 \"" + (directory / "a b").string() + "/three.h\"\nthree\n#line 3 \"<program>\"\ny\n", text);
}


/// As hashcat does it.
TEST_F(TestIncludes, understandsMacros) {
	write("one.h", "one\n");
	auto const path = "-D XS(x)=#x -D S(x)=XS(x) -D WHERE=" + directory.string();
	EXPECT_EQ("one\n", expand("#include S(WHERE/one.h)", path));
	EXPECT_EQ("one\n", expand("#include NAME", "-DNAME=\\\"one.h\\\""));
	EXPECT_EQ("#include OTHER\n", expand("#include OTHER", path));
}


TEST_F(TestIncludes, leavesTheRest) {
	write("one.h", "one\n");
	write("self.h", "#ifndef A\n#define A\n#include \"self.h\"\nself\n#endif\n");
	for (auto const* const same :
		 {"#include \"none.h\"\n", "/* a\n#include \"one.h\"\n*/\n", "// #include \"one.h\"\n", "#included \"one.h\"\n",
		  "#include\n", "#include \"\n", "\"/*\"\n", "#include \"a b\"\n", "#define include \"one.h\"\n"}) {
		EXPECT_EQ(same, expand(same));
	}
	EXPECT_EQ("s = \"/*\";\none\n", expand("s = \"/*\";\n#include \"one.h\"\n"));
	EXPECT_EQ("#ifndef A\n#define A\nself\n#endif\n", expand("#include \"self.h\"\n"));

	// 2^40 times the same, if nothing ends it
	for (auto i = 0; i < 40; ++i) {
		auto const next = "#include \"" + std::to_string(i + 1) + ".h\"\n";
		write(std::to_string(i) + ".h", next + next);
	}
	write("40.h", std::string(1000, ' '));
	auto const all = withIncludes("#include \"0.h\"\n", readOptions("-I " + directory.string()));
	EXPECT_LT(size_t{15} << 20, all.size());
	EXPECT_GT(size_t{17} << 20, all.size());
}

}  // namespace
