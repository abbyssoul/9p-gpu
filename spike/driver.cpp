// Phase 0 throwaway spike: supervisor/driver harness.
// Runs all 7 Phase 0 experiments against gpu-spike-worker and prints structured measurements.
#include "protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <spawn.h>
#include <sys/utsname.h>

extern char** environ;

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

struct ProcessMem {
	uint64_t rssKiB{0};
	uint64_t pssKiB{0};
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
				break;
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
			bool isDrm = false;
			while (std::getline(f, line)) {
				if (line.rfind("drm-client-id:", 0) == 0) {
					isDrm    = true;
					clientId = line.substr(14);
				} else if (line.rfind("drm-resident-", 0) == 0 || line.rfind("drm-memory-vram:", 0) == 0) {
					auto const colon = line.find(':');
					if (colon != std::string::npos) {
						std::istringstream iss(line.substr(colon + 1));
						uint64_t val = 0;
						std::string unit;
						iss >> val >> unit;
						if (unit == "MiB") { val *= 1024; }
						else if (unit == "GiB") { val *= 1024 * 1024; }
						else if (unit == "B" || unit.empty()) { val /= 1024; }
						clientResidentKiB += val;
					}
				}
			}
			if (isDrm && !clientId.empty()) {
				if (std::find(seenClients.begin(), seenClients.end(), clientId) == seenClients.end()) {
					seenClients.push_back(clientId);
					pm.drmResidentKiB += clientResidentKiB;
				}
			}
		}
	}
	return pm;
}

// System-wide VRAM reading: prefers AMD sysfs, falls back to nvidia-smi, or none (Intel unified RAM uses fdinfo/MemAvailable).
struct SystemVram {
	std::string source{"none"};
	uint64_t    usedBytes{0};
	bool        valid{false};
};

SystemVram
readSystemVram() {
	SystemVram res{};
	// 1. AMD amdgpu sysfs
	std::error_code ec;
	for (auto const& entry : fs::directory_iterator("/sys/class/drm", ec)) {
		auto const name = entry.path().filename().string();
		if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) {
			continue;
		}
		auto const p = entry.path() / "device" / "mem_info_vram_used";
		if (fs::exists(p, ec)) {
			std::ifstream f(p);
			uint64_t bytes = 0;
			if (f >> bytes) {
				res.source    = p.string();
				res.usedBytes = bytes;
				res.valid     = true;
				return res;
			}
		}
	}
	// 2. NVIDIA nvidia-smi
	if (FILE* pipe = ::popen("nvidia-smi --query-gpu=memory.used --format=csv,noheader,nounits 2>/dev/null", "r")) {
		char buf[128]{};
		if (std::fgets(buf, sizeof(buf), pipe)) {
			char* end = nullptr;
			auto const mib = std::strtoull(buf, &end, 10);
			if (end != buf) {
				res.source    = "nvidia-smi";
				res.usedBytes = mib * 1024ULL * 1024ULL;
				res.valid     = true;
			}
		}
		::pclose(pipe);
		if (res.valid) { return res; }
	}
	// 3. Fallback: Linux MemAvailable delta (for integrated GPUs sharing host RAM, e.g. Intel Iris Xe)
	std::ifstream mi("/proc/meminfo");
	std::string line;
	uint64_t memTotalKiB = 0, memAvailKiB = 0;
	while (std::getline(mi, line)) {
		if (line.rfind("MemTotal:", 0) == 0) { std::istringstream(line.substr(9)) >> memTotalKiB; }
		if (line.rfind("MemAvailable:", 0) == 0) { std::istringstream(line.substr(13)) >> memAvailKiB; }
	}
	if (memTotalKiB > memAvailKiB) {
		res.source    = "/proc/meminfo(used)";
		res.usedBytes = (memTotalKiB - memAvailKiB) * 1024ULL;
		res.valid     = true;
	}
	return res;
}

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
		: pid(o.pid), pidfd(o.pidfd), sockFd(o.sockFd), reaped(o.reaped) {
		o.pid = -1; o.pidfd = -1; o.sockFd = -1; o.reaped = true;
	}
	WorkerProc& operator=(WorkerProc&& o) noexcept {
		if (this != &o) {
			cleanup();
			pid = o.pid; pidfd = o.pidfd; sockFd = o.sockFd; reaped = o.reaped;
			o.pid = -1; o.pidfd = -1; o.sockFd = -1; o.reaped = true;
		}
		return *this;
	}

	void cleanup() noexcept {
		if (pid > 0 && !reaped) {
			if (pidfd >= 0) {
				spike::pidfdSendSignal(pidfd, SIGKILL);
			} else {
				::kill(pid, SIGKILL);
			}
			int st = 0;
			::waitpid(pid, &st, 0);
			reaped = true;
		}
		if (pidfd >= 0) { ::close(pidfd); pidfd = -1; }
		if (sockFd >= 0) { ::close(sockFd); sockFd = -1; }
	}
};

std::optional<WorkerProc>
spawnWorker(std::string const& workerBin, std::string const& mode, uint32_t platIdx, uint32_t devIdx,
            std::vector<std::string> const& extraArgs = {}, int inheritMemFd = -1,
            std::vector<std::string> const& extraEnv = {}) {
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

	// Build environment (preserve existing + append extraEnv).
	std::vector<std::string> envStrs;
	for (char** e = environ; e && *e; ++e) { envStrs.emplace_back(*e); }
	for (auto const& e : extraEnv) { envStrs.push_back(e); }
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
	return wp;
}

struct KillResult {
	bool   reaped{false};
	double pidfdReadyMs{0.0};
	double vramReclaimMs{0.0};
	int    waitStatus{0};
	uint64_t vramBeforeMiB{0};
	uint64_t vramPeakMiB{0};
	uint64_t vramAfterMiB{0};
	bool   vramReturned{false};
};

KillResult
killAndMeasure(WorkerProc& wp, uint64_t baselineVramBytes, uint64_t allocatedBytes, bool hasExactVram) {
	KillResult kr{};
	auto const vPeak = readSystemVram();
	kr.vramBeforeMiB = baselineVramBytes >> 20;
	kr.vramPeakMiB   = vPeak.usedBytes >> 20;

	auto const tKill = Clock::now();
	if (wp.pidfd >= 0) {
		spike::pidfdSendSignal(wp.pidfd, SIGKILL);
	} else {
		::kill(wp.pid, SIGKILL);
	}

	// Wait up to 15 s for pidfd to become readable (process exited).
	if (wp.pidfd >= 0) {
		pollfd pfd{};
		pfd.fd     = wp.pidfd;
		pfd.events = POLLIN;
		int const prc = ::poll(&pfd, 1, 15000);
		if (prc > 0) {
			kr.pidfdReadyMs = spike::msSince(tKill);
			::waitpid(wp.pid, &kr.waitStatus, WNOHANG);
			wp.reaped = true;
			kr.reaped = true;
		}
	} else {
		::waitpid(wp.pid, &kr.waitStatus, 0);
		kr.pidfdReadyMs = spike::msSince(tKill);
		wp.reaped = true;
		kr.reaped = true;
	}

	// Poll up to 5 s for VRAM to return near baseline (within 32 MiB tolerance).
	auto const threshold = baselineVramBytes + std::max<uint64_t>(32ULL << 20, allocatedBytes / 4);
	auto const tVramEnd  = tKill + std::chrono::seconds(5);
	for (;;) {
		auto const vNow = readSystemVram();
		kr.vramAfterMiB = vNow.usedBytes >> 20;
		if (vNow.usedBytes <= threshold) {
			kr.vramReclaimMs = spike::msSince(tKill);
			kr.vramReturned  = true;
			break;
		}
		if (Clock::now() >= tVramEnd) {
			kr.vramReclaimMs = spike::msSince(tKill);
			kr.vramReturned  = !hasExactVram;  // On shared-RAM hosts, other processes may move MemAvailable.
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return kr;
}

// Background co-tenant monitor.
struct NeighborMonitor {
	std::optional<WorkerProc> proc;
	std::thread               reader;
	std::atomic<bool>         stop{false};
	std::mutex                mu;
	uint64_t                  ticks{0};
	double                    maxLatMs{0.0};
	double                    sumLatMs{0.0};
	int32_t                   firstErr{0};
	bool                      died{false};

	bool start(std::string const& workerBin, uint32_t platIdx, uint32_t devIdx) {
		proc = spawnWorker(workerBin, "neighbor", platIdx, devIdx);
		if (!proc) { return false; }
		auto const m = spike::recvMsg(proc->sockFd, 10000);
		if (!m || m->kind != spike::MsgKind::Ready) {
			return false;
		}
		reader = std::thread([this]() {
			while (!stop.load()) {
				auto const msg = spike::recvMsg(proc->sockFd, 200);
				if (!msg) {
					if (proc->pidfd >= 0) {
						pollfd pfd{proc->pidfd, POLLIN, 0};
						if (::poll(&pfd, 1, 0) > 0) {
							std::lock_guard lk(mu);
							died = true;
							break;
						}
					}
					continue;
				}
				if (msg->kind == spike::MsgKind::NeighborTick) {
					std::lock_guard lk(mu);
					++ticks;
					double const ms = static_cast<double>(msg->val1) / 1000.0;
					maxLatMs = std::max(maxLatMs, ms);
					sumLatMs += ms;
					if (msg->status != 0 && firstErr == 0) {
						firstErr = msg->status;
					}
				} else if (msg->kind == spike::MsgKind::Error) {
					std::lock_guard lk(mu);
					firstErr = msg->status != 0 ? msg->status : -1;
					break;
				}
			}
		});
		return true;
	}

	struct WindowStats {
		uint64_t ticks{0};
		double   avgMs{0.0};
		double   maxMs{0.0};
		int32_t  err{0};
		bool     died{false};
	};

	WindowStats resetWindow() {
		std::lock_guard lk(mu);
		WindowStats s{};
		s.ticks = ticks;
		s.avgMs = ticks > 0 ? sumLatMs / static_cast<double>(ticks) : 0.0;
		s.maxMs = maxLatMs;
		s.err   = firstErr;
		s.died  = died;
		ticks = 0; maxLatMs = 0.0; sumLatMs = 0.0;
		return s;
	}

	void shutdown() {
		stop.store(true);
		if (proc && proc->sockFd >= 0) {
			spike::Msg m{};
			m.kind = spike::MsgKind::Stop;
			spike::sendMsg(proc->sockFd, m);
		}
		if (reader.joinable()) { reader.join(); }
		if (proc) { proc->cleanup(); proc.reset(); }
	}
};

std::string
formatBytes(uint64_t b) {
	std::ostringstream oss;
	if (b >= (1ULL << 30)) {
		oss << std::fixed << std::setprecision(2) << (static_cast<double>(b) / (1ULL << 30)) << " GiB";
	} else {
		oss << std::fixed << std::setprecision(1) << (static_cast<double>(b) / (1ULL << 20)) << " MiB";
	}
	return oss.str();
}

}  // namespace

int
main(int argc, char** argv) {
	uint32_t    platIdx      = 0;
	uint32_t    devIdx       = 0;
	std::string onlyTest     = "all";
	bool        skipHang     = false;
	bool        withNeighbor = true;
	size_t      vramMbArg    = 0;

	for (int i = 1; i < argc; ++i) {
		std::string const a = argv[i];
		if (a == "--platform" && i + 1 < argc) { platIdx = std::stoul(argv[++i]); }
		else if (a == "--device" && i + 1 < argc) { devIdx = std::stoul(argv[++i]); }
		else if (a == "--test" && i + 1 < argc) { onlyTest = argv[++i]; }
		else if (a == "--vram-mb" && i + 1 < argc) { vramMbArg = std::stoull(argv[++i]); }
		else if (a == "--skip-hang") { skipHang = true; }
		else if (a == "--no-neighbor") { withNeighbor = false; }
		else if (a == "--help" || a == "-h") {
			std::printf("Usage: %s [--platform N] [--device N] [--vram-mb N] [--skip-hang] [--no-neighbor]\n"
			            "          [--test all|cost|kill|fault|alloc|bandwidth|landlock]\n", argv[0]);
			return 0;
		}
	}

	fs::path const selfDir   = fs::weakly_canonical(argv[0]).parent_path();
	std::string const worker = (selfDir / "gpu-spike-worker").string();

	utsname u{};
	::uname(&u);
	auto const vramProbe = readSystemVram();
	bool const exactVram = (vramProbe.source != "/proc/meminfo(used)" && vramProbe.valid);

	std::cout << "=== 9p-gpu Phase 0 Spike ===\n";
	std::cout << "Host:       " << u.nodename << " (" << u.sysname << " " << u.release << " " << u.machine << ")\n";
	std::cout << "VRAM probe: " << vramProbe.source << (exactVram ? " (exact)" : " (host-RAM fallback; DRM fdinfo used per-pid)") << "\n";

	// 0. Device Info
	uint64_t globalMemBytes = 0;
	{
		auto wp = spawnWorker(worker, "info", platIdx, devIdx);
		if (!wp) { return 1; }
		auto const m = spike::recvMsg(wp->sockFd, 10000);
		if (!m || m->kind != spike::MsgKind::InfoReply) {
			std::cerr << "Failed to query OpenCL device: " << (m ? m->text : "timeout/eof") << "\n";
			return 1;
		}
		globalMemBytes = m->val0;
		std::cout << "OpenCL:     " << m->text << "\n";
		std::cout << "GlobalMem:  " << formatBytes(m->val0) << " | MaxAlloc: " << formatBytes(m->val1)
		          << " | CUs: " << m->val2 << "\n\n";
	}

	size_t const killVramBytes = vramMbArg > 0
		? (vramMbArg << 20)
		: std::min<size_t>(256ULL << 20, std::max<size_t>(16ULL << 20, globalMemBytes / 8));

	auto shouldRun = [&](std::string const& name) { return onlyTest == "all" || onlyTest == name; };

	// 1. Per-context cost (startup time, RSS/PSS, DRM resident, VRAM delta)
	if (shouldRun("cost")) {
		std::cout << "--- [1] Per-Context Cost (4 concurrent idle workers, 0-byte user alloc) ---\n";
		auto const baseVram = readSystemVram().usedBytes;
		std::vector<WorkerProc> procs;
		for (int i = 0; i < 4; ++i) {
			auto const t0 = Clock::now();
			auto wp = spawnWorker(worker, "idle", platIdx, devIdx, {"0"});
			if (!wp) { break; }
			auto const m = spike::recvMsg(wp->sockFd, 15000);
			auto const startMs = spike::msSince(t0);
			if (!m || m->kind != spike::MsgKind::Ready) {
				std::cout << "  worker " << (i + 1) << ": FAILED (" << (m ? m->text : "timeout") << ")\n";
				break;
			}
			auto const pm = readProcessMem(wp->pid);
			auto const curVram = readSystemVram().usedBytes;
			int64_t const vramDeltaMiB = static_cast<int64_t>(curVram - baseVram) / (1024 * 1024);
			std::cout << "  worker " << (i + 1) << ": start=" << std::fixed << std::setprecision(1) << startMs
			          << " ms | VmRSS=" << (pm.rssKiB / 1024.0) << " MiB | PSS=" << (pm.pssKiB / 1024.0)
			          << " MiB | drm-fdinfo=" << (pm.drmResidentKiB / 1024.0) << " MiB | sys-vram-delta="
			          << vramDeltaMiB << " MiB\n";
			procs.push_back(std::move(*wp));
		}
		procs.clear();
		std::cout << "\n";
	}

	// 2. SIGKILL tests across 5 states (+ optional co-tenant neighbor)
	if (shouldRun("kill") || onlyTest == "hang") {
		std::cout << "--- [2] SIGKILL Teardown & Co-Tenant Isolation (buffer=" << formatBytes(killVramBytes) << ") ---\n";
		NeighborMonitor neighbor;
		bool neighborActive = false;
		if (withNeighbor) {
			neighborActive = neighbor.start(worker, platIdx, devIdx);
			std::cout << "  neighbor worker: " << (neighborActive ? "running" : "FAILED TO START") << "\n";
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			auto const baselineN = neighbor.resetWindow();
			std::cout << "  neighbor baseline: ticks=" << baselineN.ticks << " avg=" << std::fixed
			          << std::setprecision(1) << baselineN.avgMs << " ms max=" << baselineN.maxMs << " ms\n";
		}

		struct Scenario {
			std::string mode;
			int         runDelayMs;
			bool        waitForRunning;
		};
		std::vector<Scenario> scenarios;
		if (onlyTest == "hang") {
			scenarios.push_back({"hang", 500, true});
		} else {
			scenarios = {
				{"idle",        100, false},
				{"transfer",    300, true},
				{"compile",     250, true},
				{"long-kernel", 400, true},
			};
			if (!skipHang) {
				scenarios.push_back({"hang", 500, true});
			}
		}

		for (auto const& sc : scenarios) {
			if (neighborActive) { neighbor.resetWindow(); }
			auto const baseVram = readSystemVram().usedBytes;
			auto wp = spawnWorker(worker, sc.mode, platIdx, devIdx, {std::to_string(killVramBytes)});
			if (!wp) {
				std::cout << "  [" << sc.mode << "] spawn failed\n";
				continue;
			}
			auto const ready = spike::recvMsg(wp->sockFd, 20000);
			if (!ready || ready->kind != spike::MsgKind::Ready) {
				std::cout << "  [" << sc.mode << "] ready failed: " << (ready ? ready->text : "timeout") << "\n";
				continue;
			}
			if (sc.waitForRunning) {
				auto const run = spike::recvMsg(wp->sockFd, 20000);
				if (!run || run->kind != spike::MsgKind::Running) {
					std::cout << "  [" << sc.mode << "] running failed: " << (run ? run->text : "timeout") << "\n";
					continue;
				}
			}
			auto const pmBefore = readProcessMem(wp->pid);
			std::this_thread::sleep_for(std::chrono::milliseconds(sc.runDelayMs));

			auto const kr = killAndMeasure(*wp, baseVram, killVramBytes, exactVram);
			std::this_thread::sleep_for(std::chrono::milliseconds(200));

			std::cout << "  [" << std::left << std::setw(11) << sc.mode << "] "
			          << "reaped=" << (kr.reaped ? "YES" : "STUCK(>15s)")
			          << " exit=" << std::fixed << std::setprecision(1) << kr.pidfdReadyMs << " ms"
			          << " | drm-before=" << (pmBefore.drmResidentKiB / 1024.0) << " MiB"
			          << " | sysVRAM(base/peak/after)=" << kr.vramBeforeMiB << "/" << kr.vramPeakMiB << "/"
			          << kr.vramAfterMiB << " MiB";
			std::cout << " (reclaim=" << kr.vramReclaimMs << " ms, ok=" << (kr.vramReturned ? "yes" : "NO") << ")";
			if (neighborActive) {
				auto const nw = neighbor.resetWindow();
				std::cout << " | neighbor: ticks=" << nw.ticks << " max=" << nw.maxMs << " ms"
				          << " err=" << nw.err << " died=" << (nw.died ? "YES" : "no");
				if (nw.died || nw.err != 0) {
					// Restart neighbor if the previous scenario killed it.
					neighbor.shutdown();
					neighborActive = neighbor.start(worker, platIdx, devIdx);
				}
			}
			std::cout << "\n";
		}

		if (neighborActive) { neighbor.shutdown(); }
		std::cout << "\n";
	}

	// 3. Invalid GPU memory fault isolation
	if (shouldRun("fault")) {
		std::cout << "--- [3] Invalid Memory Access (GPU Fault) Isolation ---\n";
		NeighborMonitor neighbor;
		bool neighborActive = withNeighbor && neighbor.start(worker, platIdx, devIdx);
		if (neighborActive) {
			std::this_thread::sleep_for(std::chrono::milliseconds(150));
			neighbor.resetWindow();
		}

		auto wp = spawnWorker(worker, "fault", platIdx, devIdx, {std::to_string(16ULL << 20)});
		if (wp) {
			auto const ready = spike::recvMsg(wp->sockFd, 15000);
			auto const run   = ready ? spike::recvMsg(wp->sockFd, 15000) : std::nullopt;
			if (run && run->kind == spike::MsgKind::Running) {
				auto const t0 = Clock::now();
				auto const done = spike::recvMsg(wp->sockFd, 15000);
				auto const elapsedMs = spike::msSince(t0);
				int wst = 0;
				pid_t const wrc = ::waitpid(wp->pid, &wst, WNOHANG);
				std::cout << "  fault worker (" << std::fixed << std::setprecision(1) << elapsedMs << " ms): ";
				if (done) {
					std::cout << "replied status=" << done->status << " (" << done->text << ")";
				} else if (wrc == wp->pid) {
					wp->reaped = true;
					if (WIFSIGNALED(wst)) {
						std::cout << "killed by signal " << WTERMSIG(wst);
					} else {
						std::cout << "exited with code " << WEXITSTATUS(wst);
					}
				} else {
					std::cout << "timed out / hung (>15s)";
				}
				std::cout << "\n";
			} else {
				std::cout << "  fault worker failed before running: " << (ready ? ready->text : "timeout") << "\n";
			}
			wp->cleanup();
		}
		if (neighborActive) {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			auto const nw = neighbor.resetWindow();
			std::cout << "  neighbor during fault: ticks=" << nw.ticks << " max=" << std::fixed
			          << std::setprecision(1) << nw.maxMs << " ms err=" << nw.err
			          << " died=" << (nw.died ? "YES" : "no") << "\n";
			neighbor.shutdown();
		}
		std::cout << "\n";
	}

	// 4. Zero-fill allocation materialization test
	if (shouldRun("alloc")) {
		size_t const chunkBytes = std::min<size_t>(256ULL << 20, std::max<size_t>(64ULL << 20, globalMemBytes / 16));
		std::cout << "--- [4] Lazy vs Zero-Fill Allocation (chunk=" << formatBytes(chunkBytes) << ") ---\n";
		for (char const* m : {"alloc-lazy", "alloc-zero"}) {
			auto const baseVram = readSystemVram().usedBytes;
			auto wp = spawnWorker(worker, m, platIdx, devIdx, {std::to_string(chunkBytes)});
			if (!wp) { continue; }
			auto const done = spike::recvMsg(wp->sockFd, 60000);
			if (done && done->kind == spike::MsgKind::Done) {
				auto const pm = readProcessMem(wp->pid);
				auto const peakVram = readSystemVram().usedBytes;
				std::cout << "  [" << m << "] allocated=" << formatBytes(done->val1) << " (" << done->text << ")"
				          << " | drm-fdinfo=" << std::fixed << std::setprecision(1) << (pm.drmResidentKiB / 1024.0)
				          << " MiB | sysVRAM-delta=" << (static_cast<int64_t>(peakVram - baseVram) / (1024 * 1024))
				          << " MiB\n";
			} else {
				std::cout << "  [" << m << "] failed: " << (done ? done->text : "timeout/crash") << "\n";
			}
			spike::Msg stop{}; stop.kind = spike::MsgKind::Stop;
			spike::sendMsg(wp->sockFd, stop);
			wp->cleanup();
		}
		std::cout << "\n";
	}

	// 5. memfd extra-copy bandwidth cost
	if (shouldRun("bandwidth")) {
		constexpr size_t MaxChunk = 16ULL << 20;
		std::cout << "--- [5] Direct vs memfd+IPC Transfer Bandwidth ---\n";
		int const memFd = spike::createSealedMemfd(MaxChunk);
		if (memFd < 0) {
			std::perror("createSealedMemfd");
		} else {
			void* shm = ::mmap(nullptr, MaxChunk, PROT_READ | PROT_WRITE, MAP_SHARED, memFd, 0);
			auto wp = spawnWorker(worker, "bandwidth", platIdx, devIdx,
			                      {std::to_string(memFd), std::to_string(MaxChunk)}, memFd);
			auto const ready = wp ? spike::recvMsg(wp->sockFd, 15000) : std::nullopt;
			if (wp && ready && ready->kind == spike::MsgKind::Ready && shm != MAP_FAILED) {
				std::vector<uint8_t> clientBuf(MaxChunk, 0xA5);
				for (size_t const chunk : {1ULL << 20, 4ULL << 20, 16ULL << 20}) {
					uint64_t const iters = (chunk <= (1ULL << 20)) ? 64 : (chunk <= (4ULL << 20) ? 32 : 16);
					double const totalGiB = static_cast<double>(chunk * iters) / (1024.0 * 1024.0 * 1024.0);

					// Direct HtoD & DtoH
					auto benchDirect = [&](uint64_t dir) -> double {
						spike::Msg req{}; req.kind = spike::MsgKind::Ping;
						req.val0 = chunk; req.val1 = iters; req.val2 = dir;
						spike::sendMsg(wp->sockFd, req);
						auto const rep = spike::recvMsg(wp->sockFd, 30000);
						if (!rep || rep->status != 0 || rep->val0 == 0) { return 0.0; }
						return totalGiB / (static_cast<double>(rep->val0) / 1e6);
					};
					// memfd + IPC HtoD & DtoH (includes daemon memcpy into/out of memfd + socketpair round trip)
					auto benchIpc = [&](spike::MsgKind kind) -> double {
						auto const t0 = Clock::now();
						for (uint64_t i = 0; i < iters; ++i) {
							if (kind == spike::MsgKind::HtoD) {
								std::memcpy(shm, clientBuf.data(), chunk);
							}
							spike::Msg req{}; req.kind = kind; req.val0 = chunk; req.val1 = 1;
							spike::sendMsg(wp->sockFd, req);
							auto const rep = spike::recvMsg(wp->sockFd, 30000);
							if (!rep || rep->status != 0) { return 0.0; }
							if (kind == spike::MsgKind::DtoH) {
								std::memcpy(clientBuf.data(), shm, chunk);
							}
						}
						double const secs = spike::msSince(t0) / 1000.0;
						return secs > 0.0 ? totalGiB / secs : 0.0;
					};

					double const dH2D = benchDirect(0);
					double const iH2D = benchIpc(spike::MsgKind::HtoD);
					double const dD2H = benchDirect(1);
					double const iD2H = benchIpc(spike::MsgKind::DtoH);
					std::cout << "  chunk=" << std::setw(2) << (chunk >> 20) << " MiB | "
					          << "HtoD direct=" << std::fixed << std::setprecision(2) << dH2D
					          << " GiB/s, memfd+IPC=" << iH2D << " GiB/s | "
					          << "DtoH direct=" << dD2H << " GiB/s, memfd+IPC=" << iD2H << " GiB/s\n";
				}
				spike::Msg stop{}; stop.kind = spike::MsgKind::Stop;
				spike::sendMsg(wp->sockFd, stop);
			} else {
				std::cout << "  bandwidth worker failed: " << (ready ? ready->text : "timeout") << "\n";
			}
			if (shm != MAP_FAILED) { ::munmap(shm, MaxChunk); }
			::close(memFd);
		}
		std::cout << "\n";
	}

	// 6. Landlock confinement test
	if (shouldRun("landlock")) {
		std::cout << "--- [6] Landlock Confinement ---\n";
		std::string const tmpBase = "/tmp/9p-gpu-spike-" + std::to_string(::getpid());
		std::string const secretPath = tmpBase + "-secret.key";
		std::string const cacheDir   = tmpBase + "-cache";
		fs::create_directories(cacheDir);
		{
			std::ofstream sf(secretPath);
			sf << "TOP-SECRET-TLS-PRIVATE-KEY\n";
		}
		::chmod(secretPath.c_str(), 0600);

		std::vector<std::string> const cacheEnv = {
			"XDG_CACHE_HOME=" + cacheDir,
			"TMPDIR=" + cacheDir,
			"MESA_SHADER_CACHE_DIR=" + cacheDir,
			"CUDA_CACHE_PATH=" + cacheDir,
			"NEO_CACHE_DIR=" + cacheDir,
			"HOME=" + cacheDir,
		};

		for (bool broad : {false, true}) {
			auto wp = spawnWorker(worker, "landlock", platIdx, devIdx,
			                      {secretPath, cacheDir, broad ? "1" : "0"}, -1, cacheEnv);
			if (!wp) { continue; }
			auto const m = spike::recvMsg(wp->sockFd, 20000);
			std::cout << "  [" << (broad ? "broad  " : "minimal") << "] ";
			if (m && m->kind == spike::MsgKind::Done) {
				std::cout << "PASS: " << m->text << "\n";
				break;  // Minimal succeeded; no need to report broad fallback unless desired.
			} else {
				std::cout << "FAIL: " << (m ? m->text : "timeout/crash") << "\n";
			}
		}

		std::error_code ec;
		fs::remove(secretPath, ec);
		fs::remove_all(cacheDir, ec);
		std::cout << "\n";
	}

	std::cout << "=== Spike complete ===\n";
	return 0;
}
