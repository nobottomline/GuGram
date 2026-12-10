#pragma once

#include "api/api_updates.h"

namespace Api {

inline void ReportIncompleteChannelDifference(
		Updates &updates,
		PeerId channel,
		const MTPupdates_ChannelDifference &difference,
		bool isFinal) {
	if (!isFinal || difference.type() == mtpc_updates_channelDifferenceTooLong) {
		updates.notifyHistorySyncGap(channel);
	}
}

} // namespace Api
