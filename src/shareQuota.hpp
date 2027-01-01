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
 * 9p-gpud: what the contexts of a share may use together
 *	@file		shareQuota.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_SHAREQUOTA_HPP
#define GPUD_SHAREQUOTA_HPP

#include <solace/optional.hpp>
#include <solace/types.hpp>
#include <solace/utils.hpp>

#include <atomic>
#include <memory>


namespace gpud {

/// Counts the contexts of a share. Any thread can use it.
class ShareQuota final {
public:
	/// The right to have one context. It is given back when this is destroyed.
	class Place final {
	public:
		~Place() { giveBack(); }

		Place(Place&&) noexcept = default;
		Place& operator= (Place&& other) noexcept {
			if (this != &other) {
				giveBack();
				_quota = Solace::mv(other._quota);
			}
			return *this;
		}

		void giveBack() noexcept {
			if (auto const quota = Solace::mv(_quota)) {
				quota->_contexts.fetch_sub(1, std::memory_order_relaxed);
			}
		}

	private:
		friend class ShareQuota;
		explicit Place(std::shared_ptr<ShareQuota> quota) noexcept
			: _quota{Solace::mv(quota)} {}

		std::shared_ptr<ShareQuota> _quota;
	};

	explicit ShareQuota(Solace::uint32 maxContexts) noexcept
		: _maxContexts{maxContexts} {}

	/// @return None if there are as many contexts as there may be, those that are ending included.
	static Solace::Optional<Place> takePlace(std::shared_ptr<ShareQuota> const& quota) noexcept {
		auto count = quota->_contexts.load(std::memory_order_relaxed);
		do {
			if (count >= quota->_maxContexts) {
				return Solace::none;
			}
		} while (!quota->_contexts.compare_exchange_weak(count, count + 1, std::memory_order_relaxed));

		return Solace::Optional<Place>{Place{quota}};
	}

	Solace::uint32 contexts() const noexcept { return _contexts.load(std::memory_order_relaxed); }

private:
	Solace::uint32 const		_maxContexts;
	std::atomic<Solace::uint32> _contexts{0};
};

}  // End of namespace gpud
#endif  // GPUD_SHAREQUOTA_HPP
