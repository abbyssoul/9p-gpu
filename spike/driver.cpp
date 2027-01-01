// Phase 0 throwaway spike: supervisor/driver harness.
// Runs the Phase 0 experiments against gpu-spike-worker. What could not be measured is said, and never counted as good:
// the exit code is 1 then, and the problems are listed at the end.
#include "protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/un.h>
#include <sys/utsname.h>

extern char** environ;

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

struct ProcessMem {
	uint64_t rssKiB{0};
	uint64_t pssKiB{0};
	uint64_t privateKiB{0};
	uint64_t drmResidentKiB{0};
};

// Read VmRSS (status), Pss (smaps_rollup), and DRM resident memory (/proc/<pid>/fdinfo/*).
ProcessMem
readProcessMem(pid_t pid) {
	ProcessMem pm{};
	{
		std::ifstream f("/proc/" + std::to_string(pid) + "/status");
		std::string line;
		while (std::getline(f, line)) {
			if (line.rfind("VmRSS:", 0) == 0) {
				std::istringstream iss(line.substr(6));
				iss >> pm.rssKiB;
				break;
			}
		}
	}
	{
		std::ifstream f("/proc/" + std::to_string(pid) + "/smaps_rollup");
		std::string line;
		while (std::getline(f, line)) {
			if (line.rfind("Pss:", 0) == 0) {
				std::istringstream iss(line.substr(4));
				iss >> pm.pssKiB;
			} else if (line.rfind("Private_", 0) == 0) {
				uint64_t kib = 0;
				std::istringstream(line.substr(line.find(':') + 1)) >> kib;
				pm.privateKiB += kib;
			}
		}
	}
	{
		std::error_code ec;
		fs::path fdinfoDir = "/proc/" + std::to_string(pid) + "/fdinfo";
		// Deduplicate by drm-client-id so multiple fds to the same DRM client aren't double-counted.
		std::vector<std::string> seenClients;
		for (auto const& entry : fs::directory_iterator(fdinfoDir, ec)) {
			std::ifstream f(entry.path());
			std::string line;
			std::string clientId;
			uint64_t clientResidentKiB = 0;
			uint64_t clientMemoryKiB = 0;  // The older name of the same. Some drivers have both
			bool isDrm = false;
			while (std::getline(f, line)) {
				if (line.rfind("drm-client-id:", 0) == 0) {
					isDrm    = true;
					clientId = line.substr(14);
				} else if (line.rfind("drm-resident-", 0) == 0 || line.rfind("drm-memory-", 0) == 0) {
					auto const colon = line.find(':');
					if (colon != std::string::npos) {
						std::istringstream iss(line.substr(colon + 1));
						uint64_t val = 0;
						std::string unit;
						iss >> val >> unit;
						if (unit == "MiB") { val *= 1024; }
						else if (unit == "GiB") { val *= 1024 * 1024; }
						else if (unit == "B" || unit.empty()) { val /= 1024; }
						(line[4] == 'r' ? clientResidentKiB : clientMemoryKiB) += val;
					}
				}
			}
			if (isDrm && !clientId.empty()) {
				if (std::find(seenClients.begin(), seenClients.end(), clientId) == seenClients.end()) {
					seenClients.push_back(clientId);
					pm.drmResidentKiB += clientResidentKiB > 0 ? clientResidentKiB : clientMemoryKiB;
				}
			}
		}
	}
	return pm;
}

uint64_t
meminfo(char const* name) {
	std::ifstream f("/proc/meminfo");
	std::string line;
	while (std::getline(f, line)) {
		if (line.rfind(name, 0) == 0) {
			uint64_t kib = 0;
			std::istringstream(line.substr(std::strlen(name))) >> kib;
			return kib * 1024;
		}
	}
	return 0;
}

std::optional<uint64_t>
readNumber(std::string const& path) {
	std::ifstream f(path);
	uint64_t value = 0;
	if (f >> value) { return value; }
	return std::nullopt;
}

// How much memory of the tested GPU is used, by all processes. It is found by the address on the PCI bus.
class Probe {
public:
	explicit Probe(std::string const& pci) {
		auto const* const root = std::getenv("SPIKE_SYSFS");  // Only to test this without such a GPU
		auto const dir = std::string(root ? root : "/sys") + "/bus/pci/devices/" + pci + "/";
		std::error_code ec;
		auto const driver = fs::read_symlink(dir + "driver", ec).filename().string();
		if (!pci.empty() && readNumber(dir + "mem_info_vram_used")) {
			// An APU, or a card that is full, uses memory of the host
			source = dir + "mem_info_{vram,gtt}_used";
			_read  = [dir]() {
				return readNumber(dir + "mem_info_vram_used").value_or(0) + readNumber(dir + "mem_info_gtt_used").value_or(0);
			};
			_readVram = [dir]() { return readNumber(dir + "mem_info_vram_used").value_or(0); };
		} else if (!pci.empty() && openNvml(pci)) {
			source = "NVML of " + pci;
		} else if (driver == "i915") {
			source    = "Shmem in /proc/meminfo, where i915 keeps buffers";
			tolerance = 32ULL << 20;  // Programs of the desktop move it by up to 16 MiB
			_read  = []() { return meminfo("Shmem:"); };
		} else {
			source    = "MemAvailable of the host, NOT PRECISE: no better one for driver '" + driver + "' at '" + pci + "'";
			tolerance = 64ULL << 20;
			_read     = []() { return meminfo("MemTotal:") - meminfo("MemAvailable:"); };
		}
	}

	uint64_t used() const { return _read(); }
	uint64_t usedVram() const { return _readVram ? _readVram() : _read(); }

	std::string source;
	uint64_t    tolerance{8ULL << 20};

private:
	// Without its header: libnvidia-ml comes with the driver, and the declarations of these functions do not change.
	bool openNvml(std::string const& pci) {
		void* const lib = ::dlopen("libnvidia-ml.so.1", RTLD_NOW);
		if (!lib) { return false; }
		auto const init = reinterpret_cast<int (*)()>(::dlsym(lib, "nvmlInit_v2"));
		auto const find = reinterpret_cast<int (*)(char const*, void**)>(::dlsym(lib, "nvmlDeviceGetHandleByPciBusId_v2"));
		auto const info = reinterpret_cast<int (*)(void*, unsigned long long*)>(::dlsym(lib, "nvmlDeviceGetMemoryInfo"));
		void* device = nullptr;
		unsigned long long memory[3]{};  // total, free, used
		if (!init || !find || !info || init() != 0 || find(pci.c_str(), &device) != 0 || info(device, memory) != 0) {
			return false;
		}
		_read = [info, device]() -> uint64_t {
			unsigned long long now[3]{};
			return info(device, now) == 0 ? now[2] : UINT64_MAX / 2;  // An error must not look like free memory
		};
		return true;
	}

	std::function<uint64_t()> _read;
	std::function<uint64_t()> _readVram;
};

struct WorkerProc {
	pid_t pid{-1};
	int   pidfd{-1};
	int   sockFd{-1};
	bool  reaped{false};

	~WorkerProc() { cleanup(); }

	WorkerProc() = default;
	WorkerProc(WorkerProc const&) = delete;
	WorkerProc& operator=(WorkerProc const&) = delete;
	WorkerProc(WorkerProc&& o) noexcept
		: pid(o.pid), pidfd(o.pidfd), sockFd(o.sockFd), reaped(o.reaped), status(o.status), ignoresKill(o.ignoresKill) {
		o.pid = -1; o.pidfd = -1; o.sockFd = -1; o.reaped = true;
	}
	WorkerProc& operator=(WorkerProc&& o) noexcept {
		if (this != &o) {
			cleanup();
			pid = o.pid; pidfd = o.pidfd; sockFd = o.sockFd; reaped = o.reaped; status = o.status; ignoresKill = o.ignoresKill;
			o.pid = -1; o.pidfd = -1; o.sockFd = -1; o.reaped = true;
		}
		return *this;
	}

	bool waitExit(int timeoutMs) {
		if (reaped) { return true; }
		pollfd pfd{pidfd, POLLIN, 0};
		if (::poll(&pfd, 1, timeoutMs) <= 0) { return false; }
		reaped = ::waitpid(pid, &status, WNOHANG) == pid;
		return reaped;
	}

	// A process can be stuck in the kernel for ever. So this does not wait for it for long.
	void cleanup() noexcept {
		if (pid > 0 && !reaped) {
			sendKill();
			if (!waitExit(2000)) { std::fprintf(stderr, "  process %d does not end, and is left behind\n", pid); }
			reaped = true;
		}
		if (pidfd >= 0) { ::close(pidfd); pidfd = -1; }
		if (sockFd >= 0) { ::close(sockFd); sockFd = -1; }
	}

	void sendKill() const noexcept {
		if (!ignoresKill) { spike::pidfdSendSignal(pidfd, SIGKILL); }
	}

	std::string howItEnded() const {
		if (WIFSIGNALED(status)) { return std::string("killed by ") + ::strsignal(WTERMSIG(status)); }
		return "exited with code " + std::to_string(WEXITSTATUS(status));
	}

	int  status{0};
	bool ignoresKill{false};  // For the self test
};

std::optional<WorkerProc>
spawnWorker(std::string const& workerBin, std::string const& mode, uint32_t platIdx, uint32_t devIdx,
            std::vector<std::string> const& extraArgs = {}, int inheritMemFd = -1,
            std::vector<std::string> const* wholeEnv = nullptr) {
	int sv[2]{-1, -1};
	if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		std::perror("socketpair");
		return std::nullopt;
	}
	// Clear CLOEXEC on child's socket end.
	::fcntl(sv[1], F_SETFD, 0);
	if (inheritMemFd >= 0) {
		::fcntl(inheritMemFd, F_SETFD, 0);
	}

	std::vector<std::string> args = {
		workerBin, mode, std::to_string(sv[1]), std::to_string(platIdx), std::to_string(devIdx)
	};
	for (auto const& a : extraArgs) { args.push_back(a); }

	std::vector<char*> argv;
	for (auto& a : args) { argv.push_back(a.data()); }
	argv.push_back(nullptr);

	// That of this process, or only what is given. Both together do not work: the first value of a name counts.
	std::vector<std::string> envStrs;
	if (wholeEnv) {
		envStrs = *wholeEnv;
	} else {
		for (char** e = environ; e && *e; ++e) { envStrs.emplace_back(*e); }
	}
	std::vector<char*> envp;
	for (auto& e : envStrs) { envp.push_back(e.data()); }
	envp.push_back(nullptr);

	pid_t pid = -1;
	int const rc = ::posix_spawn(&pid, workerBin.c_str(), nullptr, nullptr, argv.data(), envp.data());
	::close(sv[1]);
	if (inheritMemFd >= 0) {
		::fcntl(inheritMemFd, F_SETFD, FD_CLOEXEC);
	}
	if (rc != 0) {
		::close(sv[0]);
		std::fprintf(stderr, "posix_spawn failed: %s\n", ::strerror(rc));
		return std::nullopt;
	}

	WorkerProc wp{};
	wp.pid    = pid;
	wp.sockFd = sv[0];
	wp.pidfd  = spike::pidfdOpen(pid, 0);
	wp.reaped = false;
	if (wp.pidfd < 0) {
		std::perror("pidfd_open");
		::kill(pid, SIGKILL);
		wp.reaped = true;
		return std::nullopt;
	}
	return wp;
}

std::vector<std::string> problems;

void
problem(std::string const& text) {
	problems.push_back(text);
	std::cout << "  PROBLEM: " << text << "\n";
}

std::string
formatBytes(uint64_t b) {
	std::ostringstream oss;
	bool const isLarge = b >= (1ULL << 30);
	oss << std::fixed << std::setprecision(isLarge ? 2 : 1)
	    << static_cast<double>(b) / static_cast<double>(isLarge ? 1ULL << 30 : 1ULL << 20) << (isLarge ? " GiB" : " MiB");
	return oss.str();
}

int64_t
mib(uint64_t now, uint64_t before) {
	return static_cast<int64_t>(now - before) / (1 << 20);
}

// Lines of the kernel's log that tell of trouble with a GPU, since this was made.
class KernelLog {
public:
	KernelLog() : _since{std::time(nullptr)} {}

	void report() const {
		if (run("journalctl -k -q -n 1 -o cat 2>/dev/null").empty()) {
			problem("the kernel's log can not be read, so a reset of the GPU would not be seen: join the group adm or systemd-journal");
			return;
		}
		auto const lines = run("journalctl -k -q -o cat --since @" + std::to_string(_since) +
		                       " 2>/dev/null | grep -iE 'gpu (reset|hang)|gpu recovery|resetting|NVRM: Xid|ring .* timeout|"
		                       "\\[gfxhub|page fault|context reset|fence .*expired|wedged' | head -n 12");
		std::cout << "  kernel's log: " << (lines.empty() ? "nothing about a reset, hang or fault\n" : "\n" + lines);
	}

private:
	static std::string run(std::string const& command) {
		std::string text;
		if (FILE* const pipe = ::popen(command.c_str(), "r")) {
			char buf[512];
			while (std::fgets(buf, sizeof(buf), pipe)) { text += std::string("    ") + buf; }
			::pclose(pipe);
		}
		return text;
	}

	std::time_t _since;
};

// A process that computes on the same GPU all the time, and checks each result.
class Neighbor {
public:
	struct Window {
		uint64_t ticks{0};
		double   stallMs{0.0};  // Longest time for one round, also if that has not ended
		double   recoveryMs{-1.0};  // Until the next round was done. Negative: it was not
		int32_t  err{0};
		bool     died{false};
	};

	~Neighbor() { shutdown(); }

	bool start(std::string const& workerBin, uint32_t platIdx, uint32_t devIdx) {
		proc = spawnWorker(workerBin, "neighbor", platIdx, devIdx);
		if (!proc) { return false; }
		auto const m = spike::recvMsg(proc->sockFd, 20000);
		if (!m || m->kind != spike::MsgKind::Ready) { return false; }
		_last   = Clock::now();
		_reader = std::thread([this]() { read(); });
		return true;
	}

	void begin() {
		std::lock_guard const lk(_mu);
		_now = Window{};
	}

	// Wait for a round that began after this, so that a neighbour that is stuck is seen.
	Window end(int timeoutMs = 10000) {
		auto const t0 = Clock::now();
		uint64_t first = 0;
		{
			std::lock_guard const lk(_mu);
			first = _now.ticks;
		}
		for (;;) {
			{
				std::lock_guard const lk(_mu);
				bool const isBack = _now.ticks >= first + 2;
				if (isBack || _now.died || _now.err != 0 || spike::msSince(t0) > timeoutMs) {
					auto result       = _now;
					result.recoveryMs = isBack ? spike::msSince(t0) : -1.0;
					if (!isBack) { result.stallMs = std::max(result.stallMs, spike::msSince(_last)); }
					return result;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	}

	void shutdown() {
		_stop = true;
		if (_reader.joinable()) { _reader.join(); }
		if (proc) { proc->cleanup(); proc.reset(); }
	}

	std::optional<WorkerProc> proc;

private:
	void read() {
		while (!_stop) {
			auto const msg = spike::recvMsg(proc->sockFd, 100);
			std::lock_guard const lk(_mu);
			if (!msg) {
				pollfd pfd{proc->pidfd, POLLIN, 0};
				if (::poll(&pfd, 1, 0) > 0) { _now.died = true; return; }
			} else if (msg->kind == spike::MsgKind::NeighborTick && msg->status == 0) {
				++_now.ticks;
				_last        = Clock::now();
				_now.stallMs = std::max(_now.stallMs, static_cast<double>(msg->val1) / 1000.0);
			} else {
				_now.err = msg->status != 0 ? msg->status : -1;
				return;
			}
		}
	}

	std::thread        _reader;
	std::atomic<bool>  _stop{false};
	std::mutex         _mu;
	Window             _now;
	Clock::time_point  _last;
};

std::ostream&
operator<<(std::ostream& out, Neighbor::Window const& w) {
	out << "rounds=" << w.ticks << " longest=" << w.stallMs << " ms err=" << w.err << " died=" << (w.died ? "YES" : "no");
	return w.recoveryMs < 0 ? out << " NOT BACK" : out << " back=yes";
}

struct Options {
	std::string worker;
	uint32_t    platform{0};
	uint32_t    device{0};
	std::string test{"all"};
	bool        skipHang{false};
	bool        withNeighbor{true};
	int         hangMs{500};
	size_t      vramBytes{0};
	size_t      allocBytes{0};
	uint64_t    globalMemBytes{0};
	bool        isUnified{false};
};

std::optional<WorkerProc>
spawn(Options const& o, std::string const& mode, std::vector<std::string> const& args = {}) {
	return spawnWorker(o.worker, mode, o.platform, o.device, args);
}

// @return The text of why not, or nothing if the message is of that kind.
std::string
expect(WorkerProc& wp, spike::MsgKind kind, int timeoutMs) {
	auto const m = spike::recvMsg(wp.sockFd, timeoutMs);
	if (m && m->kind == kind) { return {}; }
	if (m) { return std::string("it said: ") + m->text; }
	return wp.waitExit(3000) ? wp.howItEnded() : std::string("no answer in time");
}

void
testCost(Options const& o, Probe const& probe) {
	std::cout << "--- [1] Cost of a context: 4 at once, without buffers of the user ---\n";
	for (bool const isUsed : {false, true}) {
		std::cout << (isUsed ? "  after compiling and running one kernel, which no cache had:\n" : "  idle:\n");
		auto const base = probe.used();
		std::vector<WorkerProc> procs;
		for (int i = 0; i < 4; ++i) {
			auto const t0 = Clock::now();
			auto wp = isUsed ? spawn(o, "idle", {"0", "used"}) : spawn(o, "idle", {"0"});
			if (!wp) { problem("cost: not started"); return; }
			if (auto const why = expect(*wp, spike::MsgKind::Ready, 15000); !why.empty()) { problem("cost: " + why); return; }
			auto const startMs = spike::msSince(t0);
			procs.push_back(std::move(*wp));
			auto const pm = readProcessMem(procs.back().pid);
			std::cout << "    " << (i + 1) << ": ready after " << startMs << " ms | RSS=" << pm.rssKiB / 1024 << " PSS="
			          << pm.pssKiB / 1024 << " private=" << pm.privateKiB / 1024 << " MiB | of the GPU: fdinfo="
			          << pm.drmResidentKiB / 1024 << " MiB, all together=" << mib(probe.used(), base) << " MiB\n";
		}
		procs.clear();
		std::this_thread::sleep_for(std::chrono::seconds(2));  // Their memory comes back later than they end
	}
}

struct Killed {
	bool        isGone{false};
	double      exitMs{0.0};
	bool        isReturned{false};
	double      returnMs{0.0};
	int64_t     roseMiB{0};
	int64_t     leftMiB{0};
	std::string early;  // What the worker said before it was killed: it was not at work any more
};

Killed
killAndMeasure(WorkerProc& wp, Probe const& probe, uint64_t base, int exitLimitMs = 15000) {
	Killed k{};
	if (auto const m = spike::recvMsg(wp.sockFd, 0)) {
		k.early = std::string(m->kind == spike::MsgKind::Done ? "finished " : "failed ") + m->text;
	} else if (wp.waitExit(0)) {
		k.early = wp.howItEnded();
	}
	k.roseMiB = mib(probe.used(), base);

	auto const t0 = Clock::now();
	wp.sendKill();
	k.isGone = wp.waitExit(exitLimitMs);
	k.exitMs = spike::msSince(t0);
	// Measured even if the process is stuck. Everything has to be back, with what the context itself took.
	do {
		auto const now = probe.used();
		k.returnMs     = spike::msSince(t0);
		k.leftMiB      = mib(now, base);
		k.isReturned   = now <= base + probe.tolerance;
		if (!k.isReturned) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
	} while (!k.isReturned && k.returnMs < k.exitMs + 5000);
	return k;
}

void
judge(std::string const& name, WorkerProc const& wp, Killed const& k, size_t bytes) {
	if (!k.early.empty()) { problem(name + ": not at work any more when it was killed: " + k.early); }
	if (!k.isGone) { problem(name + ": the process is STUCK"); }
	else if (!WIFSIGNALED(wp.status) || WTERMSIG(wp.status) != SIGKILL) { problem(name + ": " + wp.howItEnded()); }
	if (k.roseMiB < static_cast<int64_t>(bytes >> 20) * 9 / 10) {
		problem(name + ": the probe did not see the buffer (+" + std::to_string(k.roseMiB) + " MiB), so its return means nothing");
	}
	if (!k.isReturned) { problem(name + ": " + std::to_string(k.leftMiB) + " MiB are NOT BACK after 5 s"); }
}

void
judge(std::string const& name, Neighbor::Window const& w) {
	if (w.died || w.err != 0 || w.recoveryMs < 0) { problem(name + ": the neighbour was harmed"); }
}

void
testKill(Options const& o, Probe const& probe) {
	std::cout << "--- [2] SIGKILL with a buffer of " << formatBytes(o.vramBytes) << ", beside a neighbour ---\n";
	KernelLog const log;
	std::optional<Neighbor> neighbor;
	auto const startNeighbor = [&]() {
		neighbor.reset();
		if (!o.withNeighbor) { return; }
		neighbor.emplace();
		if (!neighbor->start(o.worker, o.platform, o.device)) {
			problem("the neighbour does not start");
			neighbor.reset();
			return;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
	};
	startNeighbor();
	if (neighbor) {
		neighbor->begin();
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		std::cout << "  neighbour alone: " << neighbor->end() << "\n";
	}

	struct Scenario { std::string mode; int runMs; std::string items; };
	std::vector<Scenario> scenarios;
	if (o.test != "hang") { scenarios = {{"idle", 100, ""}, {"transfer", 300, ""}, {"compile", 250, ""}, {"long-kernel", 400, ""}}; }
	if (!o.skipHang) { 
		scenarios.push_back({"hang", o.hangMs, "1024"});
		scenarios.push_back({"hang", o.hangMs, "1048576"});  // Enough to fill any GPU, so that nothing runs beside it
	}

	for (auto const& sc : scenarios) {
		auto const name = sc.mode + (sc.items == "1048576" ? " full" : "");
		auto const base = probe.used();
		std::vector<std::string> args = {std::to_string(o.vramBytes)};
		if (!sc.items.empty()) { args.push_back(sc.items); }
		auto wp = spawn(o, sc.mode, args);
		auto why = wp ? expect(*wp, spike::MsgKind::Ready, 20000) : std::string("not started");
		if (neighbor) { neighbor->begin(); }
		if (why.empty() && sc.mode != "idle") { why = expect(*wp, spike::MsgKind::Running, 20000); }
		if (!why.empty()) { problem(name + ": " + why); continue; }
		std::this_thread::sleep_for(std::chrono::milliseconds(sc.runMs));

		auto const k = killAndMeasure(*wp, probe, base);
		std::cout << "  [" << std::left << std::setw(11) << name << "] killed after " << sc.runMs << " ms: gone="
		          << (k.isGone ? "yes" : "NO") << " after " << k.exitMs << " ms | memory +" << k.roseMiB << " MiB, back="
		          << (k.isReturned ? "yes" : "NO") << " after " << k.returnMs << " ms, left " << k.leftMiB << " MiB";
		std::optional<Neighbor::Window> w;
		if (neighbor) {
			w = neighbor->end();
			std::cout << " | neighbour: " << *w;
		}
		std::cout << "\n";
		judge(name, *wp, k, o.vramBytes);
		if (w) {
			judge(name, *w);
			if (w->died || w->err != 0 || w->recoveryMs < 0) { startNeighbor(); }
		}
	}
	log.report();
}

// @return What became of a worker that accesses invalid memory.
std::string
runFault(Options const& o, std::string const& how) {
	auto wp = spawn(o, "fault", {std::to_string(16ULL << 20), how});
	if (!wp) { return "not started"; }
	if (auto const why = expect(*wp, spike::MsgKind::Ready, 20000); !why.empty()) { return "before the kernel: " + why; }
	auto const t0 = Clock::now();
	auto const m  = spike::recvMsg(wp->sockFd, 15000);
	auto const ms = std::to_string(static_cast<int>(spike::msSince(t0))) + " ms: ";
	if (m) { return ms + m->text; }
	// The socket closes before the process has ended
	return ms + (wp->waitExit(3000) ? "the process was " + wp->howItEnded() : "it HANGS");
}

void
testFault(Options const& o) {
	std::cout << "--- [3] A kernel that accesses invalid memory ---\n";
	KernelLog const log;
	for (std::string const how : {"wild-write", "wild-read", "past-write", "past-read"}) {
		Neighbor neighbor;
		bool const hasNeighbor = o.withNeighbor && neighbor.start(o.worker, o.platform, o.device);
		if (o.withNeighbor && !hasNeighbor) { problem("the neighbour does not start"); }
		if (hasNeighbor) { std::this_thread::sleep_for(std::chrono::milliseconds(150)); neighbor.begin(); }
		auto const outcome = runFault(o, how);
		std::cout << "  [" << std::left << std::setw(10) << how << "] " << outcome << "\n";
		if (outcome.find("HANGS") != std::string::npos || outcome.find("before the kernel") != std::string::npos) {
			problem(how + ": " + outcome);
		}
		if (how.find("write") != std::string::npos && outcome.find("buffer=") != std::string::npos &&
		    outcome.find("buffer=0") == std::string::npos) {
			problem(how + ": the write landed in the buffer, so nothing was tested");
		}
		if (hasNeighbor) {
			auto const w = neighbor.end();
			std::cout << "               neighbour: " << w << "\n";
			judge(how, w);
		}
	}
	log.report();
}

void
testAlloc(Options const& o, Probe const& probe) {
	size_t const chunk = 256ULL << 20;
	// Memory of the host must not run out: the kernel would end other programs. So the limit is not reached there.
	size_t const limit = o.allocBytes > 0 ? o.allocBytes
		: o.isUnified ? std::min<size_t>(16ULL << 30, meminfo("MemAvailable:") / 4) : o.globalMemBytes / 4 * 5;
	std::cout << "--- [4] Buffers of 256 MiB, up to " << formatBytes(limit) << " of " << formatBytes(o.globalMemBytes) << " ---\n";
	KernelLog const log;
	for (std::string const mode : {"alloc-lazy", "alloc-zero"}) {
		Neighbor neighbor;
		bool const hasNeighbor = o.withNeighbor && neighbor.start(o.worker, o.platform, o.device);
		auto const base     = probe.used();
		auto const baseVram = probe.usedVram();
		if (hasNeighbor) { neighbor.begin(); }
		auto const t0 = Clock::now();
		auto wp = spawn(o, mode, {std::to_string(chunk), std::to_string(limit)});
		auto const m = wp ? spike::recvMsg(wp->sockFd, 180000) : std::nullopt;
		if (!m || m->kind != spike::MsgKind::Done) {
			problem(mode + ": " + (m ? m->text : wp && wp->waitExit(3000) ? wp->howItEnded() : "no answer in time"));
			continue;
		}
		auto const ms = spike::msSince(t0);
		auto const pm = readProcessMem(wp->pid);
		std::cout << "  [" << mode << "] got " << formatBytes(m->val1) << " in " << ms << " ms, "
		          << (m->status != 0 ? "then an ERROR: " : "LIMIT OF THE TEST, no error: ") << m->text
		          << "\n               the GPU has +" << mib(probe.used(), base) << " MiB, of them in VRAM +"
		          << mib(probe.usedVram(), baseVram) << " MiB | fdinfo=" << pm.drmResidentKiB / 1024 << " MiB\n";
		if (!std::string_view{m->text}.ends_with("content=0")) { problem(mode + ": success was reported, but content is missing"); }
		if (hasNeighbor) {
			auto const w = neighbor.end();
			std::cout << "               neighbour: " << w << "\n";
			judge(mode, w);
		}
		auto const k = killAndMeasure(*wp, probe, base);
		std::cout << "               killed: gone after " << k.exitMs << " ms, memory back=" << (k.isReturned ? "yes" : "NO")
		          << " after " << k.returnMs << " ms\n";
		if (!k.isGone || !k.isReturned) { problem(mode + ": not all came back"); }
		if (m->status == 0 && !o.isUnified && m->val1 > o.globalMemBytes) {
			std::cout << "               NO ERROR, although this is more than the GPU has\n";
		} else if (mode == "alloc-zero" && m->status == 0) {
			problem("whether an error comes in time when memory runs out is NOT ANSWERED: the limit of the test came first");
		}
	}
	log.report();
}

void
testBandwidth(Options const& o) {
	constexpr size_t MaxChunk = 16ULL << 20;
	constexpr int    Runs     = 7;
	std::cout << "--- [5] Transfers, directly and through a memfd: median (lowest to highest) of " << Runs << " runs, GiB/s ---\n";
	int const memFd = spike::createSealedMemfd(MaxChunk);
	void* const shm = memFd < 0 ? MAP_FAILED : ::mmap(nullptr, MaxChunk, PROT_READ | PROT_WRITE, MAP_SHARED, memFd, 0);
	if (shm == MAP_FAILED) { problem("no memfd"); return; }
	auto wp = spawnWorker(o.worker, "bandwidth", o.platform, o.device, {std::to_string(memFd), std::to_string(MaxChunk)}, memFd);
	auto const why = wp ? expect(*wp, spike::MsgKind::Ready, 15000) : std::string("not started");
	if (!why.empty()) { problem("bandwidth: " + why); return; }

	std::vector<uint8_t> client(MaxChunk, 0xA5);
	auto const call = [&](spike::MsgKind kind, uint64_t a, uint64_t b, uint64_t c) -> std::optional<uint64_t> {
		spike::Msg req{};
		req.kind = kind; req.val0 = a; req.val1 = b; req.val2 = c;
		spike::sendMsg(wp->sockFd, req);
		auto const rep = spike::recvMsg(wp->sockFd, 30000);
		if (!rep || rep->status != 0) { return std::nullopt; }
		return rep->val0;
	};
	// @return GiB/s, or 0 if it failed
	auto const measure = [&](size_t chunk, bool isUpload, bool isDirect) {
		uint64_t const iters = (64ULL << 20) / chunk * 2;
		double const   gib   = static_cast<double>(chunk * iters) / (1ULL << 30);
		if (isDirect) {
			auto const us = call(spike::MsgKind::Ping, chunk, iters, isUpload ? 0 : 1);
			return us && *us > 0 ? gib / (static_cast<double>(*us) / 1e6) : 0.0;
		}
		auto const t0 = Clock::now();
		for (uint64_t i = 0; i < iters; ++i) {
			if (isUpload) { std::memcpy(shm, client.data(), chunk); }
			if (!call(isUpload ? spike::MsgKind::HtoD : spike::MsgKind::DtoH, chunk, 1, 0)) { return 0.0; }
			if (!isUpload) { std::memcpy(client.data(), shm, chunk); }
		}
		return gib / (spike::msSince(t0) / 1000.0);
	};

	for (size_t const chunk : {1ULL << 20, 4ULL << 20, 16ULL << 20}) {
		std::cout << "  " << std::right << std::setw(2) << (chunk >> 20) << " MiB";
		for (bool const isUpload : {true, false}) {
			for (bool const isDirect : {true, false}) {
				measure(chunk, isUpload, isDirect);  // The first one is slower: pages are mapped, and clocks go up
				std::vector<double> runs;
				for (int i = 0; i < Runs; ++i) { runs.push_back(measure(chunk, isUpload, isDirect)); }
				std::sort(runs.begin(), runs.end());
				std::cout << " | " << (isUpload ? "to GPU " : "from GPU ") << (isDirect ? "direct " : "memfd ") << runs[Runs / 2]
				          << " (" << runs.front() << " to " << runs.back() << ")";
				if (runs.front() == 0.0) { problem("a transfer failed"); return; }
			}
		}
		std::cout << "\n";
	}
	::munmap(shm, MaxChunk);
	::close(memFd);
}

// Runs a worker that confines itself, with a cache that is empty each time.
struct Confinement {
	Confinement() {
		base = "/tmp/9p-gpu-spike-" + std::to_string(::getpid());
		std::ofstream(base + "-secret.key") << "TOP-SECRET\n";
		// What it must not reach: a TCP port, and a socket with an abstract name
		tcp = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		sockaddr_in in{};
		in.sin_family      = AF_INET;
		in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t size     = sizeof(in);
		bool ok = ::bind(tcp, reinterpret_cast<sockaddr*>(&in), sizeof(in)) == 0 && ::listen(tcp, 128) == 0 &&
		          ::getsockname(tcp, reinterpret_cast<sockaddr*>(&in), &size) == 0;
		port  = ntohs(in.sin_port);
		local = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		sockaddr_un un{};
		un.sun_family = AF_UNIX;
		int const n = std::snprintf(un.sun_path + 1, sizeof(un.sun_path) - 1, "9p-gpu-spike-%d", ::getpid());
		ok = ok && ::bind(local, reinterpret_cast<sockaddr*>(&un), static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + n)) == 0 &&
		     ::listen(local, 128) == 0;
		if (!ok) { problem("landlock: no sockets to test with"); }
	}

	~Confinement() {
		std::error_code ec;
		fs::remove(base + "-secret.key", ec);
		::close(tcp);
		::close(local);
	}

	std::optional<spike::Msg> run(Options const& o, std::vector<std::string> const& rules, bool withScopes) const {
		auto const cache = base + "-cache";
		fs::create_directories(cache);
		std::string text = "w" + cache;
		for (auto const& r : rules) { text += "," + r; }
		// Nothing else of this process's environment, as architecture.md demands
		std::vector<std::string> env = {"HOME=" + cache, "TMPDIR=" + cache, "XDG_CACHE_HOME=" + cache, "NEO_CACHE_DIR=" + cache,
		                                "MESA_SHADER_CACHE_DIR=" + cache, "CUDA_CACHE_PATH=" + cache};
		for (char const* const name : {"LD_LIBRARY_PATH", "OCL_ICD_VENDORS", "RUSTICL_ENABLE", "HSA_OVERRIDE_GFX_VERSION"}) {
			if (auto const* const value = std::getenv(name)) { env.push_back(std::string(name) + "=" + value); }
		}
		auto wp = spawnWorker(o.worker, "landlock", o.platform, o.device,
		                      {base + "-secret.key", text, withScopes ? "1" : "0", std::to_string(port)}, -1, &env);
		auto m = wp ? spike::recvMsg(wp->sockFd, 20000) : std::nullopt;
		if (wp) { wp->cleanup(); }
		std::error_code ec;
		fs::remove_all(cache, ec);
		return m;
	}

	static bool works(std::optional<spike::Msg> const& m) { return m && m->kind == spike::MsgKind::Done; }

	std::string base;
	int         tcp{-1};
	int         local{-1};
	int         port{0};
};

void
testLandlock(Options const& o) {
	std::cout << "--- [6] Confinement by Landlock ---\n";
	// The wider paths come first: if one is not needed, or the narrower ones after it do, it is dropped.
	std::vector<std::string> rules;
	for (char const* const rule : {
		"r/proc", "r/sys", "r/usr", "r/etc", "r/run", "r/sys/devices", "r/sys/class", "r/sys/bus", "r/sys/dev", "r/sys/module",
		"r/sys/devices/system", "r/sys/devices/virtual", "r/sys/class/drm", "r/sys/class/kfd", "r/sys/dev/char", "r/sys/bus/pci",
		"r/proc/self", "r/proc/cpuinfo", "r/proc/meminfo", "r/proc/driver", "r/proc/devices", "r/proc/modules", "r/proc/sys",
		"r/usr/share", "r/usr/local", "r/usr/lib", "r/lib", "r/lib64", "r/opt", "r/etc/OpenCL", "r/etc/ld.so.cache", "r/etc/ld.so.conf",
		"r/etc/ld.so.conf.d", "r/etc/nvidia", "r/etc/libnl", "w/dev/dri", "w/dev/kfd", "w/dev/nvidiactl", "w/dev/nvidia-uvm",
		"w/dev/nvidia-uvm-tools", "w/dev/nvidia-modeset", "w/dev/nvidia0", "w/dev/nvidia1", "w/dev/nvidia2", "w/dev/nvidia3",
		"w/dev/shm", "w/dev/null", "r/dev/urandom"}) {
		if (fs::exists(rule + 1)) { rules.emplace_back(rule); }
	}

	if (auto const* const extra = std::getenv("SPIKE_ALLOW")) { rules.push_back(std::string("r") + extra); }  // A driver elsewhere

	Confinement const confined;
	bool withScopes = true;
	auto m = confined.run(o, rules, withScopes);
	if (!Confinement::works(m)) {
		problem(std::string("landlock: does not work with sockets and signals denied: ") + (m ? m->text : "crash"));
		withScopes = false;
		m = confined.run(o, rules, withScopes);
	}
	if (!Confinement::works(m)) {
		problem(std::string("landlock: does not work even with the whole list: ") + (m ? m->text : "crash"));
		return;
	}
	std::cout << "  with the whole list: works, " << m->text << "\n";
	if (m->val2 == 0) { problem("landlock: not all of these are denied"); }

	for (size_t i = 0; i < rules.size();) {
		auto fewer = rules;
		fewer.erase(fewer.begin() + static_cast<ptrdiff_t>(i));
		if (Confinement::works(confined.run(o, fewer, withScopes))) { rules = fewer; } else { ++i; }
	}
	bool const isStable = Confinement::works(confined.run(o, rules, withScopes)) && Confinement::works(confined.run(o, rules, withScopes));
	std::cout << "  none of these can be left out (r: read and execute, w: also write and ioctl):";
	for (auto const& r : rules) { std::cout << " " << r; }
	std::cout << "\n";
	if (!isStable) { problem("landlock: the short list does not work each time"); }
}

// Cause what the tests look for. If one of these is not noticed, the results of the others are worth nothing.
void
testSelf(Options const& o, Probe const& probe) {
	std::cout << "--- [0] Self test: is trouble noticed? ---\n";
	auto const check = [](std::string const& what, bool isNoticed) {
		std::cout << "  " << (isNoticed ? "noticed: " : "MISSED:  ") << what << "\n";
		if (!isNoticed) { problem("self test: missed " + what); }
	};
	auto const bytes = std::to_string(o.vramBytes);

	check("a worker that aborts", runFault(o, "abort").find("killed by Aborted") != std::string::npos);

	{
		auto const base = probe.used();
		auto wp    = spawn(o, "idle", {bytes});
		auto other = spawn(o, "idle", {bytes});
		if (wp && other && expect(*wp, spike::MsgKind::Ready, 20000).empty() && expect(*other, spike::MsgKind::Ready, 20000).empty()) {
			auto const k = killAndMeasure(*wp, probe, base);
			check("memory that does not come back (" + std::to_string(k.leftMiB) + " MiB)",
			      !k.isReturned && k.leftMiB >= static_cast<int64_t>(o.vramBytes >> 20) * 9 / 10);
		} else {
			problem("self test: no workers");
		}
	}
	{
		auto wp = spawn(o, "idle", {"0"});
		if (wp && expect(*wp, spike::MsgKind::Ready, 20000).empty()) {
			wp->ignoresKill = true;
			auto const t0 = Clock::now();
			auto const k  = killAndMeasure(*wp, probe, probe.used(), 500);
			wp->cleanup();
			check("a process that does not end, without waiting for ever", !k.isGone && spike::msSince(t0) < 10000);
			// It is a healthy one: really end it. Its descriptor is closed, and it ends with its socket.
			int status = 0;
			::waitpid(wp->pid, &status, 0);
		}
	}
	{
		auto wp = spawn(o, "info");  // It answers and ends by itself
		if (wp && expect(*wp, spike::MsgKind::InfoReply, 20000).empty() && wp->waitExit(10000)) {
			check("a worker that had finished before it was killed", !killAndMeasure(*wp, probe, probe.used()).early.empty());
		} else {
			problem("self test: no worker that finishes");
		}
	}
	for (bool const isKilled : {false, true}) {
		Neighbor neighbor;
		if (!neighbor.start(o.worker, o.platform, o.device)) { problem("self test: no neighbour"); return; }
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		neighbor.begin();
		::kill(neighbor.proc->pid, isKilled ? SIGKILL : SIGSTOP);
		auto const w = neighbor.end(1500);
		check(isKilled ? "a neighbour that died" : "a neighbour that is stuck",
		      isKilled ? w.died : w.recoveryMs < 0 && w.stallMs > 1000);
	}
}

int
usage(char const* name, int code) {
	std::printf("Usage: %s [--platform N] [--device N] [--vram-mb N] [--alloc-mb N] [--hang-ms N] [--skip-hang] [--no-neighbor]\n"
	            "          [--test all|self|cost|kill|hang|fault|alloc|bandwidth|landlock]\n", name);
	return code;
}

}  // namespace

int
main(int argc, char** argv) {
	Options o;
	for (int i = 1; i < argc; ++i) {
		std::string const a = argv[i];
		bool const hasValue = i + 1 < argc;
		if (a == "--platform" && hasValue) { o.platform = static_cast<uint32_t>(std::stoul(argv[++i])); }
		else if (a == "--device" && hasValue) { o.device = static_cast<uint32_t>(std::stoul(argv[++i])); }
		else if (a == "--test" && hasValue) { o.test = argv[++i]; }
		else if (a == "--vram-mb" && hasValue) { o.vramBytes = std::stoull(argv[++i]) << 20; }
		else if (a == "--alloc-mb" && hasValue) { o.allocBytes = std::stoull(argv[++i]) << 20; }
		else if (a == "--hang-ms" && hasValue) { o.hangMs = std::stoi(argv[++i]); }
		else if (a == "--skip-hang") { o.skipHang = true; }
		else if (a == "--no-neighbor") { o.withNeighbor = false; }
		else { return usage(argv[0], a == "--help" || a == "-h" ? 0 : 2); }
	}
	std::vector<std::string> const tests = {"all", "self", "cost", "kill", "hang", "fault", "alloc", "bandwidth", "landlock"};
	if (std::find(tests.begin(), tests.end(), o.test) == tests.end()) { return usage(argv[0], 2); }
	o.worker = (fs::read_symlink("/proc/self/exe").parent_path() / "gpu-spike-worker").string();
	std::cout << std::fixed << std::setprecision(1);

	auto wp = spawn(o, "info");
	auto const info = wp ? spike::recvMsg(wp->sockFd, 20000) : std::nullopt;
	auto const bus  = info && info->kind == spike::MsgKind::InfoReply ? spike::recvMsg(wp->sockFd, 5000) : std::nullopt;
	if (!bus) {
		std::cerr << "No OpenCL device: " << (info ? info->text : "no answer") << "\n";
		return 1;
	}
	wp.reset();
	o.globalMemBytes = info->val0;
	o.isUnified      = bus->val0 != 0;
	if (o.vramBytes == 0) { o.vramBytes = std::min<size_t>(256ULL << 20, std::max<size_t>(16ULL << 20, o.globalMemBytes / 8)); }
	Probe const probe{bus->text};

	utsname u{};
	::uname(&u);
	std::cout << "=== 9p-gpu Phase 0 Spike ===\n"
	          << "Kernel:  " << u.sysname << " " << u.release << " " << u.machine << "\n"
	          << "OpenCL:  " << info->text << "\n"
	          << "Device:  " << bus->text << ", " << formatBytes(info->val0) << (o.isUnified ? " shared with the host" : " of its own")
	          << ", at most " << formatBytes(info->val1) << " for a buffer, " << info->val2 << " compute units\n"
	          << "Memory:  " << probe.source << ", back means within " << (probe.tolerance >> 20) << " MiB\n";
	double load = 0.0;
	::getloadavg(&load, 1);
	std::cout << "Load:    " << load << " of " << std::thread::hardware_concurrency() << " processors\n\n";
	if (load > 3.0) { problem("other programs keep this computer busy: times and bandwidths are not good for comparing"); }

	auto const wants = [&](char const* name) { return o.test == "all" || o.test == name; };
	if (wants("self")) { testSelf(o, probe); std::cout << "\n"; }
	if (wants("cost")) { testCost(o, probe); std::cout << "\n"; }
	if (wants("kill") || o.test == "hang") { testKill(o, probe); std::cout << "\n"; }
	if (wants("fault")) { testFault(o); std::cout << "\n"; }
	if (wants("alloc")) { testAlloc(o, probe); std::cout << "\n"; }
	if (wants("bandwidth")) { testBandwidth(o); std::cout << "\n"; }
	if (wants("landlock")) { testLandlock(o); std::cout << "\n"; }

	std::cout << "=== " << problems.size() << " problem(s) ===\n";
	for (auto const& p : problems) { std::cout << "- " << p << "\n"; }
	return problems.empty() ? 0 : 1;
}
