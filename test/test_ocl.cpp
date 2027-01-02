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
 * lib9pgpu-ocl: an ordinary program for OpenCL, which knows nothing of 9p-gpu
 *	@file		test/test_ocl.cpp
 *	@brief		It needs a server, see test/integration/test_ocl.py. With NINEP_MOCK=1 it also uses kernels that fail.
 ******************************************************************************/
#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>
#include <CL/cl_ext.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>


namespace {

constexpr auto Source = R"(
kernel void vec_add(global const float* a, global const float* b, global float* c) {
	size_t i = get_global_id(0);
	c[i] = a[i] + b[i];
}
kernel void saxpy(float a, global const float* x, global float* y) {
	size_t i = get_global_id(0);
	y[i] = a * x[i] + y[i];
}
kernel void copy(global const uint* from, global uint* to) { to[get_global_id(0)] = from[get_global_id(0)]; }
kernel void fill(global uint* to, uint value) { to[get_global_id(0)] = value; }
)";

/// Kernels that only the mock has.
constexpr auto Harmful = "kernel void fail() {} kernel void crash() {} kernel void sleep_ms(uint ms) {}";

template <auto Free>
struct Freer {
	template <typename T>
	void operator() (T* object) const noexcept {
		EXPECT_EQ(CL_SUCCESS, Free(object));
	}
};

using Context = std::unique_ptr<_cl_context, Freer<clReleaseContext>>;
using Queue	  = std::unique_ptr<_cl_command_queue, Freer<clReleaseCommandQueue>>;
using Buffer  = std::unique_ptr<_cl_mem, Freer<clReleaseMemObject>>;
using Program = std::unique_ptr<_cl_program, Freer<clReleaseProgram>>;
using Kernel  = std::unique_ptr<_cl_kernel, Freer<clReleaseKernel>>;
using Event	  = std::unique_ptr<_cl_event, Freer<clReleaseEvent>>;

bool
hasMock() {
	return std::getenv("NINEP_MOCK") != nullptr;
}

template <typename T>
std::vector<T>
numbersFrom(T first, size_t count) {
	auto result = std::vector<T>(count);
	std::iota(result.begin(), result.end(), first);
	return result;
}

template <auto Ask, typename... Who>
std::string
textOf(cl_uint what, Who... who) {
	auto size = size_t{0};
	EXPECT_EQ(CL_SUCCESS, Ask(who..., what, 0, nullptr, &size));
	auto text = std::string(size, '\0');
	EXPECT_EQ(CL_SUCCESS, Ask(who..., what, size, text.data(), nullptr));
	EXPECT_EQ('\0', text.empty() ? '\0' : text.back());
	return text.c_str();
}


class TestOcl : public ::testing::Test {
public:
	void SetUp() override {
		auto platforms = std::array<cl_platform_id, 16>{};
		auto count	   = cl_uint{0};
		if (clGetPlatformIDs(platforms.size(), platforms.data(), &count) != CL_SUCCESS) {
			count = 0;
		}
		for (auto i = cl_uint{0}; i < count; ++i) {
			if (textOf<clGetPlatformInfo>(CL_PLATFORM_NAME, platforms[i]) == "9p-gpu") {
				platform = platforms[i];
			}
		}
		if (!platform) {
			GTEST_SKIP() << "no server";
		}
		ASSERT_EQ(CL_SUCCESS, clGetDeviceIDs(platform, CL_DEVICE_TYPE_ALL, 1, &device, nullptr));
		auto error = cl_int{0};
		context	   = Context{clCreateContext(nullptr, 1, &device, nullptr, nullptr, &error)};
		ASSERT_EQ(CL_SUCCESS, error);
		queue = makeQueue();
	}

	Queue makeQueue(cl_command_queue_properties properties = 0) const {
		auto error = cl_int{0};
		auto made  = Queue{clCreateCommandQueue(context.get(), device, properties, &error)};
		EXPECT_EQ(CL_SUCCESS, error);
		return made;
	}

	Buffer makeBuffer(size_t bytes, cl_mem_flags flags = CL_MEM_READ_WRITE, void* host = nullptr) const {
		auto error = cl_int{0};
		auto made  = Buffer{clCreateBuffer(context.get(), flags, bytes, host, &error)};
		EXPECT_EQ(CL_SUCCESS, error);
		return made;
	}

	template <typename T>
	Buffer bufferOf(std::vector<T>& content) const {
		return makeBuffer(content.size() * sizeof(T), CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, content.data());
	}

	Program build(char const* source, int expected = CL_SUCCESS) const {
		auto error = cl_int{0};
		auto made  = Program{clCreateProgramWithSource(context.get(), 1, &source, nullptr, &error)};
		EXPECT_EQ(CL_SUCCESS, error);
		EXPECT_EQ(expected, clBuildProgram(made.get(), 1, &device, "-cl-mad-enable", nullptr, nullptr));
		return made;
	}

	static Kernel makeKernel(Program const& program, char const* name) {
		auto error = cl_int{0};
		auto made  = Kernel{clCreateKernel(program.get(), name, &error)};
		EXPECT_EQ(CL_SUCCESS, error);
		return made;
	}

	template <typename... Values>
	static void setArguments(Kernel const& kernel, Values const&... values) {
		auto	   index = cl_uint{0};
		auto const set	 = [&](auto const& value) {
			if constexpr (std::is_same_v<std::decay_t<decltype(value)>, Buffer>) {
				auto* const handle = value.get();
				EXPECT_EQ(CL_SUCCESS, clSetKernelArg(kernel.get(), index++, sizeof(handle), &handle));
			} else {
				EXPECT_EQ(CL_SUCCESS, clSetKernelArg(kernel.get(), index++, sizeof(value), &value));
			}
		};
		(set(values), ...);
	}

	cl_int run(Kernel const& kernel, size_t count, cl_event* event = nullptr) const {
		return clEnqueueNDRangeKernel(queue.get(), kernel.get(), 1, nullptr, &count, nullptr, 0, nullptr, event);
	}

	template <typename T>
	std::vector<T> read(Buffer const& buffer, size_t count, size_t offset = 0) const {
		auto result = std::vector<T>(count);
		EXPECT_EQ(CL_SUCCESS, clEnqueueReadBuffer(queue.get(), buffer.get(), CL_TRUE, offset, count * sizeof(T),
												  result.data(), 0, nullptr, nullptr));
		return result;
	}

	static cl_int statusOf(cl_event event) {
		auto status = cl_int{0};
		EXPECT_EQ(CL_SUCCESS,
				  clGetEventInfo(event, CL_EVENT_COMMAND_EXECUTION_STATUS, sizeof(status), &status, nullptr));
		return status;
	}

	cl_platform_id platform{nullptr};
	cl_device_id   device{nullptr};
	Context		   context{};
	Queue		   queue{};
};


// cppcheck-suppress syntaxError ; it does not know this macro behind a class
TEST_F(TestOcl, describesDevice) {
	EXPECT_NE("", textOf<clGetDeviceInfo>(CL_DEVICE_NAME, device));
	EXPECT_EQ(0U, textOf<clGetDeviceInfo>(CL_DEVICE_VERSION, device).find("OpenCL 1.2 "));
	EXPECT_EQ(0U, textOf<clGetDeviceInfo>(CL_DEVICE_OPENCL_C_VERSION, device).find("OpenCL C 1.2 "));

	auto const number = [this](cl_device_info what, auto value) {
		EXPECT_EQ(CL_SUCCESS, clGetDeviceInfo(device, what, sizeof(value), &value, nullptr)) << what;
		return value;
	};
	EXPECT_GE(number(CL_DEVICE_MAX_WORK_GROUP_SIZE, size_t{0}), 1U);
	EXPECT_GE(number(CL_DEVICE_GLOBAL_MEM_SIZE, cl_ulong{0}), number(CL_DEVICE_MAX_MEM_ALLOC_SIZE, cl_ulong{0}));
	EXPECT_GE(number(CL_DEVICE_MAX_MEM_ALLOC_SIZE, cl_ulong{0}), 1U << 20);
	EXPECT_EQ(3U, number(CL_DEVICE_MAX_WORK_ITEM_DIMENSIONS, cl_uint{0}));
	EXPECT_EQ(64U, number(CL_DEVICE_ADDRESS_BITS, cl_uint{0}));
	EXPECT_EQ(cl_bool{CL_FALSE}, number(CL_DEVICE_IMAGE_SUPPORT, cl_bool{CL_TRUE}));
	EXPECT_EQ(platform, number(CL_DEVICE_PLATFORM, cl_platform_id{nullptr}));

	auto small = char{0};
	EXPECT_EQ(CL_INVALID_VALUE, clGetDeviceInfo(device, CL_DEVICE_NAME, sizeof(small), &small, nullptr));
	EXPECT_EQ(CL_INVALID_VALUE, clGetDeviceInfo(device, 0x9999, sizeof(small), &small, nullptr));
	EXPECT_EQ(CL_INVALID_DEVICE_TYPE, clGetDeviceIDs(platform, 0, 1, &device, nullptr));

	auto	   error = cl_int{0};
	auto const all	 = Context{clCreateContextFromType(nullptr, CL_DEVICE_TYPE_ALL, nullptr, nullptr, &error)};
	EXPECT_EQ(CL_SUCCESS, error);
	EXPECT_EQ(nullptr, clCreateCommandQueue(context.get(), device, CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE, &error));
	EXPECT_EQ(CL_INVALID_QUEUE_PROPERTIES, error);
}


TEST_F(TestOcl, addsVectors) {
	constexpr auto Count   = size_t{100'000};
	auto		   a	   = numbersFrom(0.F, Count);
	auto		   b	   = numbersFrom(1000.F, Count);
	auto const	   first   = bufferOf(a);
	auto const	   second  = bufferOf(b);
	auto const	   sum	   = makeBuffer(Count * sizeof(float), CL_MEM_WRITE_ONLY);
	auto const	   program = build(Source);
	auto const	   kernel  = makeKernel(program, "vec_add");
	setArguments(kernel, first, second, sum);
	queue		= makeQueue(CL_QUEUE_PROFILING_ENABLE);
	auto* event = cl_event{nullptr};
	EXPECT_EQ(CL_SUCCESS, run(kernel, Count, &event));
	auto const isDone = Event{event};
	EXPECT_EQ(CL_SUCCESS, clWaitForEvents(1, &event));
	EXPECT_EQ(CL_COMPLETE, statusOf(event));
	auto const found = read<float>(sum, Count);
	for (auto i = size_t{0}; i < Count; ++i) {
		ASSERT_EQ(a[i] + b[i], found[i]) << i;
	}

	auto times = std::array<cl_ulong, 4>{};
	for (auto i = 0U; i < times.size(); ++i) {
		EXPECT_EQ(CL_SUCCESS, clGetEventProfilingInfo(event, CL_PROFILING_COMMAND_QUEUED + i, sizeof(cl_ulong),
													  &times[i], nullptr));
	}
	EXPECT_TRUE(std::ranges::is_sorted(times));
	EXPECT_LT(0U, times[0]);
	EXPECT_LT(times[3] - times[0], 60'000'000'000U);
}


/// Writes, kernels, copies and fills in the order in which they are given, whatever goes together.
TEST_F(TestOcl, keepsOrder) {
	constexpr auto Count   = size_t{1000};
	auto		   x	   = std::vector<float>(Count);
	auto		   y	   = std::vector<float>(Count);
	auto const	   ofX	   = bufferOf(x);
	auto const	   ofY	   = bufferOf(y);
	auto const	   other   = bufferOf(y);
	auto const	   program = build(Source);
	auto const	   kernel  = makeKernel(program, "saxpy");
	auto		   random  = std::mt19937{5};
	for (auto i = 0; i < 1000; ++i) {
		auto const value = static_cast<float>(random() % 8);
		switch (random() % 6) {
		case 0:
			std::ranges::fill(x, value);
			EXPECT_EQ(CL_SUCCESS, clEnqueueWriteBuffer(queue.get(), ofX.get(), CL_TRUE, 0, Count * 4, x.data(), 0,
													   nullptr, nullptr));
			break;
		case 1:
			std::fill(y.begin() + 100, y.begin() + 200, value);
			EXPECT_EQ(CL_SUCCESS,
					  clEnqueueFillBuffer(queue.get(), ofY.get(), &value, 4, 400, 400, 0, nullptr, nullptr));
			break;
		case 2:
			std::copy(y.begin(), y.begin() + 500, y.begin() + 500);
			EXPECT_EQ(CL_SUCCESS,
					  clEnqueueCopyBuffer(queue.get(), ofY.get(), ofY.get(), 0, 2000, 2000, 0, nullptr, nullptr));
			break;
		case 3: EXPECT_EQ(CL_SUCCESS, clFlush(queue.get())); break;
		default: {
			auto const a = value - 4;
			for (auto j = size_t{0}; j < Count; ++j) {
				y[j] = a * x[j] + y[j];
			}
			setArguments(kernel, a, ofX, ofY);
			EXPECT_EQ(CL_SUCCESS, run(kernel, Count));
		}
		}
		if (i % 250 == 249) {
			ASSERT_EQ(y, read<float>(ofY, Count)) << i;
			std::ranges::fill(y, 1.F);
			EXPECT_EQ(CL_SUCCESS, clEnqueueWriteBuffer(queue.get(), ofY.get(), CL_FALSE, 0, Count * 4, y.data(), 0,
													   nullptr, nullptr));
			EXPECT_EQ(CL_SUCCESS, clFinish(queue.get()));
		}
	}
}


TEST_F(TestOcl, movesLargeData) {
	constexpr auto Count  = size_t{5'000'000};
	auto const	   data	  = numbersFrom(std::uint32_t{7}, Count);
	auto const	   to	  = makeBuffer(Count * 4);
	auto		   found  = std::vector<std::uint32_t>(Count);
	auto		   events = std::array<cl_event, 2>{};
	EXPECT_EQ(CL_SUCCESS,
			  clEnqueueWriteBuffer(queue.get(), to.get(), CL_FALSE, 0, Count * 4, data.data(), 0, nullptr, &events[0]));
	EXPECT_EQ(CL_SUCCESS, clEnqueueReadBuffer(queue.get(), to.get(), CL_FALSE, 0, Count * 4, found.data(), 1,
											  &events[0], &events[1]));
	EXPECT_EQ(CL_SUCCESS, clWaitForEvents(2, events.data()));
	EXPECT_TRUE(data == found);
	for (auto* const event : events) {
		clReleaseEvent(event);
	}
	EXPECT_EQ(CL_INVALID_VALUE,
			  clEnqueueReadBuffer(queue.get(), to.get(), CL_TRUE, 4, Count * 4, found.data(), 0, nullptr, nullptr));
}


TEST_F(TestOcl, mapsBuffers) {
	constexpr auto Count  = size_t{300'000};
	auto		   host	  = numbersFrom(std::uint32_t{0}, Count);
	auto const	   own	  = bufferOf(host);
	auto const	   shared = makeBuffer(Count * 4, CL_MEM_USE_HOST_PTR, host.data());
	for (auto const* const buffer : {&own, &shared}) {
		for (auto const& [offset, count] : {std::pair<size_t, size_t>{1024, 1000}, {0, Count}}) {
			auto	   error = cl_int{0};
			auto const map	 = [&](cl_map_flags flags) {
				auto* const pointer = static_cast<std::uint32_t*>(clEnqueueMapBuffer(
					queue.get(), buffer->get(), CL_TRUE, flags, offset * 4, count * 4, 0, nullptr, nullptr, &error));
				EXPECT_EQ(CL_SUCCESS, error);
				return pointer;
			};
			auto const unmap = [&](void* pointer) {
				return clEnqueueUnmapMemObject(queue.get(), buffer->get(), pointer, 0, nullptr, nullptr);
			};
			auto const before = read<std::uint32_t>(*buffer, count, offset * 4);
			auto*	   mapped = map(CL_MAP_READ | CL_MAP_WRITE);
			ASSERT_NE(nullptr, mapped);
			EXPECT_TRUE(std::equal(before.begin(), before.end(), mapped));
			if (buffer == &shared) {
				EXPECT_EQ(host.data() + offset, mapped);
			}
			mapped[count - 1] = 77;
			EXPECT_EQ(CL_SUCCESS, unmap(mapped));
			EXPECT_EQ(CL_INVALID_VALUE, unmap(mapped));
			EXPECT_EQ(77U, read<std::uint32_t>(*buffer, 1, (offset + count - 1) * 4)[0]);

			mapped = map(CL_MAP_WRITE_INVALIDATE_REGION);
			std::fill_n(mapped, count, 5U);
			EXPECT_EQ(CL_SUCCESS, unmap(mapped));
			EXPECT_EQ(std::vector<std::uint32_t>(count, 5), read<std::uint32_t>(*buffer, count, offset * 4));
		}
	}
	auto mapCount = cl_uint{1};
	EXPECT_EQ(CL_SUCCESS, clGetMemObjectInfo(own.get(), CL_MEM_MAP_COUNT, sizeof(mapCount), &mapCount, nullptr));
	EXPECT_EQ(0U, mapCount);
}


/// Against a model in the memory of this computer.
TEST_F(TestOcl, copiesBoxes) {
	constexpr auto Row	  = size_t{64};
	constexpr auto Slice  = Row * 16;
	constexpr auto Size	  = Slice * 8;
	auto		   random = std::mt19937{9};
	auto		   data	  = std::vector<unsigned char>(Size);
	std::ranges::generate(data, random);
	auto model			 = std::array{data, std::vector<unsigned char>(Size)};
	auto buffer			 = std::array{bufferOf(model[0]), bufferOf(model[1])};
	using Three			 = std::array<size_t, 3>;
	auto const copyModel = [](auto const& from, Three const& a, auto& to, Three const& b, Three const& region) {
		for (auto z = size_t{0}; z < region[2]; ++z) {
			for (auto y = size_t{0}; y < region[1]; ++y) {
				std::copy_n(from.begin() + static_cast<std::ptrdiff_t>((a[2] + z) * Slice + (a[1] + y) * Row + a[0]),
							region[0],
							to.begin() + static_cast<std::ptrdiff_t>((b[2] + z) * Slice + (b[1] + y) * Row + b[0]));
			}
		}
	};
	for (auto i = 0; i < 120; ++i) {
		auto const isWhole = i % 10 == 0;
		auto const region =
			Three{isWhole ? Row : random() % Row + 1, isWhole ? 16 : random() % 16 + 1, random() % 8 + 1};
		auto const place = [&]() {
			return Three{random() % (Row - region[0] + 1), random() % (16 - region[1] + 1),
						 random() % (8 - region[2] + 1)};
		};
		auto const a = place();
		auto const b = place();
		switch (i % 3) {
		case 0:
			copyModel(data, a, model[0], b, region);
			EXPECT_EQ(CL_SUCCESS,
					  clEnqueueWriteBufferRect(queue.get(), buffer[0].get(), CL_TRUE, b.data(), a.data(), region.data(),
											   Row, Slice, Row, Slice, data.data(), 0, nullptr, nullptr));
			break;
		case 1:
			copyModel(model[0], a, model[1], b, region);
			EXPECT_EQ(CL_SUCCESS,
					  clEnqueueCopyBufferRect(queue.get(), buffer[0].get(), buffer[1].get(), a.data(), b.data(),
											  region.data(), Row, Slice, Row, Slice, 0, nullptr, nullptr));
			break;
		default: {
			auto expected = std::vector<unsigned char>(Size);
			auto found	  = std::vector<unsigned char>(Size);
			copyModel(model[1], a, expected, b, region);
			EXPECT_EQ(CL_SUCCESS,
					  clEnqueueReadBufferRect(queue.get(), buffer[1].get(), CL_TRUE, a.data(), b.data(), region.data(),
											  Row, Slice, Row, Slice, found.data(), 0, nullptr, nullptr));
			ASSERT_EQ(expected, found) << i;
		}
		}
	}
	EXPECT_EQ(model[0], read<unsigned char>(buffer[0], Size));
	EXPECT_EQ(model[1], read<unsigned char>(buffer[1], Size));
	auto const origin = Three{};
	auto const region = Three{4, 4, 1};
	EXPECT_EQ(CL_MEM_COPY_OVERLAP,
			  clEnqueueCopyBufferRect(queue.get(), buffer[0].get(), buffer[0].get(), origin.data(), origin.data(),
									  region.data(), Row, 0, Row, 0, 0, nullptr, nullptr));
}


TEST_F(TestOcl, fillsWithPatterns) {
	constexpr auto Size	  = size_t{4096 + 128};
	auto const	   buffer = makeBuffer(Size);
	for (auto const size : {1U, 2U, 4U, 8U, 16U, 32U, 64U, 128U}) {
		auto const pattern = numbersFrom(static_cast<unsigned char>(size), size);
		EXPECT_EQ(CL_SUCCESS,
				  clEnqueueFillBuffer(queue.get(), buffer.get(), pattern.data(), size, 128, 3968, 0, nullptr, nullptr));
		auto const found = read<unsigned char>(buffer, Size);
		for (auto i = size_t{0}; i < Size; ++i) {
			ASSERT_EQ(i < 128 || i >= 4096 ? 0 : pattern[(i - 128) % size], found[i]) << size << ' ' << i;
		}
	}
	auto const zeros = std::array<unsigned char, 3>{};
	EXPECT_EQ(CL_INVALID_VALUE,
			  clEnqueueFillBuffer(queue.get(), buffer.get(), zeros.data(), 3, 0, 3, 0, nullptr, nullptr));
}


TEST_F(TestOcl, usesPartsOfBuffers) {
	constexpr auto Count = size_t{4096};
	auto		   data	 = numbersFrom(std::uint32_t{0}, Count);
	auto const	   whole = bufferOf(data);
	auto		   error = cl_int{0};
	auto const	   part	 = [&](size_t origin, size_t size) {
		auto const region = cl_buffer_region{origin, size};
		return Buffer{clCreateSubBuffer(whole.get(), 0, CL_BUFFER_CREATE_TYPE_REGION, &region, &error)};
	};
	auto const second = part(Count, Count);  // In bytes: 1024 numbers
	EXPECT_EQ(CL_SUCCESS, error);
	auto const program = build(Source);
	auto const kernel  = makeKernel(program, "fill");
	setArguments(kernel, second, 9U);
	EXPECT_EQ(CL_SUCCESS, run(kernel, Count / 4));
	std::fill_n(data.begin() + Count / 4, Count / 4, 9U);
	EXPECT_EQ(data, read<std::uint32_t>(whole, Count));
	EXPECT_EQ(9U, read<std::uint32_t>(second, 1, Count - 4)[0]);

	EXPECT_EQ(nullptr, part(4, 100));
	EXPECT_EQ(CL_MISALIGNED_SUB_BUFFER_OFFSET, error);
	EXPECT_EQ(nullptr, part(Count, Count * 4));
	EXPECT_EQ(CL_INVALID_VALUE, error);
}


TEST_F(TestOcl, waitsForEvents) {
	auto const program = build(Source);
	auto const kernel  = makeKernel(program, "fill");
	auto const buffer  = makeBuffer(4000);
	auto const second  = makeQueue();
	auto	   error   = cl_int{0};
	auto const gate	   = Event{clCreateUserEvent(context.get(), &error)};
	EXPECT_EQ(CL_SUCCESS, error);
	setArguments(kernel, buffer, 3U);
	auto const count  = size_t{1000};
	auto	   events = std::array<cl_event, 2>{gate.get(), nullptr};
	EXPECT_EQ(CL_SUCCESS, clEnqueueNDRangeKernel(second.get(), kernel.get(), 1, nullptr, &count, nullptr, 1, &events[0],
												 &events[1]));
	auto const filled = Event{events[1]};
	auto	   isDone = std::promise<cl_int>{};
	EXPECT_EQ(CL_SUCCESS, clSetEventCallback(
							  filled.get(), CL_COMPLETE,
							  [](cl_event, cl_int status, void* data) {
								  static_cast<std::promise<cl_int>*>(data)->set_value(status);
							  },
							  &isDone));
	// The first queue waits for the second one, which nobody has flushed, and that for the program
	auto found = std::vector<std::uint32_t>(count);
	auto late  = cl_event{nullptr};
	EXPECT_EQ(CL_SUCCESS,
			  clEnqueueReadBuffer(queue.get(), buffer.get(), CL_FALSE, 0, 4000, found.data(), 1, &events[1], &late));
	auto const wasRead = Event{late};
	clFlush(queue.get());
	std::this_thread::sleep_for(std::chrono::milliseconds{20});
	EXPECT_LT(CL_COMPLETE, statusOf(filled.get()));
	EXPECT_LT(CL_COMPLETE, statusOf(late));
	EXPECT_EQ(CL_SUCCESS, clSetUserEventStatus(gate.get(), CL_COMPLETE));
	EXPECT_EQ(CL_INVALID_OPERATION, clSetUserEventStatus(gate.get(), CL_COMPLETE));
	EXPECT_EQ(CL_SUCCESS, clWaitForEvents(1, &late));
	EXPECT_EQ(std::vector<std::uint32_t>(count, 3), found);
	EXPECT_EQ(CL_COMPLETE, isDone.get_future().get());

	// An error goes on to all that wait for it, and the queue can still be used
	auto const broken = Event{clCreateUserEvent(context.get(), &error)};
	auto*	   waits  = broken.get();
	EXPECT_EQ(CL_SUCCESS, clEnqueueMarkerWithWaitList(queue.get(), 1, &waits, &late));
	auto const marker = Event{late};
	EXPECT_EQ(CL_SUCCESS, clSetUserEventStatus(broken.get(), -5));
	EXPECT_EQ(CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST, clWaitForEvents(1, &late));
	EXPECT_EQ(CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST, statusOf(late));
	EXPECT_EQ(3U, read<std::uint32_t>(buffer, 1)[0]);
}


TEST_F(TestOcl, buildsPrograms) {
	auto const program = build(Source);
	EXPECT_EQ(Source, textOf<clGetProgramInfo>(CL_PROGRAM_SOURCE, program.get()));
	EXPECT_NE(std::string::npos, textOf<clGetProgramInfo>(CL_PROGRAM_KERNEL_NAMES, program.get()).find("vec_add"));
	EXPECT_EQ("-cl-mad-enable", textOf<clGetProgramBuildInfo>(CL_PROGRAM_BUILD_OPTIONS, program.get(), device));

	auto kernels = std::array<cl_kernel, 4>{};
	auto count	 = cl_uint{0};
	EXPECT_EQ(CL_SUCCESS, clCreateKernelsInProgram(program.get(), 4, kernels.data(), &count));
	EXPECT_EQ(4U, count);
	EXPECT_EQ(CL_INVALID_OPERATION, clBuildProgram(program.get(), 0, nullptr, "", nullptr, nullptr));
	for (auto* const kernel : kernels) {
		auto arguments = cl_uint{0};
		EXPECT_EQ(CL_SUCCESS, clGetKernelInfo(kernel, CL_KERNEL_NUM_ARGS, sizeof(arguments), &arguments, nullptr));
		EXPECT_LE(2U, arguments);
		EXPECT_EQ(CL_SUCCESS, clReleaseKernel(kernel));
	}

	// From its own "binary"
	auto size = size_t{0};
	EXPECT_EQ(CL_SUCCESS, clGetProgramInfo(program.get(), CL_PROGRAM_BINARY_SIZES, sizeof(size), &size, nullptr));
	auto  binary = std::vector<unsigned char>(size);
	auto* place	 = binary.data();
	EXPECT_EQ(CL_SUCCESS, clGetProgramInfo(program.get(), CL_PROGRAM_BINARIES, sizeof(place), &place, nullptr));
	auto		error  = cl_int{0};
	auto		status = cl_int{1};
	auto const* bytes  = binary.data();
	auto const	again  = Program{clCreateProgramWithBinary(context.get(), 1, &device, &size, &bytes, &status, &error)};
	EXPECT_EQ(CL_SUCCESS, error);
	EXPECT_EQ(CL_SUCCESS, status);
	EXPECT_EQ(nullptr, clCreateKernel(again.get(), "fill", &error));
	EXPECT_EQ(CL_INVALID_PROGRAM_EXECUTABLE, error);
	EXPECT_EQ(CL_SUCCESS, clBuildProgram(again.get(), 0, nullptr, nullptr, nullptr, nullptr));
	makeKernel(again, "fill");
	binary[0] = 'x';
	EXPECT_EQ(nullptr, clCreateProgramWithBinary(context.get(), 1, &device, &size, &bytes, &status, &error));
	EXPECT_EQ(CL_INVALID_BINARY, error);

	auto const wrong = build("kernel void fill(global uint* x, uint value) { x[0] = no_such_name; }\n#error \"no\"\n",
							 CL_BUILD_PROGRAM_FAILURE);
	EXPECT_NE("", textOf<clGetProgramBuildInfo>(CL_PROGRAM_BUILD_LOG, wrong.get(), device));
	auto built = cl_build_status{CL_BUILD_SUCCESS};
	EXPECT_EQ(CL_SUCCESS,
			  clGetProgramBuildInfo(wrong.get(), device, CL_PROGRAM_BUILD_STATUS, sizeof(built), &built, nullptr));
	EXPECT_EQ(CL_BUILD_ERROR, built);
}


/// The server has neither the files of this computer nor a step for each of both.
TEST_F(TestOcl, compilesAndLinks) {
	auto	   error = cl_int{0};
	auto const make	 = [&](char const* source) {
		auto made = Program{clCreateProgramWithSource(context.get(), 1, &source, nullptr, &error)};
		EXPECT_EQ(CL_SUCCESS, error);
		return made;
	};
	auto const directory = std::filesystem::temp_directory_path() / ("9p-gpu-test-" + std::to_string(::getpid()));
	std::filesystem::create_directory(directory);
	std::ofstream{directory / "value.h"} << "#pragma once\nuint chosen(uint value);\n";
	auto const header  = make("#define TYPE uint\n");
	auto const library = make("#include \"value.h\"\nuint chosen(uint value) { return value + ADDED; }\n");
	auto const kernels =
		make("#include \"value.h\"\n#include \"type.h\"\n"
			 "kernel void fill(global TYPE* to, TYPE value) { to[get_global_id(0)] = chosen(value); }\n");
	auto const options	= "-I " + directory.string();
	auto const defining = options + " -D ADDED=0";
	EXPECT_EQ(CL_SUCCESS,
			  clCompileProgram(library.get(), 0, nullptr, defining.c_str(), 0, nullptr, nullptr, nullptr, nullptr));
	auto*	   given = header.get();
	auto const name	 = "type.h";
	EXPECT_EQ(nullptr, clLinkProgram(context.get(), 0, nullptr, "", 1, std::array{kernels.get()}.data(), nullptr,
									 nullptr, &error));
	EXPECT_EQ(CL_INVALID_OPERATION, error) << "It was not compiled";
	EXPECT_EQ(CL_SUCCESS, clCompileProgram(kernels.get(), 1, &device, options.c_str(), 1, &given,
										   std::array<char const*, 1>{name}.data(), nullptr, nullptr));
	std::filesystem::remove_all(directory);

	auto const both	  = std::array{library.get(), kernels.get()};
	auto const linked = Program{clLinkProgram(context.get(), 1, &device, "", 2, both.data(), nullptr, nullptr, &error)};
	EXPECT_EQ(CL_SUCCESS, error);
	auto const buffer = makeBuffer(400);
	auto const kernel = makeKernel(linked, "fill");
	setArguments(kernel, buffer, 6U);
	EXPECT_EQ(CL_SUCCESS, run(kernel, 100));
	EXPECT_EQ(std::vector<std::uint32_t>(100, 6), read<std::uint32_t>(buffer, 100));

	// What was compiled can be kept as a "binary" too
	auto size = size_t{0};
	EXPECT_EQ(CL_SUCCESS, clGetProgramInfo(kernels.get(), CL_PROGRAM_BINARY_SIZES, sizeof(size), &size, nullptr));
	auto  binary = std::vector<unsigned char>(size);
	auto* place	 = binary.data();
	EXPECT_EQ(CL_SUCCESS, clGetProgramInfo(kernels.get(), CL_PROGRAM_BINARIES, sizeof(place), &place, nullptr));
	auto const* bytes = binary.data();
	auto const	again = Program{clCreateProgramWithBinary(context.get(), 1, &device, &size, &bytes, nullptr, &error)};
	EXPECT_EQ(CL_SUCCESS, error);
	EXPECT_EQ(CL_SUCCESS, clBuildProgram(again.get(), 0, nullptr, "", nullptr, nullptr));
	auto const relinked = std::array{library.get(), again.get()};
	EXPECT_NE(nullptr,
			  Program{clLinkProgram(context.get(), 0, nullptr, "", 2, relinked.data(), nullptr, nullptr, &error)});
	EXPECT_EQ(CL_SUCCESS, error);

	auto const wrong = make("#error \"no\"\n");
	EXPECT_EQ(CL_SUCCESS, clCompileProgram(wrong.get(), 0, nullptr, "", 0, nullptr, nullptr, nullptr, nullptr));
	auto const one	  = std::array{wrong.get()};
	auto const failed = Program{clLinkProgram(context.get(), 0, nullptr, "", 1, one.data(), nullptr, nullptr, &error)};
	EXPECT_EQ(CL_LINK_PROGRAM_FAILURE, error);
	EXPECT_NE("", textOf<clGetProgramBuildInfo>(CL_PROGRAM_BUILD_LOG, failed.get(), device));
}


TEST_F(TestOcl, refusesMistakes) {
	auto const program = build(Source);
	auto const kernel  = makeKernel(program, "fill");
	auto const buffer  = makeBuffer(400);
	EXPECT_EQ(CL_INVALID_KERNEL_ARGS, run(kernel, 100));
	auto const number = 5U;
	auto const wide	  = cl_ulong{5};
	auto*	   handle = buffer.get();
	EXPECT_EQ(CL_INVALID_ARG_INDEX, clSetKernelArg(kernel.get(), 2, 4, &number));
	EXPECT_EQ(CL_INVALID_ARG_SIZE, clSetKernelArg(kernel.get(), 0, 4, &number));
	EXPECT_EQ(CL_INVALID_MEM_OBJECT, clSetKernelArg(kernel.get(), 0, 8, &wide));
	EXPECT_EQ(CL_INVALID_ARG_VALUE, clSetKernelArg(kernel.get(), 0, 8, nullptr));
	if (!hasMock()) {  // It does not say which types there are
		EXPECT_EQ(CL_INVALID_ARG_SIZE, clSetKernelArg(kernel.get(), 1, 8, &wide));
	}
	EXPECT_EQ(CL_SUCCESS, clSetKernelArg(kernel.get(), 0, sizeof(handle), &handle));
	EXPECT_EQ(CL_SUCCESS, clSetKernelArg(kernel.get(), 1, 4, &number));
	auto const global = std::array<size_t, 3>{100, 1, 1};
	auto const local  = std::array<size_t, 3>{7, 1, 1};
	auto const start  = [&](cl_uint dimensions, size_t const* all, size_t const* group) {
		return clEnqueueNDRangeKernel(queue.get(), kernel.get(), dimensions, nullptr, all, group, 0, nullptr, nullptr);
	};
	EXPECT_EQ(CL_INVALID_WORK_DIMENSION, start(4, global.data(), nullptr));
	EXPECT_EQ(CL_INVALID_GLOBAL_WORK_SIZE, start(1, nullptr, nullptr));
	EXPECT_EQ(CL_INVALID_WORK_GROUP_SIZE, start(1, global.data(), local.data()));
	EXPECT_EQ(CL_SUCCESS, start(hasMock() ? 1 : 3, global.data(), nullptr));
	EXPECT_EQ(5U, read<std::uint32_t>(buffer, 1, 396)[0]);

	auto error = cl_int{0};
	EXPECT_EQ(nullptr, clCreateKernel(program.get(), "no_such_kernel", &error));
	EXPECT_EQ(CL_INVALID_KERNEL_NAME, error);
	EXPECT_EQ(nullptr, clCreateBuffer(context.get(), 0, 0, nullptr, &error));
	EXPECT_EQ(CL_INVALID_BUFFER_SIZE, error);
	EXPECT_EQ(nullptr, clCreateBuffer(context.get(), CL_MEM_COPY_HOST_PTR, 4, nullptr, &error));
	EXPECT_EQ(CL_INVALID_HOST_PTR, error);
	auto const format = cl_image_format{CL_RGBA, CL_FLOAT};
	auto const image  = cl_image_desc{.image_type		 = CL_MEM_OBJECT_IMAGE2D,
									  .image_width		 = 4,
									  .image_height		 = 4,
									  .image_depth		 = 0,
									  .image_array_size	 = 0,
									  .image_row_pitch	 = 0,
									  .image_slice_pitch = 0,
									  .num_mip_levels	 = 0,
									  .num_samples		 = 0,
									  .buffer			 = nullptr};
	EXPECT_EQ(nullptr, clCreateImage(context.get(), 0, &format, &image, nullptr, &error));
	EXPECT_EQ(CL_INVALID_OPERATION, error);
	EXPECT_EQ(CL_INVALID_CONTEXT, clRetainContext(nullptr));
	EXPECT_EQ(CL_INVALID_COMMAND_QUEUE, clFinish(nullptr));
}


/// A program may release what its commands still use, and everything in any order.
TEST_F(TestOcl, releasesEarly) {
	auto destroyed = std::atomic<int>{0};
	auto found	   = std::vector<std::uint32_t>(1000);
	auto late	   = cl_event{nullptr};
	{
		auto const program = build(Source);
		auto const kernel  = makeKernel(program, "fill");
		for (auto i = 0U; i < 100; ++i) {
			auto const buffer = makeBuffer(4000);
			EXPECT_EQ(CL_SUCCESS, clSetMemObjectDestructorCallback(
									  buffer.get(), [](cl_mem, void* data) { ++*static_cast<std::atomic<int>*>(data); },
									  &destroyed));
			setArguments(kernel, buffer, i);
			EXPECT_EQ(CL_SUCCESS, run(kernel, 1000));
			if (i == 99) {
				EXPECT_EQ(CL_SUCCESS, clEnqueueReadBuffer(queue.get(), buffer.get(), CL_FALSE, 0, 4000, found.data(), 0,
														  nullptr, &late));
			}
		}
	}
	queue.reset();
	context.reset();
	EXPECT_EQ(CL_SUCCESS, clWaitForEvents(1, &late));
	EXPECT_EQ(std::vector<std::uint32_t>(1000, 99), found);
	clReleaseEvent(late);
	for (auto i = 0; i < 1000 && destroyed < 100; ++i) {
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	EXPECT_EQ(100, destroyed);
}


/// More queues than the server has, and threads that use the same one.
TEST_F(TestOcl, sharesQueues) {
	constexpr auto Count   = size_t{1000};
	auto const	   program = build(Source);
	auto		   queues  = std::vector<Queue>{};
	for (auto i = 0; i < 8; ++i) {
		queues.push_back(makeQueue(i % 2 == 0 ? 0 : CL_QUEUE_PROFILING_ENABLE));
	}
	auto threads = std::vector<std::thread>{};
	for (auto number = 0U; number < 12; ++number) {
		threads.emplace_back([&, number]() {
			auto const& own	   = queues[number % queues.size()];
			auto const	buffer = makeBuffer(Count * 4);
			auto const	kernel = makeKernel(program, "fill");
			for (auto i = 0U; i < 200; ++i) {
				setArguments(kernel, buffer, number * 1000 + i);
				ASSERT_EQ(CL_SUCCESS, clEnqueueNDRangeKernel(own.get(), kernel.get(), 1, nullptr, &Count, nullptr, 0,
															 nullptr, nullptr));
				if (i % 50 == 49) {
					auto last = std::uint32_t{0};
					ASSERT_EQ(CL_SUCCESS, clEnqueueReadBuffer(own.get(), buffer.get(), CL_TRUE, Count * 4 - 4, 4, &last,
															  0, nullptr, nullptr));
					ASSERT_EQ(number * 1000 + i, last);
				}
			}
		});
	}
	for (auto& thread : threads) {
		thread.join();
	}
}


/// The reason for batches. test_ocl.py puts a server behind a connection that takes its time.
TEST_F(TestOcl, needsOneRoundTrip) {
	auto const* const given = std::getenv("NINEP_ROUND_TRIP_MS");
	if (!given) {
		GTEST_SKIP() << "It is not known how long one takes";
	}
	auto const roundTrip = std::chrono::milliseconds{std::atoi(given)};
	auto const program	 = build(Source);
	auto const kernel	 = makeKernel(program, "saxpy");
	auto	   x		 = std::vector<float>(1000, 1.F);
	auto	   y		 = std::vector<float>(1000, 0.F);
	auto const ofX		 = bufferOf(x);
	auto const ofY		 = bufferOf(y);
	auto const timeOf	 = [](auto&& work) {
		auto const start = std::chrono::steady_clock::now();
		work();
		return std::chrono::steady_clock::now() - start;
	};
	auto const isRight = timeOf([&]() { read<float>(ofY, 1); });
	EXPECT_LE(roundTrip, isRight) << "The connection is not slow, so this test says nothing";
	EXPECT_GT(roundTrip * 2, isRight);

	auto const all = timeOf([&]() {
		for (auto i = 1; i <= 50; ++i) {
			std::ranges::fill(x, static_cast<float>(i));
			EXPECT_EQ(CL_SUCCESS,
					  clEnqueueWriteBuffer(queue.get(), ofX.get(), CL_TRUE, 0, 4000, x.data(), 0, nullptr, nullptr));
			setArguments(kernel, 2.F, ofX, ofY);
			EXPECT_EQ(CL_SUCCESS, run(kernel, 1000));
		}
		EXPECT_EQ(CL_SUCCESS, clFinish(queue.get()));
	});
	EXPECT_LE(roundTrip, all);
	EXPECT_GT(roundTrip * 3, all) << "As a computer can be busy. It would be 100 of them";
	EXPECT_EQ(std::vector<float>(1000, 2 * 50 * 51 / 2), read<float>(ofY, 1000));
}


TEST_F(TestOcl, goesOnAfterErrors) {
	if (!hasMock()) {
		GTEST_SKIP() << "Only the mock has such kernels";
	}
	auto const harmful = build(Harmful);
	auto const program = build(Source);
	auto const fill	   = makeKernel(program, "fill");
	auto const buffer  = makeBuffer(400);
	for (auto i = 1U; i < 20; ++i) {
		auto* event = cl_event{nullptr};
		EXPECT_EQ(CL_SUCCESS, run(makeKernel(harmful, "fail"), 1, &event));
		auto const failed = Event{event};
		EXPECT_EQ(CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST, clWaitForEvents(1, &event));
		EXPECT_EQ(CL_OUT_OF_RESOURCES, statusOf(event));
		setArguments(fill, buffer, i);
		EXPECT_EQ(CL_SUCCESS, run(fill, 100));
		EXPECT_EQ(i, read<std::uint32_t>(buffer, 1)[0]);
	}

	// The process for the context ends. Everything then fails, and nothing waits for ever
	EXPECT_EQ(CL_SUCCESS, run(makeKernel(harmful, "crash"), 1));
	EXPECT_EQ(CL_SUCCESS, clFinish(queue.get()));
	auto last = 0U;
	EXPECT_EQ(CL_OUT_OF_RESOURCES,
			  clEnqueueReadBuffer(queue.get(), buffer.get(), CL_TRUE, 0, 4, &last, 0, nullptr, nullptr));
	auto error = cl_int{0};
	EXPECT_EQ(nullptr, clCreateBuffer(context.get(), 0, 4, nullptr, &error));
	EXPECT_EQ(CL_OUT_OF_RESOURCES, error);
	auto const another = Context{clCreateContext(nullptr, 1, &device, nullptr, nullptr, &error)};
	EXPECT_EQ(CL_SUCCESS, error);
}

}  // namespace
