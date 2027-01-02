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
 * 9p-gpu-worker: batches, and the queues that run them
 *	@file		worker/batches.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_WORKER_BATCHES_HPP
#define GPUD_WORKER_BATCHES_HPP

#include "gpuBackend.hpp"

#include <solace/memoryView.hpp>

#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>


namespace gpud::worker {

/// A batch whose commands were all checked. It keeps what they need.
class PreparedBatch final {
public:
	/// @param bytes It is copied, as they are in memory that others can change.
	static Solace::Result<PreparedBatch, Solace::Error> make(GpuBackend& backend, Solace::MemoryView bytes);

	struct Outcome {
		std::int32_t status{0};
		GpuTimes	 times{};
	};

	/**
	 * Run it, and wait until it is done. Once a command has failed, no more are begun.
	 * @param report What is sent for each command that the GPU has done, if the batch wants that.
	 */
	Outcome run(GpuQueue& queue, Message report, void (*send)(Message const&)) const;

private:
	struct Step {
		std::uint32_t				index{0};
		bool						isWork{false};  //!< It is reported
		std::unique_ptr<GpuCommand> command{};
	};

	std::vector<Solace::byte> _bytes{};  //!< Commands can have views of it
	std::vector<Step>		  _steps{};
	bool					  _isProfiled{false};
};


/**
 * Runs batches in the order of their numbers, on a thread of its own, and tells when each is done. If one has failed,
 * those after it are not run until the queue is reset.
 *
 * Batches finish strictly in this order, also those that are not run. So the daemon knows what is over by one number.
 */
class BatchQueue final {
public:
	using Send = void (*)(Message const&);

	BatchQueue(std::unique_ptr<GpuQueue> queue, Send send);

	/// It may have no batches.
	~BatchQueue();

	BatchQueue(BatchQueue const&)			  = delete;
	BatchQueue& operator= (BatchQueue const&) = delete;

	/// Run it once those before are over. @param request For the message about its end.
	/// @return False if there is one with this number.
	bool push(std::uint64_t number, std::uint64_t request, PreparedBatch&& batch);

	/// This one was refused, and counts as one that has failed. Nothing is said of it.
	bool skip(std::uint64_t number);

	/// From this number on, batches have nothing to do with what was before. Those before it that wait for one that is
	/// missing are given up.
	void reset(std::uint64_t next) noexcept;

private:
	struct Entry {
		std::uint64_t				   request{0};  //!< 0 for one that is skipped
		std::unique_ptr<PreparedBatch> batch{};
	};

	bool add(std::uint64_t number, Entry&& entry);
	bool isTurnOfFirst() const noexcept;
	void run() noexcept;

	std::unique_ptr<GpuQueue> const _queue;
	Send const						_send;

	std::mutex					   _mutex{};
	std::condition_variable		   _hasNews{};
	std::map<std::uint64_t, Entry> _waiting{};
	std::uint64_t				   _expected{1};  //!< The number that has to come next
	std::uint64_t				   _resetTo{0};  //!< If not 0, it is that once all before it are over
	bool						   _isStopped{false};
	bool						   _isBroken{false};  //!< Only its thread uses this

	std::thread _thread{};
};

}  // End of namespace gpud::worker
#endif  // GPUD_WORKER_BATCHES_HPP
