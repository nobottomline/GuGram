#include "api/api_updates.h"
#include "api/api_channel_difference.h"
#include "api/api_cloud_draft_save.h"
#include "api/api_poll_answer_updates.h"
#include "data/data_pts_waiter.cpp"
#include "export/export_video_scan.h"

#include <cstdlib>
#include <iostream>

namespace {

void Check(bool value, const char *message) {
	if (!value) {
		std::cerr << message << '\n';
		std::exit(1);
	}
}

void TestFinalDifference(ChannelData *channel) {
	auto updates = Api::Updates();
	auto waiter = PtsWaiter(&updates);
	waiter.init(10);
	Check(!waiter.updateAndApply(channel, 13, 1, MTPUpdate())
		&& waiter.waitingForSkipped() && updates.gaps == 1, "queue a real PTS gap");
	Check(!waiter.updateAndApply(channel, 14, 1, MTPUpdate())
		&& updates.gaps == 2, "another packet held behind the gap is still incomplete");

	waiter.setRequesting(true);
	waiter.init(11);
	waiter.setRequesting(false);
	Check(waiter.waitingForSkipped(), "a difference slice is not final");
	waiter.setRequesting(true);
	waiter.init(14);
	if (channel) {
		waiter.setWaitingForShortPoll(channel, 5000);
	}
	waiter.finishDifference(channel);
	Check(!waiter.requesting() && !waiter.waitingForSkipped() && waiter.current() == 14
		&& updates.applied == 0, "the final difference closes the gap without another update");
	Check(updates.timer == (channel ? 5000 : -1), "gap closure preserves channel short polling only");
}

void TestPollAnswerChangeDuringSourceDifference() {
	for (const auto packet : { mtpc_updates, mtpc_updatesCombined, mtpc_updateShort }) {
		for (const auto action : { mtpc_messageActionPollAppendAnswer,
				mtpc_messageActionPollDeleteAnswer, mtpc_messageActionPinMessage }) {
			auto updates = Api::Updates();
			auto source = ChannelData{ .id = 1 };
			auto sourcePts = PtsWaiter(&updates);
			sourcePts.init(10);
			sourcePts.setRequesting(true); // getChannelDifference has not returned.
			auto copyPts = PtsWaiter(&updates);
			copyPts.init(20);
			const auto rescanPts = copyPts.current();
			auto copyHistoryChanged = false;
			auto otherHistoryChanged = false;
			const auto canSendDelete = [&] {
				return !copyHistoryChanged && !copyPts.requesting()
					&& !copyPts.waitingForSkipped() && copyPts.current() == rescanPts;
			};
			Check(canSendDelete(), "the copy's final rescan was ready to delete");
			const auto update = MTPUpdate{
				mtpc_updateNewChannelMessage,
				{ mtpc_messageService, { action } },
			};
			if (Api::HasPollAnswerChange(MTPUpdates{ packet, { { update } } })) {
				copyHistoryChanged = otherHistoryChanged = true;
			}
			// The source's channel-update gate discards the live message until replay.
			if (!sourcePts.requesting()) {
				sourcePts.updateAndApply(&source, 11, 1, update);
			}
			Check(sourcePts.requesting() && updates.applied == 0
				&& copyPts.current() == rescanPts, "source is still syncing and the copy PTS is unchanged");
			const auto unrelated = (action == mtpc_messageActionPinMessage);
			Check(canSendDelete() == unrelated && otherHistoryChanged == !unrelated,
				"only a poll answer change blocks deletion and invalidates the other scan");
		}
	}
}

void TestSharedMediaChanges() {
	using Kind = Api::SharedHistoryMedia::Kind;
	for (const auto kind : { Kind::WebPage, Kind::Poll }) {
		const auto other = (kind == Kind::WebPage) ? Kind::Poll : Kind::WebPage;
		auto target = Export::ScanMediaWatch();
		auto anotherChat = Export::ScanMediaWatch();
		target.observe({ kind, 42 });
		anotherChat.observe({ kind, 77 });
		target.update({ kind, 77 });
		target.update({ other, 42 });
		Check(!target.changed(), "unrelated IDs and a different media kind do not invalidate");

		target.finish();
		anotherChat.finish();
		target.update({ kind, 42 });
		anotherChat.update({ kind, 42 });
		Check(target.changed() && !anotherChat.changed(),
			"a matching update after the scan invalidates only the affected chat");

		auto pending = Export::ScanMediaWatch();
		pending.update({ kind, 42 });
		pending.observe({ kind, 77 });
		Check(!pending.changed(), "do not invalidate until the changed media is found");
		pending.observe({ kind, 42 });
		Check(pending.changed(), "a matching update before the history page is not lost");

		auto scanning = Export::ScanMediaWatch();
		scanning.observe({ kind, 42 });
		scanning.update({ kind, 42 });
		Check(scanning.changed(), "a matching update during the scan invalidates it");
	}
}

void TestIncompleteChannelDifference() {
	for (const auto type : { mtpc_updates_channelDifferenceEmpty,
			mtpc_updates_channelDifferenceTooLong, mtpc_updates_channelDifference }) {
		for (const auto final : { false, true }) {
			constexpr auto source = PeerId(1);
			constexpr auto copy = PeerId(2);
			constexpr auto anotherChat = PeerId(3);
			auto updates = Api::Updates();
			auto otherAccount = Api::Updates();
			auto scans = std::map<PeerId, bool>{ { copy, true }, { anotherChat, true } };
			auto otherAccountReady = true;
			updates.onGap = [&](PeerId peer) {
				Check(peer == source, "the sync gap originates in the source channel");
				for (auto &scan : scans) {
					scan.second = false;
				}
			};
			otherAccount.onGap = [&](PeerId) { otherAccountReady = false; };
			auto copyPts = PtsWaiter(&updates);
			copyPts.init(20);
			const auto canDeleteCopy = [&] {
				return scans.at(copy) && copyPts.current() == 20
					&& !copyPts.requesting() && !copyPts.waitingForSkipped();
			};
			Check(canDeleteCopy(), "the copy is ready to delete before the source reply");
			Api::ReportIncompleteChannelDifference(updates, source, { type }, final);
			const auto complete = final && type != mtpc_updates_channelDifferenceTooLong;
			Check(canDeleteCopy() == complete && scans.at(anotherChat) == complete
				&& copyPts.current() == 20 && otherAccountReady,
				"an incomplete reply invalidates all final rescans of the account without an update or a copy PTS change");
		}
	}
}

void TestSupersededSave() {
	auto pending = 1;
	auto cancelled = 0;
	const auto finish = [&] { --pending; };
	Api::CancelCloudDraftSave(42, [&](int id) { cancelled = id; }, finish);
	++pending;
	Check(cancelled == 42 && pending == 1, "superseding the first save leaves only the second pending");
	auto reread = false;
	const auto commandArrived = [&] { reread = true; };
	const auto canReadCommand = [&] { return reread && pending == 0; };
	commandArrived();
	Check(!canReadCommand(), "an incoming command waits for the second save");
	finish();
	Check(canReadCommand(), "the incoming command can be reread after the second save ends");
}

} // namespace

int main() {
	TestFinalDifference(nullptr);
	auto channel = ChannelData();
	TestFinalDifference(&channel);
	TestPollAnswerChangeDuringSourceDifference();
	TestSharedMediaChanges();
	TestIncompleteChannelDifference();
	TestSupersededSave();
}
