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
 * 9p-gpud: the thread that looks after all workers
 *	@file		supervisor.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_SUPERVISOR_HPP
#define GPUD_SUPERVISOR_HPP

#include "descriptor.hpp"
#include "gpuContext.hpp"
#include "shareQuota.hpp"
#include "workerProcess.hpp"
#include "workerProtocol.hpp"

#include <apsio/log.hpp>

#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>


namespace gpud {

/**
 * Starts workers, listens to them, and ends them. It has a thread of its own, the only one that reads what workers say,
 * and that finishes what others wait for.
 *
 * Whoever uses a context must have finished before this is destroyed.
 */
class Supervisor final {
	struct PassKey {
		explicit PassKey() = default;
	};

public:
	struct Limits {
		std::chrono::milliseconds start{10000};  //!< Until a worker is ready
		std::chrono::milliseconds request{20000};  //!< For each answer. A kernel of somebody else can hold it up
		std::chrono::milliseconds command{10000};  //!< For each command, from when it could begin
		std::chrono::milliseconds build{60000};  //!< For each build, from when it could begin
		std::chrono::milliseconds reap{5000};  //!< Until one that was killed counts as stuck, and for the end of this
	};

	/**
	 * @param program The worker's, see openWorkerProgram.
	 * @param processes Has to outlive this.
	 * @param log Has to outlive this. Nullptr to log nothing.
	 */
	static auto make(Descriptor&& program, Limits limits, WorkerProcesses& processes, apsio::LogSink* log)
		-> Result<std::unique_ptr<Supervisor>>;

	Supervisor(PassKey, Descriptor&& program, Limits limits, WorkerProcesses& processes, apsio::LogSink* log,
			   Descriptor&& poll, Descriptor&& event) noexcept;

	/// End all contexts, and wait until their processes are gone, but not longer than Limits::reap.
	~Supervisor();

	Supervisor(Supervisor const&)			  = delete;
	Supervisor& operator= (Supervisor const&) = delete;

	/// Make a context that has no process yet. It can be ended from now on.
	auto makeContext(GpuContext::Settings const& settings, ShareQuota::Charge&& charge)
		-> Result<std::shared_ptr<GpuContext>>;

	/// Start the process of a context, once. This does not wait until it is ready: its observer learns that. If it
	/// fails, the context has ended.
	auto begin(GpuContext& context) -> Result<void>;

	/// The same, and wait until it is ready.
	auto start(GpuContext& context) -> Result<void>;

	/**
	 * Give a reference back. The last one frees the shared memory, which can take 17 ms, and closes files, so the
	 * supervisor's thread does that. This does not wait or allocate, and any thread can call it. It does not end the
	 * context.
	 */
	void drop(std::shared_ptr<GpuContext>&& context) noexcept;

	/// End all contexts, and allow no more. Whoever waits for one returns soon. This does not wait itself. To be called
	/// before the server is stopped, as that waits for its threads.
	void stop() noexcept;

	/// Whether new contexts fail for now, as the computer has too little memory. Each is a process. Any thread can call
	/// it.
	void refuseContexts(bool isShortOfMemory) noexcept {
		_isShortOfMemory.store(isShortOfMemory, std::memory_order_relaxed);
	}

	Limits const& limits() const noexcept { return _limits; }

	/// Number of processes that were killed, and are still there after Limits::reap.
	Solace::uint32 stuckCount() const noexcept { return _stuckCount.load(std::memory_order_relaxed); }

private:
	friend class GpuContext;

	using Clock = GpuContext::Clock;

	// For any thread
	void lookAt(GpuContext& context) noexcept;
	void wake() noexcept;
	void watchLimits() noexcept;

	// For its own thread
	void		run() noexcept;
	void		service(GpuContext& context, Clock::time_point now) noexcept;
	void		watch(GpuContext& context) noexcept;
	void		receive(GpuContext& context) noexcept;
	bool		accept(GpuContext& context, worker::Message const& message) noexcept;
	void		finish(GpuContext& context, Clock::time_point now) noexcept;
	void		reap(GpuContext& context, Clock::time_point now) noexcept;
	void		answerStart(GpuContext& context) noexcept;
	void		retire(GpuContext& context) noexcept;
	void		lookAtAll(Clock::time_point now) noexcept;
	void		removeGone() noexcept;
	void		removeDropped() noexcept;
	GpuContext* nextToLookAt() noexcept;
	GpuContext* contextAt(size_t index) noexcept;

	template <typename... Args>
	void log(apsio::LogLevel level, std::format_string<Args const&...> format, Args const&... args) noexcept;

	Descriptor const _program;
	Limits const	 _limits;
	WorkerProcesses& _processes;
	apsio::LogSink*	 _log;
	Descriptor const _poll;
	Descriptor const _event;  //!< Wakes its thread

	std::atomic<Solace::uint32> _stuckCount{0};
	std::atomic<bool>			_isShortOfMemory{false};

	/// Somebody waits for something that has a limit. Any thread can set it, and its own clears it.
	std::atomic<bool> _hasLimits{false};

	// For its own thread
	bool _hasGone{false};

	/// Nobody waits, or makes a system call, while holding it. Nobody holds the one of a context with it.
	std::mutex								 _mutex{};
	std::vector<std::shared_ptr<GpuContext>> _contexts{};  //!< Only its own thread removes some
	GpuContext*								 _firstToLookAt{nullptr};
	GpuContext*								 _firstDropped{nullptr};
	bool									 _isStopped{false};  //!< All contexts end, and there are no new ones
	bool									 _isEnding{false};  //!< Its thread too, once they have

	std::thread _thread{};
};

}  // End of namespace gpud
#endif  // GPUD_SUPERVISOR_HPP
