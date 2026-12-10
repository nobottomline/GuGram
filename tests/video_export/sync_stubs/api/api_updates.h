#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

using int32 = std::int32_t;
using uint32 = std::uint32_t;
using uint64 = std::uint64_t;

template <typename T>
using not_null = T;

namespace base {
template <typename Key, typename Value>
using flat_map = std::map<Key, Value>;
} // namespace base

namespace crl {
using time = std::int64_t;
} // namespace crl

enum Constructor {
	mtpc_message,
	mtpc_messageService,
	mtpc_messageActionPollAppendAnswer,
	mtpc_messageActionPollDeleteAnswer,
	mtpc_messageActionPinMessage,
	mtpc_updateNewMessage,
	mtpc_updateNewChannelMessage,
	mtpc_updateShort,
	mtpc_updates,
	mtpc_updatesCombined,
	mtpc_updates_channelDifferenceEmpty,
	mtpc_updates_channelDifferenceTooLong,
	mtpc_updates_channelDifference,
};

struct MTPMessageAction {
	Constructor constructor = mtpc_messageActionPinMessage;
	Constructor type() const { return constructor; }
};

struct MTPMessage {
	Constructor constructor = mtpc_message;
	MTPMessageAction action;
	Constructor type() const { return constructor; }
	const MTPMessage &c_messageService() const { return *this; }
	const MTPMessageAction &vaction() const { return action; }
};

struct MTPUpdate {
	Constructor constructor = mtpc_updateNewMessage;
	MTPMessage message;
	Constructor type() const { return constructor; }
	const MTPUpdate &c_updateNewMessage() const { return *this; }
	const MTPUpdate &c_updateNewChannelMessage() const { return *this; }
	const MTPMessage &vmessage() const { return message; }
};

template <typename T>
struct MTPVector {
	std::vector<T> v;
};

struct MTPUpdates {
	Constructor constructor = mtpc_updates;
	MTPVector<MTPUpdate> updates;
	Constructor type() const { return constructor; }
	const MTPUpdates &c_updates() const { return *this; }
	const MTPUpdates &c_updatesCombined() const { return *this; }
	const MTPUpdates &c_updateShort() const { return *this; }
	const MTPVector<MTPUpdate> &vupdates() const { return updates; }
	const MTPUpdate &vupdate() const { return updates.v.front(); }
};

struct MTPupdates_ChannelDifference {
	Constructor constructor;
	Constructor type() const { return constructor; }
};
using PeerId = int;

struct ChannelData {
	PeerId id = 1;
};

namespace Api {

struct Updates {
	int gaps = 0;
	int applied = 0;
	crl::time timer = -1;
	std::function<void(PeerId)> onGap;

	void notifyHistorySyncGap(PeerId peer) {
		++gaps;
		if (onGap) {
			onGap(peer);
		}
	}
	void ptsWaiterStartTimerFor(ChannelData *, crl::time ms) { timer = ms; }
	void applyUpdateNoPtsCheck(const MTPUpdate &) { ++applied; }
	void applyUpdatesNoPtsCheck(const MTPUpdates &) { ++applied; }
};

} // namespace Api
