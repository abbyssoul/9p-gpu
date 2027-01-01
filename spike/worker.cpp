// Phase 0 throwaway spike: OpenCL worker process.
// Spawned by gpu-spike-driver with an inherited SOCK_SEQPACKET fd (and optional memfd).
#define CL_TARGET_OPENCL_VERSION 120
#include <CL/cl.h>

#include "protocol.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/un.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::string
clErrName(cl_int err) {
	switch (err) {
	case CL_SUCCESS: return "CL_SUCCESS";
	case CL_DEVICE_NOT_FOUND: return "CL_DEVICE_NOT_FOUND";
	case CL_DEVICE_NOT_AVAILABLE: return "CL_DEVICE_NOT_AVAILABLE";
	case CL_MEM_OBJECT_ALLOCATION_FAILURE: return "CL_MEM_OBJECT_ALLOCATION_FAILURE";
	case CL_OUT_OF_RESOURCES: return "CL_OUT_OF_RESOURCES";
	case CL_OUT_OF_HOST_MEMORY: return "CL_OUT_OF_HOST_MEMORY";
	case CL_BUILD_PROGRAM_FAILURE: return "CL_BUILD_PROGRAM_FAILURE";
	case CL_INVALID_VALUE: return "CL_INVALID_VALUE";
	case CL_INVALID_BUFFER_SIZE: return "CL_INVALID_BUFFER_SIZE";
	case CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST: return "CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST";
	default: return "CL_ERR(" + std::to_string(err) + ")";
	}
}

void
sendError(int sockFd, int32_t code, std::string const& text) {
	spike::Msg m{};
	m.kind   = spike::MsgKind::Error;
	m.status = code;
	std::snprintf(m.text, sizeof(m.text), "%s", text.c_str());
	spike::sendMsg(sockFd, m);
}

struct ClEnv {
	cl_platform_id   platform{nullptr};
	cl_device_id     device{nullptr};
	cl_context       context{nullptr};
	cl_command_queue queue{nullptr};

	std::string platformName;
	std::string deviceName;
	std::string vendor;
	std::string driverVersion;
	cl_ulong    globalMemBytes{0};
	cl_ulong    maxAllocBytes{0};
	cl_uint     computeUnits{0};

	~ClEnv() {
		if (queue) { clReleaseCommandQueue(queue); }
		if (context) { clReleaseContext(context); }
	}
};

std::string
getPlatformStr(cl_platform_id p, cl_platform_info param) {
	size_t n = 0;
	if (clGetPlatformInfo(p, param, 0, nullptr, &n) != CL_SUCCESS || n == 0) {
		return {};
	}
	std::string s(n, '\0');
	clGetPlatformInfo(p, param, n, s.data(), nullptr);
	while (!s.empty() && s.back() == '\0') { s.pop_back(); }
	return s;
}

std::string
getDeviceStr(cl_device_id d, cl_device_info param) {
	size_t n = 0;
	if (clGetDeviceInfo(d, param, 0, nullptr, &n) != CL_SUCCESS || n == 0) {
		return {};
	}
	std::string s(n, '\0');
	clGetDeviceInfo(d, param, n, s.data(), nullptr);
	while (!s.empty() && s.back() == '\0') { s.pop_back(); }
	return s;
}

cl_int
initOpenCL(ClEnv& env, uint32_t platIdx, uint32_t devIdx, std::string& errOut) {
	cl_uint numPlats = 0;
	cl_int  err      = clGetPlatformIDs(0, nullptr, &numPlats);
	if (err != CL_SUCCESS || numPlats == 0) {
		errOut = "clGetPlatformIDs failed: " + clErrName(err) + " (count=" + std::to_string(numPlats) + ")";
		return err == CL_SUCCESS ? CL_DEVICE_NOT_FOUND : err;
	}
	std::vector<cl_platform_id> plats(numPlats);
	clGetPlatformIDs(numPlats, plats.data(), nullptr);
	if (platIdx >= numPlats) {
		errOut = "platform index out of range";
		return CL_INVALID_VALUE;
	}
	env.platform     = plats[platIdx];
	env.platformName = getPlatformStr(env.platform, CL_PLATFORM_NAME);

	cl_uint numDevs = 0;
	err             = clGetDeviceIDs(env.platform, CL_DEVICE_TYPE_GPU, 0, nullptr, &numDevs);
	if (err != CL_SUCCESS || numDevs == 0) {
		errOut = "no GPU on platform '" + env.platformName + "' (try --platform N): " + clErrName(err);
		return err == CL_SUCCESS ? CL_DEVICE_NOT_FOUND : err;
	}
	std::vector<cl_device_id> devs(numDevs);
	err = clGetDeviceIDs(env.platform, CL_DEVICE_TYPE_GPU, numDevs, devs.data(), nullptr);
	if (err != CL_SUCCESS) {
		errOut = "clGetDeviceIDs failed: " + clErrName(err);
		return err;
	}
	if (devIdx >= numDevs) {
		errOut = "device index out of range";
		return CL_INVALID_VALUE;
	}
	env.device        = devs[devIdx];
	env.deviceName    = getDeviceStr(env.device, CL_DEVICE_NAME);
	env.vendor        = getDeviceStr(env.device, CL_DEVICE_VENDOR);
	env.driverVersion = getDeviceStr(env.device, CL_DRIVER_VERSION);
	clGetDeviceInfo(env.device, CL_DEVICE_GLOBAL_MEM_SIZE, sizeof(env.globalMemBytes), &env.globalMemBytes, nullptr);
	clGetDeviceInfo(env.device, CL_DEVICE_MAX_MEM_ALLOC_SIZE, sizeof(env.maxAllocBytes), &env.maxAllocBytes, nullptr);
	clGetDeviceInfo(env.device, CL_DEVICE_MAX_COMPUTE_UNITS, sizeof(env.computeUnits), &env.computeUnits, nullptr);

	env.context = clCreateContext(nullptr, 1, &env.device, nullptr, nullptr, &err);
	if (err != CL_SUCCESS || !env.context) {
		errOut = "clCreateContext failed: " + clErrName(err);
		return err;
	}

	env.queue = clCreateCommandQueue(env.context, env.device, 0, &err);
	if (err != CL_SUCCESS || !env.queue) {
		errOut = "clCreateCommandQueue failed: " + clErrName(err);
		return err;
	}
	return CL_SUCCESS;
}

cl_mem
allocZeroedBuffer(ClEnv& env, size_t bytes, cl_int& errOut) {
	cl_mem buf = clCreateBuffer(env.context, CL_MEM_READ_WRITE, bytes, nullptr, &errOut);
	if (errOut != CL_SUCCESS || !buf) {
		return nullptr;
	}
	uint32_t const zero = 0;
	errOut = clEnqueueFillBuffer(env.queue, buf, &zero, sizeof(zero), 0, bytes, 0, nullptr, nullptr);
	if (errOut != CL_SUCCESS) {
		clReleaseMemObject(buf);
		return nullptr;
	}
	errOut = clFinish(env.queue);
	if (errOut != CL_SUCCESS) {
		clReleaseMemObject(buf);
		return nullptr;
	}
	return buf;
}

cl_program
buildKernel(ClEnv& env, std::string const& src, std::string& logOut, cl_int& errOut) {
	char const* ptr = src.c_str();
	size_t const len = src.size();
	cl_program prog = clCreateProgramWithSource(env.context, 1, &ptr, &len, &errOut);
	if (errOut != CL_SUCCESS || !prog) {
		return nullptr;
	}
	errOut = clBuildProgram(prog, 1, &env.device, "", nullptr, nullptr);
	if (errOut != CL_SUCCESS) {
		size_t logLen = 0;
		clGetProgramBuildInfo(prog, env.device, CL_PROGRAM_BUILD_LOG, 0, nullptr, &logLen);
		logOut.resize(logLen);
		if (logLen > 0) {
			clGetProgramBuildInfo(prog, env.device, CL_PROGRAM_BUILD_LOG, logLen, logOut.data(), nullptr);
		}
		clReleaseProgram(prog);
		return nullptr;
	}
	return prog;
}

// Generate a large OpenCL C program whose compilation takes noticeable CPU time (hundreds of ms to seconds).
std::string
generateHeavyCompileSource(int funcs) {
	std::ostringstream oss;
	oss << "inline float mixstep(float x, float y, int k) {\n"
	    << "    float a = x * 1.0001f + y * 0.9999f;\n"
	    << "    float b = sin(a) + cos(y + (float)k);\n"
	    << "    return fma(a, b, x - y);\n"
	    << "}\n";
	for (int i = 0; i < funcs; ++i) {
		oss << "__kernel void heavy_" << i << "(__global float* out, int n) {\n"
		    << "    int id = get_global_id(0);\n"
		    << "    if (id >= n) return;\n"
		    << "    float v = (float)id * 0.001f + " << i << ".0f;\n";
		for (int j = 0; j < 40; ++j) {
			oss << "    v = mixstep(v, (float)" << ((i * 17 + j) % 97) << ".0f, " << j << ");\n";
		}
		oss << "    out[id] = v;\n}\n";
	}
	return oss.str();
}

// Address of the device on the PCI bus, as in /sys/bus/pci/devices. Empty if the driver does not tell.
std::string
pciAddress(cl_device_id d) {
	char text[32]{};
	cl_uint khr[4]{};  // domain, bus, device, function
	if (clGetDeviceInfo(d, 0x410F /* CL_DEVICE_PCI_BUS_INFO_KHR */, sizeof(khr), khr, nullptr) == CL_SUCCESS) {
		std::snprintf(text, sizeof(text), "%04x:%02x:%02x.%x", khr[0], khr[1], khr[2], khr[3]);
		return text;
	}
	cl_uint bus = 0, slot = 0, domain = 0;
	if (clGetDeviceInfo(d, 0x4008 /* ..PCI_BUS_ID_NV */, sizeof(bus), &bus, nullptr) == CL_SUCCESS &&
	    clGetDeviceInfo(d, 0x4009 /* ..PCI_SLOT_ID_NV */, sizeof(slot), &slot, nullptr) == CL_SUCCESS) {
		clGetDeviceInfo(d, 0x400A /* ..PCI_DOMAIN_ID_NV */, sizeof(domain), &domain, nullptr);
		std::snprintf(text, sizeof(text), "%04x:%02x:%02x.%x", domain, bus, slot >> 3, slot & 7);
		return text;
	}
	unsigned char amd[24]{};  // cl_device_topology_amd
	if (clGetDeviceInfo(d, 0x4037 /* CL_DEVICE_TOPOLOGY_AMD */, sizeof(amd), amd, nullptr) == CL_SUCCESS) {
		std::snprintf(text, sizeof(text), "0000:%02x:%02x.%x", amd[21], amd[22], amd[23]);
		return text;
	}
	return {};
}

// A source that no cache has seen.
std::string
unique(std::string const& src) {
	static int count = 0;
	return "// " + std::to_string(::getpid()) + "." + std::to_string(++count) + "." +
	       std::to_string(Clock::now().time_since_epoch().count()) + "\n" + src;
}

int
runInfo(int sockFd, ClEnv& env) {
	spike::Msg m{};
	m.kind = spike::MsgKind::InfoReply;
	m.val0 = env.globalMemBytes;
	m.val1 = env.maxAllocBytes;
	m.val2 = env.computeUnits;
	std::snprintf(m.text, sizeof(m.text), "%s | %s | %s | %s",
	              env.platformName.c_str(), env.vendor.c_str(),
	              env.deviceName.c_str(), env.driverVersion.c_str());
	spike::sendMsg(sockFd, m);

	spike::Msg bus{};
	bus.kind = spike::MsgKind::InfoReply;
	cl_bool isUnified = CL_FALSE;
	clGetDeviceInfo(env.device, CL_DEVICE_HOST_UNIFIED_MEMORY, sizeof(isUnified), &isUnified, nullptr);
	bus.val0 = isUnified;
	std::snprintf(bus.text, sizeof(bus.text), "%s", pciAddress(env.device).c_str());
	spike::sendMsg(sockFd, bus);
	return 0;
}

// Compile and run something small, so that the driver has loaded all it needs for that.
cl_int
warmUp(ClEnv& env) {
	cl_int err = CL_SUCCESS;
	std::string log;
	cl_program prog = buildKernel(env, unique("__kernel void k(__global uint* o) { o[get_global_id(0)] = 1u; }"), log, err);
	if (!prog) { return err; }
	cl_kernel kern = clCreateKernel(prog, "k", &err);
	cl_mem buf = allocZeroedBuffer(env, 4096, err);
	if (!buf) { return err; }
	size_t const gsize = 64;
	clSetKernelArg(kern, 0, sizeof(buf), &buf);
	err = clEnqueueNDRangeKernel(env.queue, kern, 1, nullptr, &gsize, nullptr, 0, nullptr, nullptr);
	return err != CL_SUCCESS ? err : clFinish(env.queue);  // The rest is kept, as a context would
}

int
runIdle(int sockFd, ClEnv& env, size_t vramBytes, bool isUsed) {
	if (isUsed) {
		if (cl_int const err = warmUp(env); err != CL_SUCCESS) {
			sendError(sockFd, err, "warm-up failed: " + clErrName(err));
			return 1;
		}
	}
	cl_mem buf = nullptr;
	if (vramBytes > 0) {
		cl_int err = CL_SUCCESS;
		buf = allocZeroedBuffer(env, vramBytes, err);
		if (!buf) {
			sendError(sockFd, err, "allocZeroedBuffer failed: " + clErrName(err));
			return 1;
		}
	}
	spike::Msg ready{};
	ready.kind = spike::MsgKind::Ready;
	ready.val0 = vramBytes;
	spike::sendMsg(sockFd, ready);

	// Wait until Stop or SIGKILL (or socket EOF).
	auto const msg = spike::recvMsg(sockFd, -1);
	(void)msg;
	if (buf) { clReleaseMemObject(buf); }
	return 0;
}

int
runTransfer(int sockFd, ClEnv& env, size_t vramBytes) {
	cl_int err = CL_SUCCESS;
	cl_mem buf = allocZeroedBuffer(env, vramBytes, err);
	if (!buf) {
		sendError(sockFd, err, "alloc failed: " + clErrName(err));
		return 1;
	}
	std::vector<uint8_t> host(vramBytes, 0x5A);

	spike::Msg ready{};
	ready.kind = spike::MsgKind::Ready;
	ready.val0 = vramBytes;
	spike::sendMsg(sockFd, ready);

	spike::Msg running{};
	running.kind = spike::MsgKind::Running;
	spike::sendMsg(sockFd, running);

	for (;;) {
		err = clEnqueueWriteBuffer(env.queue, buf, CL_TRUE, 0, vramBytes, host.data(), 0, nullptr, nullptr);
		if (err != CL_SUCCESS) {
			sendError(sockFd, err, "write failed: " + clErrName(err));
			break;
		}
		err = clEnqueueReadBuffer(env.queue, buf, CL_TRUE, 0, vramBytes, host.data(), 0, nullptr, nullptr);
		if (err != CL_SUCCESS) {
			sendError(sockFd, err, "read failed: " + clErrName(err));
			break;
		}
	}
	clReleaseMemObject(buf);
	return 0;
}

int
runCompile(int sockFd, ClEnv& env, size_t vramBytes) {
	cl_mem buf = nullptr;
	if (vramBytes > 0) {
		cl_int err = CL_SUCCESS;
		buf = allocZeroedBuffer(env, vramBytes, err);
		if (!buf) {
			sendError(sockFd, err, "alloc failed: " + clErrName(err));
			return 1;
		}
	}

	auto const src = generateHeavyCompileSource(80);

	spike::Msg ready{};
	ready.kind = spike::MsgKind::Ready;
	ready.val0 = vramBytes;
	spike::sendMsg(sockFd, ready);

	spike::Msg running{};
	running.kind = spike::MsgKind::Running;
	spike::sendMsg(sockFd, running);

	for (int iter = 0;; ++iter) {
		// Append a unique comment each iteration so driver shader caches cannot skip compilation.
		std::string uniqueSrc = "// compile_iter=" + std::to_string(iter) + " pid=" + std::to_string(::getpid()) + "\n" + src;
		std::string log;
		cl_int err = CL_SUCCESS;
		cl_program p = buildKernel(env, uniqueSrc, log, err);
		if (p) {
			clReleaseProgram(p);
		} else {
			sendError(sockFd, err, "compile failed: " + clErrName(err));
			break;
		}
	}
	if (buf) { clReleaseMemObject(buf); }
	return 0;
}

int
runLongKernel(int sockFd, ClEnv& env, size_t vramBytes) {
	cl_int err = CL_SUCCESS;
	cl_mem buf = allocZeroedBuffer(env, vramBytes, err);
	if (!buf) {
		sendError(sockFd, err, "alloc failed: " + clErrName(err));
		return 1;
	}

	std::string const src = R"CL(
__kernel void burn(__global uint* out, uint n, uint iters) {
	uint id = get_global_id(0);
	if (id >= n) return;
	uint v = out[id] ^ id ^ 0x9E3779B9u;
	for (uint i = 0; i < iters; ++i) {
		v = v * 1664525u + 1013904223u;
		v ^= (v >> 13);
	}
	out[id] = v;
}
)CL";
	std::string log;
	cl_program prog = buildKernel(env, src, log, err);
	if (!prog) {
		sendError(sockFd, err, "build burn failed: " + clErrName(err));
		clReleaseMemObject(buf);
		return 1;
	}
	cl_kernel kern = clCreateKernel(prog, "burn", &err);
	if (!kern) {
		sendError(sockFd, err, "createKernel failed");
		clReleaseProgram(prog);
		clReleaseMemObject(buf);
		return 1;
	}

	cl_uint const n = static_cast<cl_uint>(std::min<size_t>(vramBytes / sizeof(cl_uint), 1U << 20));
	// Calibrate iterations for ~3 seconds of GPU compute.
	cl_uint calIters = 10000;
	auto runOnce = [&](cl_uint iters) -> double {
		clSetKernelArg(kern, 0, sizeof(cl_mem), &buf);
		clSetKernelArg(kern, 1, sizeof(cl_uint), &n);
		clSetKernelArg(kern, 2, sizeof(cl_uint), &iters);
		size_t gsize = n;
		auto const t0 = Clock::now();
		clEnqueueNDRangeKernel(env.queue, kern, 1, nullptr, &gsize, nullptr, 0, nullptr, nullptr);
		clFinish(env.queue);
		return spike::msSince(t0);
	};
	double const calMs = std::max(1.0, runOnce(calIters));
	cl_uint const targetIters = static_cast<cl_uint>(std::min<double>(50000000.0, calIters * (3500.0 / calMs)));

	spike::Msg ready{};
	ready.kind = spike::MsgKind::Ready;
	ready.val0 = vramBytes;
	ready.val1 = targetIters;
	spike::sendMsg(sockFd, ready);

	// Launch long kernel, notify driver immediately after enqueue + flush.
	clSetKernelArg(kern, 0, sizeof(cl_mem), &buf);
	clSetKernelArg(kern, 1, sizeof(cl_uint), &n);
	clSetKernelArg(kern, 2, sizeof(cl_uint), &targetIters);
	size_t gsize = n;
	err = clEnqueueNDRangeKernel(env.queue, kern, 1, nullptr, &gsize, nullptr, 0, nullptr, nullptr);
	clFlush(env.queue);

	spike::Msg running{};
	running.kind = spike::MsgKind::Running;
	running.status = err;
	spike::sendMsg(sockFd, running);

	err = clFinish(env.queue);
	spike::Msg done{};
	done.kind   = spike::MsgKind::Done;
	done.status = err;
	spike::sendMsg(sockFd, done);

	clReleaseKernel(kern);
	clReleaseProgram(prog);
	clReleaseMemObject(buf);
	return 0;
}

int
runHang(int sockFd, ClEnv& env, size_t vramBytes, cl_uint n) {
	cl_int err = CL_SUCCESS;
	cl_mem buf = allocZeroedBuffer(env, vramBytes, err);
	if (!buf) {
		sendError(sockFd, err, "alloc failed: " + clErrName(err));
		return 1;
	}

	// Infinite loop with a volatile global read so the compiler cannot optimize it away.
	std::string const src = R"CL(
__kernel void hang_forever(__global volatile uint* buf, uint n) {
	uint id = get_global_id(0);
	if (id >= n) return;
	uint v = buf[id];
	while (buf[0] != 0xDEADBEEFu) {
		v = v * 1664525u + 1013904223u;
		if (v == 0x12345678u) {
			buf[id] = v;
		}
	}
	buf[id] = v;
}
)CL";
	std::string log;
	cl_program prog = buildKernel(env, src, log, err);
	if (!prog) {
		sendError(sockFd, err, "build hang failed: " + clErrName(err));
		clReleaseMemObject(buf);
		return 1;
	}
	cl_kernel kern = clCreateKernel(prog, "hang_forever", &err);
	clSetKernelArg(kern, 0, sizeof(cl_mem), &buf);
	clSetKernelArg(kern, 1, sizeof(cl_uint), &n);

	spike::Msg ready{};
	ready.kind = spike::MsgKind::Ready;
	ready.val0 = vramBytes;
	spike::sendMsg(sockFd, ready);

	size_t gsize = n;
	err = clEnqueueNDRangeKernel(env.queue, kern, 1, nullptr, &gsize, nullptr, 0, nullptr, nullptr);
	clFlush(env.queue);

	spike::Msg running{};
	running.kind   = spike::MsgKind::Running;
	running.status = err;
	spike::sendMsg(sockFd, running);

	err = clFinish(env.queue);
	spike::Msg done{};
	done.kind   = spike::MsgKind::Done;
	done.status = err;
	std::snprintf(done.text, sizeof(done.text), "clFinish returned %s", clErrName(err).c_str());
	spike::sendMsg(sockFd, done);

	clReleaseKernel(kern);
	clReleaseProgram(prog);
	clReleaseMemObject(buf);
	return 0;
}

// Access invalid memory in one way, and tell whether the kernel ran and where the access went.
int
runFault(int sockFd, ClEnv& env, size_t vramBytes, std::string const& how) {
	if (how == "abort") {  // For the self test: what ROCm's runtime is said to do
		spike::sendMsg(sockFd, spike::Msg{});
		std::abort();
	}
	cl_int err = CL_SUCCESS;
	size_t const bytes = std::max<size_t>(4096, vramBytes);
	cl_mem buf = allocZeroedBuffer(env, bytes, err);
	if (!buf) {
		sendError(sockFd, err, "alloc failed: " + clErrName(err));
		return 1;
	}

	// The address is computed as a number. Else the compiler may use offsets of 32 bits, and 8 GiB past the end is the
	// beginning of the buffer.
	std::string const src = R"CL(
__kernel void bad_mem(__global ulong* buf, ulong base, ulong past, uint writes) {
	ulong id = get_global_id(0);
	buf[id] = 7UL;
	ulong where = (past ? (ulong)buf + past : base) + id * 64UL;
	__global volatile ulong* bad = (__global volatile ulong*)where;
	if (writes) {
		*bad = 0xCAFEBABEUL;
	} else {
		buf[id + 128] = *bad;
	}
	buf[id + 64] = 9UL;
}
)CL";
	std::string log;
	cl_program prog = buildKernel(env, src, log, err);
	if (!prog) {
		sendError(sockFd, err, "build fault failed: " + clErrName(err) + " " + log.substr(0, 120));
		return 1;
	}
	cl_kernel kern = clCreateKernel(prog, "bad_mem", &err);
	cl_ulong const base   = 0x00005EAD00000000ULL;
	cl_ulong const past   = how.rfind("past", 0) == 0 ? (8ULL << 30) : 0;
	cl_uint const  writes = how.find("write") != std::string::npos;
	clSetKernelArg(kern, 0, sizeof(cl_mem), &buf);
	clSetKernelArg(kern, 1, sizeof(base), &base);
	clSetKernelArg(kern, 2, sizeof(past), &past);
	clSetKernelArg(kern, 3, sizeof(writes), &writes);

	spike::sendMsg(sockFd, spike::Msg{});  // Ready

	size_t const gsize = 64;
	err = clEnqueueNDRangeKernel(env.queue, kern, 1, nullptr, &gsize, nullptr, 0, nullptr, nullptr);
	cl_int const finErr = err != CL_SUCCESS ? err : clFinish(env.queue);

	// Is the context still good, did the kernel run, and did the access land in the buffer after all?
	std::vector<uint64_t> content(bytes / sizeof(uint64_t));
	cl_int const readErr = clEnqueueReadBuffer(env.queue, buf, CL_TRUE, 0, bytes, content.data(), 0, nullptr, nullptr);
	size_t hits = 0;
	for (auto const v : content) { hits += v == 0xCAFEBABEULL; }

	spike::Msg done{};
	done.kind   = spike::MsgKind::Done;
	done.status = finErr != CL_SUCCESS ? finErr : readErr;
	std::snprintf(done.text, sizeof(done.text), "clFinish=%s read=%s, before=%s after=%s, landed in the buffer=%zu, value read=0x%llx",
	              clErrName(finErr).c_str(), clErrName(readErr).c_str(), content[5] == 7 ? "ran" : "NOT RUN",
	              content[69] == 9 ? "ran" : "NOT RUN", hits, static_cast<unsigned long long>(content[133]));
	spike::sendMsg(sockFd, done);
	return 0;
}

int
runNeighbor(int sockFd, ClEnv& env) {
	constexpr cl_uint N = 1U << 18;  // 1 MiB
	size_t const bytes  = N * sizeof(cl_uint);

	cl_int err = CL_SUCCESS;
	cl_mem a   = allocZeroedBuffer(env, bytes, err);
	cl_mem b   = allocZeroedBuffer(env, bytes, err);
	cl_mem c   = allocZeroedBuffer(env, bytes, err);
	if (!a || !b || !c) {
		sendError(sockFd, err, "neighbor alloc failed");
		return 1;
	}

	std::string const src = R"CL(
__kernel void vec_add(__global const uint* a, __global const uint* b, __global uint* c, uint seed, uint reps) {
	uint id = get_global_id(0);
	uint acc = a[id] + b[id] + seed;
	for (uint r = 0; r < reps; ++r) {
		acc = acc * 1664525u + 1013904223u;
	}
	c[id] = acc;
}
)CL";
	std::string log;
	cl_program prog = buildKernel(env, src, log, err);
	if (!prog) {
		sendError(sockFd, err, "neighbor build failed");
		return 1;
	}
	cl_kernel kern = clCreateKernel(prog, "vec_add", &err);

	std::vector<cl_uint> ha(N), hb(N), hc(N);
	for (cl_uint i = 0; i < N; ++i) { ha[i] = i * 7U; hb[i] = i ^ 0x55U; }
	clEnqueueWriteBuffer(env.queue, a, CL_TRUE, 0, bytes, ha.data(), 0, nullptr, nullptr);
	clEnqueueWriteBuffer(env.queue, b, CL_TRUE, 0, bytes, hb.data(), 0, nullptr, nullptr);

	spike::Msg ready{};
	ready.kind = spike::MsgKind::Ready;
	spike::sendMsg(sockFd, ready);

	cl_uint const reps = 200;
	// What the loop of the kernel comes to: acc * factor + offset
	cl_uint factor = 1, offset = 0;
	for (cl_uint i = 0; i < reps; ++i) { factor *= 1664525U; offset = offset * 1664525U + 1013904223U; }
	uint64_t iter = 0;
	for (;;) {
		// Non-blocking check for Stop message from driver.
		if (auto const m = spike::recvMsg(sockFd, 0); m && m->kind == spike::MsgKind::Stop) {
			break;
		}
		auto const t0 = Clock::now();
		clSetKernelArg(kern, 0, sizeof(cl_mem), &a);
		clSetKernelArg(kern, 1, sizeof(cl_mem), &b);
		clSetKernelArg(kern, 2, sizeof(cl_mem), &c);
		cl_uint const seed = static_cast<cl_uint>(iter) * 2654435761U + 1U;  // An old result is a wrong one
		clSetKernelArg(kern, 3, sizeof(cl_uint), &seed);
		clSetKernelArg(kern, 4, sizeof(cl_uint), &reps);
		size_t gsize = N;
		err = clEnqueueNDRangeKernel(env.queue, kern, 1, nullptr, &gsize, nullptr, 0, nullptr, nullptr);
		if (err == CL_SUCCESS) {
			err = clEnqueueReadBuffer(env.queue, c, CL_TRUE, 0, bytes, hc.data(), 0, nullptr, nullptr);
		}
		auto const elapsedUs = static_cast<uint64_t>(spike::msSince(t0) * 1000.0);
		++iter;

		int32_t verifyErr = err;
		for (cl_uint i = 0; verifyErr == CL_SUCCESS && i < N; ++i) {
			if (hc[i] != (ha[i] + hb[i] + seed) * factor + offset) { verifyErr = -999; }  // Corrupted output!
		}

		spike::Msg tick{};
		tick.kind   = spike::MsgKind::NeighborTick;
		tick.status = verifyErr;
		tick.val0   = iter;
		tick.val1   = elapsedUs;
		if (!spike::sendMsg(sockFd, tick)) {
			break;
		}
		if (verifyErr != CL_SUCCESS) {
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(15));
	}

	clReleaseKernel(kern);
	clReleaseProgram(prog);
	clReleaseMemObject(a);
	clReleaseMemObject(b);
	clReleaseMemObject(c);
	return 0;
}

int
runAllocTest(int sockFd, ClEnv& env, bool zeroFill, size_t chunkBytes, size_t maxBytes) {
	size_t const maxChunks = maxBytes / chunkBytes;

	std::vector<cl_mem> bufs;
	bufs.reserve(maxChunks);

	cl_int   failErr      = CL_SUCCESS;
	uint64_t failStep     = 0;
	std::string failStage = "none";

	for (size_t i = 0; i < maxChunks; ++i) {
		cl_int err = CL_SUCCESS;
		cl_mem buf = clCreateBuffer(env.context, CL_MEM_READ_WRITE, chunkBytes, nullptr, &err);
		if (err != CL_SUCCESS || !buf) {
			failErr   = err;
			failStep  = i;
			failStage = "clCreateBuffer";
			break;
		}
		if (zeroFill) {
			uint32_t const mark = static_cast<uint32_t>(i) + 1;  // So that it can be told whether it is there
			err = clEnqueueFillBuffer(env.queue, buf, &mark, sizeof(mark), 0, chunkBytes, 0, nullptr, nullptr);
			if (err == CL_SUCCESS) {
				err = clFinish(env.queue);
			}
			if (err != CL_SUCCESS) {
				clReleaseMemObject(buf);
				failErr   = err;
				failStep  = i;
				failStage = "clEnqueueFillBuffer+clFinish";
				break;
			}
		}
		bufs.push_back(buf);
	}

	// A driver can report success for what it did not do
	size_t lost = 0;
	for (size_t i = 0; zeroFill && i < bufs.size(); ++i) {
		uint32_t ends[2]{};
		bool const isRead =
			clEnqueueReadBuffer(env.queue, bufs[i], CL_TRUE, 0, 4, &ends[0], 0, nullptr, nullptr) == CL_SUCCESS &&
			clEnqueueReadBuffer(env.queue, bufs[i], CL_TRUE, chunkBytes - 4, 4, &ends[1], 0, nullptr, nullptr) == CL_SUCCESS;
		if (!isRead || ends[0] != i + 1 || ends[1] != i + 1) { ++lost; }
	}

	spike::Msg done{};
	done.kind   = spike::MsgKind::Done;
	done.status = failErr;
	done.val0   = bufs.size();                  // chunks succeeded
	done.val1   = bufs.size() * chunkBytes;     // bytes succeeded
	done.val2   = failStep;
	std::snprintf(done.text, sizeof(done.text), "stage=%s err=%s chunks=%zu/%zu, without their content=%zu",
	              failStage.c_str(), clErrName(failErr).c_str(), bufs.size(), maxChunks, lost);
	spike::sendMsg(sockFd, done);

	// Wait for driver to inspect RSS/VRAM before releasing.
	(void)spike::recvMsg(sockFd, 5000);
	for (auto* b : bufs) { clReleaseMemObject(b); }
	return 0;
}

int
runBandwidth(int sockFd, int memFd, ClEnv& env, size_t maxBytes) {
	cl_int err = CL_SUCCESS;
	cl_mem buf = allocZeroedBuffer(env, maxBytes, err);
	if (!buf) {
		sendError(sockFd, err, "bandwidth alloc failed: " + clErrName(err));
		return 1;
	}

	void* shm = ::mmap(nullptr, maxBytes, PROT_READ | PROT_WRITE, MAP_SHARED, memFd, 0);
	if (shm == MAP_FAILED) {
		sendError(sockFd, errno, "mmap memfd failed");
		clReleaseMemObject(buf);
		return 1;
	}

	// Also measure direct (no-IPC, no-memfd) bandwidth inside the worker for comparison.
	std::vector<uint8_t> localHost(maxBytes, 0x33);

	spike::Msg ready{};
	ready.kind = spike::MsgKind::Ready;
	spike::sendMsg(sockFd, ready);

	for (;;) {
		auto const req = spike::recvMsg(sockFd, 30000);
		if (!req || req->kind == spike::MsgKind::Stop) {
			break;
		}
		size_t const bytes = static_cast<size_t>(req->val0);
		uint64_t const iters = std::max<uint64_t>(1, req->val1);

		if (req->kind == spike::MsgKind::Ping) {
			// Direct benchmark inside worker (val2: 0=HtoD, 1=DtoH).
			auto const t0 = Clock::now();
			for (uint64_t i = 0; i < iters; ++i) {
				if (req->val2 == 0) {
					err = clEnqueueWriteBuffer(env.queue, buf, CL_TRUE, 0, bytes, localHost.data(), 0, nullptr, nullptr);
				} else {
					err = clEnqueueReadBuffer(env.queue, buf, CL_TRUE, 0, bytes, localHost.data(), 0, nullptr, nullptr);
				}
				if (err != CL_SUCCESS) { break; }
			}
			auto const us = static_cast<uint64_t>(spike::msSince(t0) * 1000.0);
			spike::Msg rep{};
			rep.kind   = spike::MsgKind::Pong;
			rep.status = err;
			rep.val0   = us;
			spike::sendMsg(sockFd, rep);
		} else if (req->kind == spike::MsgKind::HtoD) {
			err = clEnqueueWriteBuffer(env.queue, buf, CL_TRUE, 0, bytes, shm, 0, nullptr, nullptr);
			spike::Msg rep{};
			rep.kind   = spike::MsgKind::Done;
			rep.status = err;
			spike::sendMsg(sockFd, rep);
		} else if (req->kind == spike::MsgKind::DtoH) {
			err = clEnqueueReadBuffer(env.queue, buf, CL_TRUE, 0, bytes, shm, 0, nullptr, nullptr);
			spike::Msg rep{};
			rep.kind   = spike::MsgKind::Done;
			rep.status = err;
			spike::sendMsg(sockFd, rep);
		}
	}

	::munmap(shm, maxBytes);
	clReleaseMemObject(buf);
	return 0;
}

// @return 0 if it was possible, otherwise errno.
int
tryConnect(sockaddr const* addr, socklen_t size) {
	int const fd = ::socket(addr->sa_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int const err = ::connect(fd, addr, size) == 0 ? 0 : errno;
	::close(fd);
	return err;
}

// rules: "r/usr,w/dev/dri". Confined before the first call of OpenCL, so that the driver is loaded that way too.
int
runLandlockTest(int sockFd, uint32_t platIdx, uint32_t devIdx, std::string const& secretPath,
                std::string const& ruleText, bool withScopes, int port) {
	std::vector<std::pair<std::string, bool>> rules;
	std::istringstream list{ruleText};
	for (std::string rule; std::getline(list, rule, ',');) {
		if (!rule.empty()) { rules.emplace_back(rule.substr(1), rule[0] == 'w'); }
	}

	auto const ll = spike::applyLandlock(rules, withScopes);
	if (!ll.applied) {
		sendError(sockFd, ll.err, "Landlock failed: " + ll.detail);
		return 1;
	}

	// What must not be possible. The driver listens at both addresses.
	int const secretFd    = ::open(secretPath.c_str(), O_RDONLY);
	int const secretErrno = secretFd >= 0 ? 0 : errno;
	if (secretFd >= 0) { ::close(secretFd); }
	sockaddr_in tcp{};
	tcp.sin_family      = AF_INET;
	tcp.sin_port        = htons(static_cast<uint16_t>(port));
	tcp.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int const tcpErrno  = tryConnect(reinterpret_cast<sockaddr*>(&tcp), sizeof(tcp));
	sockaddr_un local{};
	local.sun_family = AF_UNIX;
	int const nameSize = std::snprintf(local.sun_path + 1, sizeof(local.sun_path) - 1, "9p-gpu-spike-%d", ::getppid());
	int const localErrno = tryConnect(reinterpret_cast<sockaddr*>(&local),
	                                  static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + nameSize));
	int const signalErrno = ::kill(::getppid(), 0) == 0 ? 0 : errno;

	// Now initialize OpenCL, allocate, zero-fill, compile a kernel, run, and verify.
	ClEnv env{};
	std::string errText;
	cl_int err = initOpenCL(env, platIdx, devIdx, errText);
	if (err != CL_SUCCESS) {
		sendError(sockFd, err, "initOpenCL under Landlock failed: " + errText);
		return 1;
	}

	constexpr cl_uint N = 4096;
	cl_mem a = allocZeroedBuffer(env, N * sizeof(cl_uint), err);
	cl_mem b = allocZeroedBuffer(env, N * sizeof(cl_uint), err);
	if (!a || !b) {
		sendError(sockFd, err, "alloc under Landlock failed: " + clErrName(err));
		return 1;
	}

	std::string const src = R"CL(
__kernel void inc_idx(__global const uint* in, __global uint* out) {
	uint id = get_global_id(0);
	out[id] = in[id] + id + 42u;
}
)CL";
	std::string log;
	cl_program prog = buildKernel(env, unique(src), log, err);
	if (!prog) {
		sendError(sockFd, err, "build under Landlock failed: " + clErrName(err) + " " + log.substr(0, 100));
		clReleaseMemObject(a);
		clReleaseMemObject(b);
		return 1;
	}
	cl_kernel kern = clCreateKernel(prog, "inc_idx", &err);
	clSetKernelArg(kern, 0, sizeof(cl_mem), &a);
	clSetKernelArg(kern, 1, sizeof(cl_mem), &b);
	size_t gsize = N;
	err = clEnqueueNDRangeKernel(env.queue, kern, 1, nullptr, &gsize, nullptr, 0, nullptr, nullptr);
	std::vector<cl_uint> out(N, 0);
	if (err == CL_SUCCESS) {
		err = clEnqueueReadBuffer(env.queue, b, CL_TRUE, 0, N * sizeof(cl_uint), out.data(), 0, nullptr, nullptr);
	}
	bool ok = (err == CL_SUCCESS);
	for (cl_uint i = 0; ok && i < N; ++i) {
		if (out[i] != i + 42U) { ok = false; }
	}

	clReleaseKernel(kern);
	clReleaseProgram(prog);
	clReleaseMemObject(a);
	clReleaseMemObject(b);

	if (!ok) {
		sendError(sockFd, err, "compute/verify under Landlock failed: " + clErrName(err));
		return 1;
	}

	spike::Msg done{};
	done.kind   = spike::MsgKind::Done;
	done.status = 0;
	done.val0   = static_cast<uint64_t>(ll.abiVersion);
	done.val1   = static_cast<uint64_t>(secretErrno);
	done.val2   = secretErrno != 0 && tcpErrno == EACCES && localErrno == EPERM && signalErrno == EPERM;
	std::snprintf(done.text, sizeof(done.text), "ABI v%d; errno of: secret file %d, TCP %d, abstract socket %d, signal %d",
	              ll.abiVersion, secretErrno, tcpErrno, localErrno, signalErrno);
	spike::sendMsg(sockFd, done);
	return 0;
}

}  // namespace

int
main(int argc, char** argv) {
	if (argc < 5) {
		std::fprintf(stderr, "Usage: %s <mode> <sock_fd> <plat_idx> <dev_idx> [args...]\n", argv[0]);
		return 2;
	}

	std::string const mode    = argv[1];
	int const         sockFd  = std::atoi(argv[2]);
	uint32_t const    platIdx = static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10));
	uint32_t const    devIdx  = static_cast<uint32_t>(std::strtoul(argv[4], nullptr, 10));

	if (mode == "landlock") {
		if (argc < 9) {
			sendError(sockFd, EINVAL, "landlock needs secretPath rules scopes port");
			return 2;
		}
		return runLandlockTest(sockFd, platIdx, devIdx, argv[5], argv[6], std::atoi(argv[7]) != 0, std::atoi(argv[8]));
	}

	ClEnv env{};
	std::string errText;
	cl_int const initErr = initOpenCL(env, platIdx, devIdx, errText);
	if (initErr != CL_SUCCESS) {
		sendError(sockFd, initErr, errText);
		return 1;
	}

	if (mode == "info") {
		return runInfo(sockFd, env);
	}
	if (mode == "idle") {
		size_t const bytes = argc >= 6 ? std::strtoull(argv[5], nullptr, 10) : 0;
		return runIdle(sockFd, env, bytes, argc >= 7);
	}
	if (mode == "transfer") {
		size_t const bytes = argc >= 6 ? std::strtoull(argv[5], nullptr, 10) : (64ULL << 20);
		return runTransfer(sockFd, env, bytes);
	}
	if (mode == "compile") {
		size_t const bytes = argc >= 6 ? std::strtoull(argv[5], nullptr, 10) : 0;
		return runCompile(sockFd, env, bytes);
	}
	if (mode == "long-kernel") {
		size_t const bytes = argc >= 6 ? std::strtoull(argv[5], nullptr, 10) : (64ULL << 20);
		return runLongKernel(sockFd, env, bytes);
	}
	if (mode == "hang") {
		size_t const bytes = argc >= 6 ? std::strtoull(argv[5], nullptr, 10) : (64ULL << 20);
		auto const items = argc >= 7 ? std::strtoul(argv[6], nullptr, 10) : 1024UL;
		return runHang(sockFd, env, bytes, static_cast<cl_uint>(std::min<size_t>(items, bytes / sizeof(cl_uint))));
	}
	if (mode == "fault") {
		size_t const bytes = argc >= 6 ? std::strtoull(argv[5], nullptr, 10) : (16ULL << 20);
		return runFault(sockFd, env, bytes, argc >= 7 ? argv[6] : "wild-write");
	}
	if (mode == "neighbor") {
		return runNeighbor(sockFd, env);
	}
	if (mode == "alloc-lazy" || mode == "alloc-zero") {
		size_t const chunkBytes = argc >= 6 ? std::strtoull(argv[5], nullptr, 10) : (256ULL << 20);
		return runAllocTest(sockFd, env, mode == "alloc-zero", chunkBytes, argc >= 7 ? std::strtoull(argv[6], nullptr, 10) : (4ULL << 30));
	}
	if (mode == "bandwidth") {
		if (argc < 7) {
			sendError(sockFd, EINVAL, "bandwidth needs memfd and maxBytes");
			return 2;
		}
		int const    memFd    = std::atoi(argv[5]);
		size_t const maxBytes = std::strtoull(argv[6], nullptr, 10);
		return runBandwidth(sockFd, memFd, env, maxBytes);
	}

	sendError(sockFd, EINVAL, "unknown mode: " + mode);
	return 2;
}
