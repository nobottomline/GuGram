/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

namespace Api {

[[nodiscard]] inline bool HasPollAnswerChange(const MTPMessage &message) {
	if (message.type() != mtpc_messageService) {
		return false;
	}
	const auto action = message.c_messageService().vaction().type();
	return action == mtpc_messageActionPollAppendAnswer
		|| action == mtpc_messageActionPollDeleteAnswer;
}

[[nodiscard]] inline bool HasPollAnswerChange(const MTPUpdate &update) {
	switch (update.type()) {
	case mtpc_updateNewMessage:
		return HasPollAnswerChange(update.c_updateNewMessage().vmessage());
	case mtpc_updateNewChannelMessage:
		return HasPollAnswerChange(update.c_updateNewChannelMessage().vmessage());
	default:
		return false;
	}
}

[[nodiscard]] inline bool HasPollAnswerChange(
		const MTPVector<MTPUpdate> &updates) {
	for (const auto &update : updates.v) {
		if (HasPollAnswerChange(update)) {
			return true;
		}
	}
	return false;
}

[[nodiscard]] inline bool HasPollAnswerChange(const MTPUpdates &updates) {
	switch (updates.type()) {
	case mtpc_updates:
		return HasPollAnswerChange(updates.c_updates().vupdates());
	case mtpc_updatesCombined:
		return HasPollAnswerChange(updates.c_updatesCombined().vupdates());
	case mtpc_updateShort:
		return HasPollAnswerChange(updates.c_updateShort().vupdate());
	default:
		return false;
	}
}

} // namespace Api
