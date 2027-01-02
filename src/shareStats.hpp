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
 * 9p-gpud: what has happened in a share so far
 *	@file		shareStats.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_SHARESTATS_HPP
#define GPUD_SHARESTATS_HPP

#include <solace/types.hpp>

#include <atomic>


namespace gpud {

/// Numbers for the file "stats". Any thread can add to them. They belong together only roughly.
struct ShareStats {
	using Count = std::atomic<Solace::uint64>;

	Count kernels{0};  //!< That were accepted
	Count bytesToDevice{0};
	Count bytesFromDevice{0};
	Count timeouts{0};  //!< Contexts that have ended for one
	Count lostContexts{0};  //!< Those included
	Count stuckWorkers{0};  //!< That are there now, although they were killed a while ago

	static void add(Count& count, Solace::uint64 more = 1) noexcept {
		count.fetch_add(more, std::memory_order_relaxed);
	}
	static Solace::uint64 get(Count const& count) noexcept { return count.load(std::memory_order_relaxed); }
};

}  // End of namespace gpud
#endif  // GPUD_SHARESTATS_HPP
