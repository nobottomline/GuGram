/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace MTP::details {

struct SuspendAwareTime {
	std::int64_t now = 0;
	std::int64_t suspended = 0;
};

inline constexpr auto kSuspendClockGranularity =
#if defined(_WIN32)
	32;
#else
	2;
#endif

[[nodiscard]] inline SuspendAwareTime ReadSuspendAwareTime() {
#if defined(__APPLE__)
	static const auto timebase = [] {
		mach_timebase_info_data_t result = {};
		mach_timebase_info(&result);
		return result;
	}();
	const auto ms = [](std::uint64_t ticks) {
		return std::int64_t((__uint128_t(ticks) * timebase.numer)
			/ timebase.denom / 1'000'000);
	};
	const auto awake = ms(mach_absolute_time());
	const auto now = ms(mach_continuous_time());
#elif defined(_WIN32)
	ULONGLONG ticks = 0;
	QueryUnbiasedInterruptTime(&ticks);
	const auto awake = std::int64_t(ticks / 10'000);
	const auto now = std::int64_t(GetTickCount64());
#elif defined(CLOCK_BOOTTIME)
	const auto ms = [](clockid_t id) {
		struct timespec value = {};
		clock_gettime(id, &value);
		return std::int64_t(value.tv_sec) * 1'000 + value.tv_nsec / 1'000'000;
	};
	const auto awake = ms(CLOCK_MONOTONIC);
	const auto now = ms(CLOCK_BOOTTIME);
#else
	using namespace std::chrono;
	const auto now = duration_cast<milliseconds>(
		steady_clock::now().time_since_epoch()).count();
	const auto awake = now;
#endif
	return { now, now - awake };
}

class OneShotRequest {
public:
	enum class Outcome { Queued, HandedOff, DefinitelyNotSent };

	OneShotRequest(SuspendAwareTime at, std::int64_t deadline, std::uint64_t connection)
	: _at(at)
	, _deadline(deadline)
	, _connection(connection) {
	}

	[[nodiscard]] Outcome outcome() const {
		return _outcome.load();
	}

	void drop() {
		auto queued = Outcome::Queued;
		_outcome.compare_exchange_strong(queued, Outcome::DefinitelyNotSent);
	}

	void expire(SuspendAwareTime now) {
		if (expired(now)) {
			drop();
		}
	}

	// Called on the connection thread immediately before passing the packet
	// to the transport. A concurrent drop can only win before handoff.
	[[nodiscard]] bool tryHandOff(SuspendAwareTime now, std::uint64_t connection) {
		if (expired(now) || connection != _connection) {
			drop();
			return false;
		}
		auto queued = Outcome::Queued;
		return _outcome.compare_exchange_strong(queued, Outcome::HandedOff);
	}

private:
	[[nodiscard]] bool expired(SuspendAwareTime now) const {
		const auto suspended = now.suspended - _at.suspended;
		return now.now >= _deadline || now.now < _at.now
			|| suspended > kSuspendClockGranularity || suspended < -kSuspendClockGranularity;
	}

	const SuspendAwareTime _at;
	const std::int64_t _deadline;
	const std::uint64_t _connection;
	std::atomic<Outcome> _outcome = Outcome::Queued;
};

} // namespace MTP::details
