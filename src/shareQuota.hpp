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
#include <utility>


namespace gpud {

/**
 * Counts what the contexts of a share have: themselves, and the bytes of their buffers. Any thread can use it. What is
 * over the limit is refused before a worker is asked.
 */
class ShareQuota final {
public:
	/// What one context has: the right to exist, and bytes. All is given back when this is destroyed.
	class Charge final {
	public:
		~Charge() { giveBack(); }

		Charge(Charge&& other) noexcept
			: _quota{Solace::mv(other._quota)}
			, _bytes{std::exchange(other._bytes, 0)} {}

		Charge& operator= (Charge&&) = delete;

		/// @return False if there are not as many left, or all was given back.
		bool takeBytes(Solace::uint64 count) noexcept {
			if (!_quota || !_quota->takeBytes(count)) {
				return false;
			}
			_bytes += count;
			return true;
		}

		/// Give some back, if that was not done with all.
		void giveBackBytes(Solace::uint64 count) noexcept {
			if (_quota) {
				_bytes -= count;
				_quota->_bytes.fetch_sub(count, std::memory_order_relaxed);
			}
		}

		void giveBack() noexcept {
			if (auto const quota = Solace::mv(_quota)) {
				quota->_bytes.fetch_sub(std::exchange(_bytes, 0), std::memory_order_relaxed);
				quota->_contexts.fetch_sub(1, std::memory_order_relaxed);
			}
		}

		Solace::uint64 bytes() const noexcept { return _bytes; }

	private:
		friend class ShareQuota;
		explicit Charge(std::shared_ptr<ShareQuota> quota) noexcept
			: _quota{Solace::mv(quota)} {}

		std::shared_ptr<ShareQuota> _quota;
		Solace::uint64				_bytes{0};
	};

	ShareQuota(Solace::uint32 maxContexts, Solace::uint64 maxBytes) noexcept
		: _maxContexts{maxContexts}
		, _maxBytes{maxBytes} {}

	/// Take the place of a context.
	/// @return None if there are as many contexts as there may be, those that are ending included.
	static Solace::Optional<Charge> takePlace(std::shared_ptr<ShareQuota> const& quota) noexcept {
		if (!take<Solace::uint32>(quota->_contexts, 1, quota->_maxContexts)) {
			return Solace::none;
		}

		return Solace::Optional<Charge>{Charge{quota}};
	}

	Solace::uint32 contexts() const noexcept { return _contexts.load(std::memory_order_relaxed); }
	Solace::uint64 bytes() const noexcept { return _bytes.load(std::memory_order_relaxed); }

private:
	bool takeBytes(Solace::uint64 count) noexcept { return take(_bytes, count, _maxBytes); }

	template <typename T>
	static bool take(std::atomic<T>& used, T count, T limit) noexcept {
		auto before = used.load(std::memory_order_relaxed);
		do {
			if (count > limit - before) {  // It is never above the limit, and a sum could overflow
				return false;
			}
		} while (!used.compare_exchange_weak(before, before + count, std::memory_order_relaxed));

		return true;
	}

	Solace::uint32 const		_maxContexts;
	Solace::uint64 const		_maxBytes;
	std::atomic<Solace::uint32> _contexts{0};
	std::atomic<Solace::uint64> _bytes{0};
};

}  // End of namespace gpud
#endif  // GPUD_SHAREQUOTA_HPP
