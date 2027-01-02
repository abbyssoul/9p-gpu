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
 * Multiply two matrices on a GPU of another computer, with nothing but files, and compare the result
 *	@file		examples/sgemm.cpp
 *	@brief		c++ -std=c++20 -O2 sgemm.cpp -o sgemm && ./sgemm /mnt/gpu0 1024
 ******************************************************************************/
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <unistd.h>


namespace {

constexpr auto Source = std::string_view{R"(
kernel void sgemm(global const float* a, global const float* b, global float* c, uint n) {
	size_t row = get_global_id(0), column = get_global_id(1);
	float sum = 0;
	for (uint i = 0; i < n; ++i) { sum += a[row * n + i] * b[i * n + column]; }
	c[row * n + column] = sum;
}
)"};

/// An open file, from its beginning on. Answers of "ctl" come one after the other, so positions matter.
class File final {
public:
	File(std::string const& path, int flags)
		: _path{path}
		, _descriptor{::open(path.c_str(), flags | O_CLOEXEC)} {
		check(_descriptor);
	}
	~File() { ::close(_descriptor); }

	File(File const&)			  = delete;
	File& operator= (File const&) = delete;

	void write(void const* data, size_t size) const {
		auto const* const from = static_cast<char const*>(data);
		for (auto done = size_t{0}; done < size;) {
			done += static_cast<size_t>(check(::write(_descriptor, from + done, size - done)));
		}
	}

	void read(void* dest, size_t size) const {
		auto* const to = static_cast<char*>(dest);
		for (auto done = size_t{0}; done < size;) {
			auto const count = check(::read(_descriptor, to + done, size - done));
			if (count == 0) {
				throw std::runtime_error{_path + " is too short"};
			}
			done += static_cast<size_t>(count);
		}
	}

	std::string readText() const {
		auto text = std::string(65536, '\0');
		text.resize(static_cast<size_t>(check(::read(_descriptor, text.data(), text.size()))));
		return text.substr(0, text.find_last_not_of('\n') + 1);
	}

	/// For "ctl". The answer is for whoever has asked with the same open file. @return What is behind "ok"
	std::string ask(std::string const& command) const {
		write((command + '\n').data(), command.size() + 1);
		auto const answer = readText();
		if (!answer.starts_with("ok")) {
			throw std::runtime_error{command + ": " + answer};
		}
		return answer.size() > 3 ? answer.substr(3) : std::string{};
	}

	/// Wait until it is done.
	void sync() const { check(::fsync(_descriptor)); }

private:
	template <typename T>
	T check(T result) const {
		if (result < 0) {
			throw std::system_error{errno, std::generic_category(), _path};
		}
		return result;
	}

	std::string const _path;
	int const		  _descriptor;
};


/// Small whole numbers: sums of them are exact, so the GPU has to give the very same bytes.
std::vector<float>
randomMatrix(size_t n, unsigned seed) {
	auto random = std::mt19937{seed};
	auto result = std::vector<float>(n * n);
	std::ranges::generate(result, [&]() { return static_cast<float>(random() % 17) - 8; });
	return result;
}

std::vector<float>
multiplyHere(std::vector<float> const& a, std::vector<float> const& b, size_t n) {
	auto result = std::vector<float>(n * n);
	for (auto row = size_t{0}; row < n; ++row) {
		for (auto i = size_t{0}; i < n; ++i) {
			for (auto column = size_t{0}; column < n; ++column) {
				result[row * n + column] += a[row * n + i] * b[i * n + column];
			}
		}
	}
	return result;
}

std::vector<float>
multiplyThere(std::string const& gpu, std::vector<float> const& a, std::vector<float> const& b, size_t n) {
	// A process on the other computer, with its own memory on the GPU. It ends when this file is closed
	auto const clone   = File{gpu + "/clone", O_RDONLY};
	auto const context = gpu + "/ctx/" + clone.readText();
	auto const ctl	   = File{context + "/ctl", O_RDWR};
	auto const bytes   = n * n * sizeof(float);

	auto const makeBuffer = [&]() { return ctl.ask("alloc " + std::to_string(bytes)); };
	auto const first	  = makeBuffer();
	auto const second	  = makeBuffer();
	auto const product	  = makeBuffer();
	File{context + "/mem/" + first, O_WRONLY}.write(a.data(), bytes);
	File{context + "/mem/" + second, O_WRONLY}.write(b.data(), bytes);

	auto const program = ctl.ask("prog");
	auto const files   = context + "/prog/" + program;
	File{files + "/source", O_WRONLY | O_TRUNC}.write(Source.data(), Source.size());
	try {
		static_cast<void>(File{files + "/build", O_RDWR}.ask("format=opencl-c"));
	} catch (std::runtime_error const& e) {
		throw std::runtime_error{e.what() + ('\n' + File{files + "/log", O_RDONLY}.readText())};
	}

	auto const size	 = std::to_string(n);
	auto const queue = File{context + "/queue/0/ctl", O_RDWR};
	queue.ask("dispatch " + program + " sgemm " + size + ' ' + size + " --args buf:" + first + " buf:" + second +
			  " buf:" + product + " u32:" + size);
	File{context + "/queue/0/submit", O_WRONLY}.sync();  // Until all is done. It fails if the kernel did

	auto result = std::vector<float>(n * n);
	File{context + "/mem/" + product, O_RDONLY}.read(result.data(), bytes);
	return result;
}

}  // namespace


int
main(int argc, char const* const argv[]) {
	auto n = size_t{1024};
	if (argc == 3) {
		auto const text = std::string_view{argv[2]};
		std::from_chars(text.data(), text.data() + text.size(), n);
	}
	if (argc < 2 || argc > 3 || n == 0) {
		std::cerr << "usage: sgemm <where the GPU is mounted, such as /mnt/gpu0> [rows]\n";
		return EXIT_FAILURE;
	}
	try {
		auto const a	 = randomMatrix(n, 1);
		auto const b	 = randomMatrix(n, 2);
		auto const start = std::chrono::steady_clock::now();
		auto const c	 = multiplyThere(argv[1], a, b, n);
		auto const time	 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
		std::cout << n << " x " << n << ": " << time.count() << " ms\n";
		if (c != multiplyHere(a, b, n)) {
			std::cerr << "The result is wrong\n";
			return EXIT_FAILURE;
		}
		std::cout << "The result is right\n";
	} catch (std::exception const& e) {
		std::cerr << e.what() << '\n';
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
