/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

namespace Api {

// Observe raw drafts without applying their media to the session.
[[nodiscard]] bool VisitChatDraftUpdates(
		const MTPUpdates &updates,
		const auto &observe) {
	const auto visit = [&](const MTPUpdate &update) {
		if (update.type() != mtpc_updateDraftMessage) {
			return false;
		}
		const auto &data = update.c_updateDraftMessage();
		if (!data.vtop_msg_id() && !data.vsaved_peer_id()) {
			observe(data.vpeer(), data.vdraft());
		}
		return true;
	};
	const auto visitAll = [&](const MTPVector<MTPUpdate> &list) {
		for (const auto &update : list.v) {
			visit(update);
		}
		return true;
	};
	switch (updates.type()) {
	case mtpc_updates:
		return visitAll(updates.c_updates().vupdates());
	case mtpc_updatesCombined:
		return visitAll(updates.c_updatesCombined().vupdates());
	case mtpc_updateShort:
		return visit(updates.c_updateShort().vupdate());
	default:
		return false;
	}
}

} // namespace Api
