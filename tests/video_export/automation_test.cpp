#include "export/export_automation_data.h"
#include "export/export_automation_disk.h"
#include "export/export_video_display.h"
#include "export/export_video_extended_media.h"
#include "export/export_video_rich.h"
#include "mtproto/details/mtproto_one_shot_request.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QTemporaryDir>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <iostream>
#include <variant>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif // Q_OS_UNIX

using namespace Qt::StringLiterals;
using namespace Export::AutomationData;
using Export::AutomationDisk::Store;

namespace {

void Check(bool ok, const char *message) {
	if (!ok) {
		std::cerr << message << '\n';
		std::exit(1);
	}
}

Job Example() {
	return {
		{ u"111"_s, u"222"_s },
		u"exports/account_111/Test_222"_s,
		u"draft"_s,
		1765300000123,
		1765300000456,
		State::Exported,
	};
}

enum class MediaKind { Photo, Video };

struct FullMedia {
	MediaKind kind;
	MediaKind vmedia() const { return kind; }
};

struct PreviewMedia {
	std::optional<int> duration;
	std::optional<int> vvideo_duration() const { return duration; }
};

struct ExtendedMedia {
	std::variant<FullMedia, PreviewMedia> data;

	template <typename Visit>
	void match(Visit visit) const { std::visit(visit, data); }
};

void WriteJson(const QString &path, const QJsonObject &json) {
	auto file = QFile(path);
	const auto bytes = QJsonDocument(json).toJson();
	Check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size(),
		"could not write test receipt");
}

void TestCommands() {
	Check(IsCommand(u"  $R2\n"_s), "trimmed uppercase command");
	for (const auto &text : { u"hey $r2"_s, u"$r2 KEEP"_s, u"$r21"_s, u"⚠ r2: retry"_s }) {
		Check(!IsCommand(text), "unexpected command");
	}
	Check(!ParseConfig({
		{ u"schema"_s, 1 }, { u"enabled"_s, true },
		{ u"root"_s, u"/private/example"_s }, { u"command"_s, u"$archive"_s },
	}), "the config cannot introduce another Telegram command");
	Check(!ParseConfig({
		{ u"schema"_s, 1 }, { u"enabled"_s, false },
		{ u"root"_s, u"/private/example"_s }, { u"command"_s, u"$r2"_s },
	}), "disabled config");
}

void TestOneShotTransportHandoff() {
	using MTP::details::OneShotRequest;
	using MTP::details::ReadSuspendAwareTime;
	using MTP::details::SuspendAwareTime;
	using Outcome = OneShotRequest::Outcome;
	const auto queuedAt = SuspendAwareTime{ 1'000, 200 };
	const auto until = 2'000;
	const auto connection = 7;
	auto asleep = OneShotRequest(queuedAt, until, connection);
	Check(!asleep.tryHandOff({ 2'001, 1'200 }, connection)
		&& asleep.outcome() == Outcome::DefinitelyNotSent,
		"sleep advances the transport deadline even when awake time hardly changes");
	auto shortSleep = OneShotRequest(queuedAt, until, connection);
	Check(!shortSleep.tryHandOff({ 1'500, 300 }, connection),
		"even a shorter sleep invalidates a queued snapshot before its deadline");
	auto atDeadline = OneShotRequest(queuedAt, until, connection);
	Check(!atDeadline.tryHandOff({ until, queuedAt.suspended }, connection)
		&& atDeadline.outcome() == Outcome::DefinitelyNotSent,
		"the last transport check uses an exclusive deadline");
	auto boundary = OneShotRequest(queuedAt, until, connection);
	boundary.expire({ until, queuedAt.suspended });
	Check(boundary.outcome() == Outcome::DefinitelyNotSent
		&& !boundary.tryHandOff({ until - 1, queuedAt.suspended }, connection),
		"expiry can settle an offline queue without racing a later transport handoff");
	auto dropped = OneShotRequest(queuedAt, until, connection);
	dropped.drop();
	Check(dropped.outcome() == Outcome::DefinitelyNotSent
		&& !dropped.tryHandOff(queuedAt, connection),
		"a removed request cannot be sent later");
	auto reconnect = OneShotRequest(queuedAt, until, connection);
	Check(!reconnect.tryHandOff(queuedAt, connection + 1)
		&& reconnect.outcome() == Outcome::DefinitelyNotSent,
		"a replacement connection cannot use the old snapshot");
	auto sent = OneShotRequest(queuedAt, until, connection);
	Check(sent.tryHandOff({ until - 1, queuedAt.suspended }, connection)
		&& !sent.tryHandOff({ until - 1, queuedAt.suspended }, connection),
		"a valid request is handed off exactly once");
	sent.drop();
	sent.expire({ until, queuedAt.suspended });
	Check(sent.outcome() == Outcome::HandedOff,
		"expiry and reconnect never reclassify a handed-off write as not sent");
	const auto clock = ReadSuspendAwareTime();
	Check(ReadSuspendAwareTime().now >= clock.now, "the platform clock is monotonic");
}

void TestStatusDraftDeadline() {
	const auto start = StatusDraftReadContext{ 1'000, 50, 7, 19 };
	auto permit = StatusDraftPermission();
	Check(permit.remaining(start) == 0, "no authorization before the fresh read starts");
	permit.start(start);
	auto later = start;
	later.now += kStatusDraftReadLimit - 1;
	Check(permit.remaining(later) == 1, "read and callback share the same deadline");
	++later.now;
	Check(permit.remaining(later) == 0, "the dispatch deadline is exclusive");
	later = start;
	++later.pauseGeneration;
	Check(permit.remaining(later) == 0, "a pause followed by unpause invalidates the read");
	later = start;
	++later.connectionGeneration;
	Check(permit.remaining(later) == 0, "being connected again cannot reuse the old read");
	later = start;
	later.suspended += 100;
	Check(permit.remaining(later) == 0, "suspend invalidates even before the deadline");
	permit.observe(109, 110);
	Check(permit.remaining(start) > 0, "an older update does not invalidate the read");
	permit.observe(110, 110);
	Check(permit.remaining(start) == 0, "same-second updates cannot reuse the read");
	permit.start(start);
	permit.observe(0, 110);
	Check(permit.remaining(start) == 0, "an undated empty draft also invalidates the read");
}

void TestStatusDrafts() {
	auto job = Example();
	const auto command = DraftSnapshot{ { .text = u"  $r2\n"_s }, 100 };
	job.acceptedDraft = command.version();
	job.state = State::Exporting;
	auto manifest = Export::VideoFiles::Manifest{ job.target.account, job.target.peer };
	manifest.entries.insert(u"first"_s, { .status = u"complete"_s });
	manifest.entries.insert(u"second"_s, { .status = u"downloading"_s });
	auto progress = QJsonObject{
		{ u"schema"_s, 1 }, { u"account"_s, job.target.account },
		{ u"peer"_s, job.target.peer }, { u"run"_s, job.run() },
		{ u"total"_s, 3 }, { u"inCloud"_s, 3 },
	};
	const auto text = StatusDraftText(job, manifest, progress);
	Check(text == u"⏳ r2: скачано 1 из 2+ · в облаке 1 из 2+"_s && !IsCommand(text),
		"clamp the cloud count to downloaded entries and use the manifest total");
	Check(IsStatusDraft(DraftSnapshot{ { .text = text }, 100 }), "display own status as preview only");
	Check(!IsStatusDraft(DraftSnapshot{ { .text = text, .noWebpage = true }, 100 })
		&& !IsStatusDraft(command)
		&& !IsStatusDraft(DraftSnapshot{ { .text = text + u" edited"_s }, 100 }),
		"ordinary and edited drafts still apply to the composer");
	manifest.scanComplete = true;
	progress.insert(u"run"_s, u"111_222@123"_s);
	for (const auto &missingOrStale : { progress, QJsonObject() }) {
		Check(StatusDraftText(job, manifest, missingOrStale)
			== u"⏳ r2: скачано 1 из 2 · в облаке 0 из 2"_s,
			"missing and old progress reports count as zero");
	}

	auto record = StatusDraftRecord();
	const auto check = [&](std::optional<DraftSnapshot> current, qint64 now, qint64 next,
			const QString &candidate, bool localUnsynced = false) {
		return CheckStatusDraft(job, record, current, candidate, now, next, localUnsynced);
	};
	Check(check(command, 100, 0, text) == StatusDraftAction::Write,
		"authorize the exact recorded command");
	Check(check(std::nullopt, 100, 0, text) == StatusDraftAction::Wait,
		"an unavailable server snapshot is not an empty draft");
	Check(check(DraftSnapshot{ {}, 101 }, 100, 0, text) == StatusDraftAction::Write,
		"a confirmed empty draft is writable, with or without a server date");
	Check(check(DraftSnapshot(), 100, 0, text, true) == StatusDraftAction::Wait
		&& check(command, 100, 0, text, true) == StatusDraftAction::Wait,
		"local unsynced input blocks even an otherwise writable server draft");

	const auto sent = DraftContent{ .text = text };
	const auto saved = DraftSnapshot{ sent, 110 };
	const auto mutations = std::vector<void (*)(DraftContent&)>{
		[](auto &draft) { draft.text += u"!"_s; },
		[](auto &draft) { draft.entities = "entities"; },
		[](auto &draft) { draft.reply = "reply"; },
		[](auto &draft) { draft.media = "media"; },
		[](auto &draft) { draft.noWebpage = true; },
		[](auto &draft) { draft.invertMedia = true; },
		[](auto &draft) { draft.effect = 0; },
		[](auto &draft) { draft.suggestedPost = "post"; },
		[](auto &draft) { draft.richMessage = "rich"; },
	};
	for (const auto mutate : mutations) {
		auto changedCommand = command;
		mutate(changedCommand.content);
		Check(check(changedCommand, 100, 1000, text) == StatusDraftAction::Stop,
			"any changed command field loses ownership, even in the throttle window");
		auto changedResult = saved;
		mutate(changedResult.content);
		Check(!ConfirmStatusDraft(true, sent, changedResult),
			"a successful save does not authorize a readback with any changed field");
	}
	Check(check(DraftSnapshot{ command.content, 101 }, 100, 0, text) == StatusDraftAction::Stop,
		"the same command with a new server date is a distinct draft");
	Check(check(DraftSnapshot{ { .noWebpage = true }, 101 }, 100, 0, text) == StatusDraftAction::Stop,
		"blank text with other draft content is not empty");
	Check(!ConfirmStatusDraft(false, sent, saved)
		&& !ConfirmStatusDraft(true, sent, std::nullopt)
		&& !ConfirmStatusDraft(true, sent, DraftSnapshot{ sent, 0 }),
		"refusal, missing readback and missing server date never confirm ownership");
	record.last = ConfirmStatusDraft(true, sent, saved);
	Check(record.last == saved.version(), "readback records the actual server date and fields");

	job.state = State::Attention;
	job.detail = u"Недоступное видео"_s;
	const auto attention = StatusDraftText(job);
	Check(attention == u"⚠ r2: Недоступное видео"_s && !IsCommand(attention),
		"format attention without a command prefix");
	const auto next = 100 + kStatusDraftInterval;
	Check(check(saved, next - 1, next, attention) == StatusDraftAction::Wait
		&& check(saved, next, next, attention) == StatusDraftAction::Write,
		"a status can replace the exact saved version after 30 seconds");
	Check(check(saved, next, next, text) == StatusDraftAction::Wait
		&& check(DraftSnapshot(), next, next, text) == StatusDraftAction::Wait
		&& check(DraftSnapshot{ sent, 111 }, next, next, attention) == StatusDraftAction::Stop,
		"unchanged text is skipped and a different server date loses ownership");
	auto changed = saved;
	changed.content.reply = "reply";
	Check(check(changed, next, next, attention) == StatusDraftAction::Stop,
		"a confirmed status with the same text and date does not own a newly added reply");
	record.last = DraftVersion{ text, 110 };
	Check(check(saved, next, next, attention) == StatusDraftAction::Stop,
		"a legacy text-and-date record cannot prove ownership");
	record.last = saved.version();
	record.stopped = true;
	Check(check(DraftSnapshot(), next, next, attention) == StatusDraftAction::Stop,
		"an empty draft cannot rearm a run after refusal");
	record.stopped = false;
	record.last.reset();
	Check(check(saved, next, next, attention) == StatusDraftAction::Stop,
		"a write interrupted before readback cannot establish ownership");
	record.last = saved.version();
	job.acceptedDraft.reset();
	for (const auto phase : { State::Rescanning, State::Deleting, State::Done }) {
		job.state = phase;
		Check(StatusDraftText(job).isEmpty()
			&& check(saved, next, next, attention) == StatusDraftAction::Stop,
			"there is no draft write during the final rescan or deletion");
	}
	job.state = State::Attention;
	job.statusClosed = true;
	Check(StatusDraftText(job).isEmpty(), "attention after entering the final rescan cannot write");
	job.statusClosed = false;
	record = {};
	for (const auto &origin : { u"saved"_s, u"agent"_s }) {
		job.origin = origin;
		Check(check(DraftSnapshot(), next, next, attention) == StatusDraftAction::Write
			&& check(command, next, next, attention) == StatusDraftAction::Stop,
			"a run without a command draft may use an explicitly empty draft only");
	}
}

void TestStatusDraftStore() {
	auto root = QTemporaryDir();
	const auto account = u"111"_s;
	const auto peer = u"222"_s;
	const auto title = u"Example"_s;
	const auto store = Store(root.path(), account);
	const auto command = DraftSnapshot{ { .text = u" $r2 "_s, .entities = "entities" }, 100 }.version();
	Check(root.isValid() && store.prepare() && store.queueDraft(peer, command)
		&& store.queueDraft(peer, { u"$r2"_s, command.date }),
		"persist the first exact command snapshot for its server date");
	const auto reopened = Store(root.path(), account);
	auto job = reopened.acceptDraft(peer, title, command.date).job.value();
	Check(job.acceptedDraft == command && reopened.jobs().value(peer).acceptedDraft == command,
		"preserve the exact command fields and date through intake and restart");
	auto manifest = Export::VideoFiles::Manifest{ account, peer };
	manifest.telegramDownloadsOnly = true;
	manifest.scanComplete = true;
	const auto entry = Export::VideoFiles::Entry{
		peer, u"10"_s, u"20"_s, u"video.mp4"_s, 1, u"complete"_s,
	};
	manifest.entries.insert(Export::VideoFiles::Key(entry), entry);
	Check(Export::VideoFiles::Write(store.folder(job), manifest).isEmpty()
		&& QDir(root.path()).mkdir(u"progress"_s), "write synthetic metadata only");
	WriteJson(root.filePath(u"progress/111_222.json"_s), {
		{ u"schema"_s, 1 }, { u"account"_s, account }, { u"peer"_s, peer },
		{ u"run"_s, job.run() }, { u"total"_s, 1 }, { u"inCloud"_s, 1 },
	});
	Check(reopened.statusText(job) == u"⏳ r2: скачано 1 из 1 · в облаке 1 из 1"_s,
		"read server-independent counts from the actual shared file paths");
	auto record = StatusDraftRecord{
		.last = DraftSnapshot{ { .text = StatusDraftText(job) }, 110 }.version(),
		.stopped = true,
	};
	Check(store.saveStatusDraft(job, record) && reopened.statusDraft(job).stopped
		&& reopened.statusDraft(job).last == record.last,
		"restore the stop flag and the last server version");
	for (const auto phase : { State::Exported, State::Rescanning, State::Exported }) {
		job.state = phase;
		Check(store.update(job), "advance through and back out of the final rescan");
	}
	Check(reopened.jobs().value(peer).statusClosed
		&& !StatusDraftEligible(reopened.jobs().value(peer)),
		"the final rescan boundary survives rollback without entering deletion");
	const auto retry = DraftSnapshot{ { .text = u"$r2"_s }, 120 }.version();
	Check(store.queueDraft(peer, retry), "observe a new command");
	const auto next = store.acceptDraft(peer, title, retry.date).job.value();
	Check(next.acceptedDraft == retry && StatusDraftEligible(next)
		&& !reopened.statusDraft(next).stopped && !reopened.statusDraft(next).last,
		"a new run never inherits ownership or a stop from the previous run");
	auto agent = store.acceptRequest({ account, peer }, title, u"request-1"_s).job.value();
	Check(!agent.acceptedDraft && StatusDraftEligible(agent),
		"an agent run starts with no owned draft and is eligible for an empty one");
	for (const auto phase : { State::Exported, State::Rescanning, State::Deleting, State::Attention }) {
		agent.state = phase;
		Check(store.update(agent), "advance an agent run into deletion and then attention");
	}
	Check(!StatusDraftEligible(reopened.jobs().value(peer)),
		"an agent run cannot write status after its first deletion phase, even after restart");
}

void TestStatusSaveDoesNotGateCommandsOrDeletion() {
	auto root = QTemporaryDir();
	const auto account = u"111"_s;
	const auto peer = u"222"_s;
	const auto title = u"Example"_s;
	const auto store = Store(root.path(), account);
	Check(root.isValid() && store.prepare(), "prepare an isolated automation store");
	const auto old = store.acceptDraft(peer, title, 100).job.value();
	const auto statusText = StatusDraftText(old);
	const auto statusPath = root.filePath(u"gugram/111/status/222.json"_s);
	Check(store.saveStatusDraft(old, {}), "create the status directory");
	auto legacy = SerializeStatusDraft({}, old);
	legacy.insert(u"pending"_s, true);
	legacy.insert(u"pendingText"_s, statusText);
	WriteJson(statusPath, legacy);

	const auto reopened = Store(root.path(), account);
	const auto unconfirmed = DraftSnapshot{ { .text = statusText }, 101 };
	const auto record = reopened.statusDraft(old);
	Check(!record.last && !record.stopped
		&& CheckStatusDraft(old, record, unconfirmed, u"new status"_s, 0, 0) == StatusDraftAction::Stop
		&& CheckStatusDraft(old, record, DraftSnapshot(), statusText, 0, 0) == StatusDraftAction::Write,
		"a legacy marker cannot prove ownership or suppress a fresh write to an empty draft");
	Check(reopened.queueDraft(peer, { u"$r2"_s, 102 }), "observe a new command");
	auto next = reopened.acceptDraft(peer, title, 102).job.value();
	Check(next.acceptedAt > old.acceptedAt && reopened.statusDraft(next) == StatusDraftRecord(),
		"a new command starts a run without waiting for an old status save");

	for (const auto phase : { State::Exported, State::Rescanning, State::Deleting }) {
		next.state = phase;
		Check(reopened.update(next), "advance independently of the unresolved status save");
	}
	Check(reopened.requestDeletionConfirmation(next, u"nonce"_s),
		"publish a fresh confirmation without settling an old status save");
	next = reopened.jobs().value(peer);
	Check(reopened.armDeletion(next, 42) && reopened.deletionStillArmed(next, 42),
		"the legacy marker does not gate the final deletion authorization");
	auto file = QFile(statusPath);
	Check(file.open(QIODevice::ReadOnly)
		&& QJsonDocument::fromJson(file.readAll()).object() == legacy,
		"command intake and deletion never need to clear or reconcile an old status marker");
}

void TestRecordsAndCoverage() {
	const auto job = Example();
	const auto roundTrip = ParseJob(Serialize(job));
	Check(roundTrip && roundTrip->run() == u"111_222@1765300000123"_s,
		"millisecond run identifier");
	auto record = Serialize(job);
	record.insert(u"folder"_s, u"exports/account_111/../account_111/Test_222"_s);
	Check(!ParseJob(record), "job traversal");
	record = Serialize(job);
	record.insert(u"account"_s, 111);
	Check(!ParseJob(record), "account identifiers must be strings");
	auto manifest = Export::VideoFiles::Manifest{
		.account = u"111"_s, .peer = u"222"_s, .scanComplete = true,
	};
	const auto key = u"222:123:456"_s;
	const auto sha = QString(64, 'a');
	manifest.entries[key] = {
		.peer = u"222"_s, .message = u"123"_s, .document = u"456"_s,
		.status = u"complete"_s, .sha256 = sha,
	};
	auto json = QJsonObject{
		{ u"schema"_s, 1 }, { u"account"_s, u"111"_s }, { u"peer"_s, u"222"_s },
		{ u"run"_s, job.run() }, { u"status"_s, u"verified"_s },
		{ u"videos"_s, QJsonObject{ { key, sha } } },
	};
	auto verdict = ParseVerdict(json);
	Check(verdict && Covers(*verdict, job, manifest), "covering verdict");
	auto staleVerdict = *verdict;
	staleVerdict.videos.insert(u"223:12:34"_s, sha);
	Check(!Covers(staleVerdict, job, manifest), "wait for a new verdict after removing an occurrence");
	const auto different = u"223:123:456"_s;
	auto second = manifest.entries.value(key);
	second.peer = u"223"_s;
	manifest.entries.insert(different, second);
	Check(!Covers(*verdict, job, manifest), "rescan adds migrated peer occurrence");
	manifest.entries.remove(different);
	manifest.entries[key].sha256 = QString(64, 'b');
	Check(!Covers(*verdict, job, manifest), "same key, different bytes");
	manifest.entries[key].sha256 = sha;
	manifest.entries[key].status = u"failed"_s;
	Check(!Covers(*verdict, job, manifest), "failed file");
	manifest.entries[key].status = u"complete"_s;
	manifest.unavailable = 1;
	Check(!Covers(*verdict, job, manifest), "unavailable media");
	manifest.unavailable = 0;
	manifest.scanComplete = false;
	Check(!Covers(*verdict, job, manifest), "incomplete scan");
	manifest.scanComplete = true;
	auto retry = job;
	++retry.acceptedAt;
	Check(!Covers(*verdict, retry, manifest), "stale verified run");
	json.insert(u"status"_s, u"pending"_s);
	verdict = ParseVerdict(json);
	Check(verdict && !Covers(*verdict, job, manifest), "revoked run despite remaining videos");
	json.insert(u"status"_s, u"attention"_s);
	json.insert(u"detail"_s, u"видео недоступно"_s);
	verdict = ParseVerdict(json);
	Check(verdict && ForRun(*verdict, job) && !Covers(*verdict, job, manifest)
		&& verdict->detail == u"видео недоступно"_s, "attention is not authorization");
	json.insert(u"status"_s, u"verified"_s);
	json.remove(u"videos"_s);
	Check(!ParseVerdict(json), "legacy key-only verdict");
	Check(CanTransition(State::Rescanning, State::Exporting), "new occurrence goes back to export");
	Check(CanTransition(State::Deleting, State::Exported), "lost authorization requires fresh rescan");
	Check(CanTransition(State::Deleting, State::Exporting), "changed history requires a new export");
	Check(CanTransition(State::Deleting, State::Done), "recovered confirmation finishes deletion");
	Check(!CanTransition(State::Exported, State::Done), "verification alone cannot finish a job");
	Check(!CanTransition(State::Exporting, State::Deleting), "cannot skip authorization");
	Check(!CanTransition(State::Attention, State::Deleting), "attention cannot delete");
}

void TestClosedMediaCannotAuthorizeDeletion() {
	auto job = Example();
	job.state = State::Deleting;
	job.confirm = u"fresh-confirmation"_s;
	const auto key = u"222:123:456"_s;
	const auto sha = QString(64, 'a');
	auto manifest = Export::VideoFiles::Manifest{
		.account = job.target.account, .peer = job.target.peer, .scanComplete = true,
		.privateFiles = true, .telegramDownloadsOnly = true,
	};
	manifest.entries[key] = {
		.peer = job.target.peer, .message = u"123"_s, .document = u"456"_s,
		.name = u"synthetic.mp4"_s, .size = 1, .status = u"complete"_s, .sha256 = sha,
	};
	constexpr auto now = qint64(1765300000500);
	auto verdict = Verdict{
		.account = job.target.account, .peer = job.target.peer, .run = job.run(),
		.status = VerdictStatus::Verified, .videos = { { key, sha } },
		.confirmation = job.confirm, .confirmedAt = now / 1000.,
	};
	auto confirmation = DeletionConfirmation();
	confirmation.published(job.confirm, 100);
	const auto decision = [&] {
		return confirmation.action(job, &verdict, Covers(verdict, job, manifest), now, 200);
	};
	Check(decision() == ConfirmationAction::Ready, "the ordinary video is covered by a fresh verdict");
	auto extraVideos = 0;
	const auto visit = [&](ExtendedMedia media) {
		Export::ScanExtendedMedia(media, [&](MediaKind kind) {
			extraVideos += (kind == MediaKind::Video);
		}, [&] { ++manifest.unavailable; });
	};
	visit({ FullMedia{ MediaKind::Photo } });
	Check(!manifest.unavailable && !extraVideos && decision() == ConfirmationAction::Ready,
		"full non-video media does not block a verified regular video");
	visit({ FullMedia{ MediaKind::Video } });
	Check(!manifest.unavailable && extraVideos == 1, "full video is passed to the media scanner");
	auto root = QTemporaryDir();
	const auto store = Store(root.path(), job.target.account);
	Check(root.isValid() && store.prepare() && QDir().mkpath(store.folder(job)),
		"prepare a synthetic automation export");
	for (const auto duration : { std::optional<int>(), std::optional(12) }) {
		manifest.unavailable = 0;
		visit({ PreviewMedia{ duration } });
		Check(manifest.unavailable == 1 && extraVideos == 1 && !Exported(manifest)
			&& decision() != ConfirmationAction::Ready,
			"a closed preview blocks completion and deletion even without a duration");
		Check(Export::VideoFiles::Write(store.folder(job), manifest).isEmpty(), "persist the failed scan");
		auto issue = Export::AutomationDisk::ManifestIssue::None;
		Check(!Covers(verdict, job, store.manifest(job, &issue))
			&& issue == Export::AutomationDisk::ManifestIssue::Incomplete,
			"the persisted scan goes to attention despite the verified regular video");
	}
}

void TestMutablePollAndAmbiguousFileBlockVerifiedVideo() {
	using namespace Export::VideoRich;
	Check(MutablePollAttachments(true, false, false)
		&& MutablePollAttachments(true, true, false)
		&& MutablePollAttachments(false, false, true),
		"open-answer polls and active polls with answer media block automation");
	Check(!MutablePollAttachments(false, true, true)
		&& !MutablePollAttachments(false, false, false),
		"a closed fixed poll or a live text-only fixed poll is not a blocker");
	for (const auto &file : { u"clip.HEVC"_s, u"clip.h264"_s, u"clip.h265"_s,
			u"clip.mkv"_s, u"clip.ts"_s, u"clip.mp4"_s, u"clip.M4A "_s,
			u"clip.3g2"_s, u"clip.weba"_s, u"clip.oga"_s, u"clip.mka"_s,
			u"clip.opus"_s, u"clip.wma"_s }) {
		Check(DocumentKind(u"text/plain", { file }, false, true) == Kind::Ambiguous,
			"a possible-video extension is ambiguous even against a known non-video MIME");
	}
	for (const auto mime : { u" Audio/MP4 ", u"audio/x-m4a", u"audio/3gpp",
			u"audio/3gpp2", u"audio/webm", u"audio/ogg", u"application/ogg",
			u"application/mp4", u"audio/x-matroska", u"application/x-matroska",
			u"audio/x-ms-wma" }) {
		Check(DocumentKind(mime, { u"clip.txt"_s }, false, true) == Kind::Ambiguous,
			"a possible-video MIME is ambiguous without a matching extension");
	}
	Check(DocumentKind(u"application/octet-stream", {}, false, true) == Kind::Ambiguous
		&& DocumentKind(u"application/x-synthetic-unknown", {}, false, true) == Kind::Ambiguous
		&& DocumentKind(u"", {}, false, true) == Kind::Ambiguous
		&& DocumentKind(u"video/hevc", { u"clip.hevc"_s }, false, true) == Kind::Ambiguous,
		"undefined, unknown, generic or possible-video MIME cannot establish a non-video file");
	Check(DocumentKind(u"application/pdf", { u"notes.pdf"_s }, false, true) == Kind::Other
		&& DocumentKind(u"audio/mpeg", { u"clip.mp3"_s }, false, true) == Kind::Other
		&& DocumentKind(u"application/octet-stream", { u"clip.hevc"_s }, true, true) == Kind::Video
		&& DocumentKind(u"audio/mp4", { u"clip.m4a"_s }, true, true) == Kind::Video
		&& DocumentKind(u"audio/mp4", { u"clip.m4a"_s }, false, false) == Kind::Other
		&& DocumentKind(u"application/octet-stream", { u"clip.hevc"_s }, false, false) == Kind::Other
		&& DocumentKind(u"video/mp4", { u"clip.mp4"_s }, false, false) == Kind::Video,
		"known non-video, tagged video and manual export retain their behavior");

	auto job = Example();
	job.state = State::Deleting;
	job.confirm = u"fresh-confirmation"_s;
	const auto key = u"222:123:456"_s;
	const auto sha = QString(64, 'a');
	auto manifest = Export::VideoFiles::Manifest{
		.account = job.target.account, .peer = job.target.peer, .scanComplete = true,
		.privateFiles = true, .telegramDownloadsOnly = true,
	};
	manifest.entries[key] = {
		.peer = job.target.peer, .message = u"123"_s, .document = u"456"_s,
		.name = u"synthetic.mp4"_s, .size = 1, .status = u"complete"_s, .sha256 = sha,
	};
	constexpr auto now = qint64(1765300000500);
	const auto verdict = Verdict{
		.account = job.target.account, .peer = job.target.peer, .run = job.run(),
		.status = VerdictStatus::Verified, .videos = { { key, sha } },
		.confirmation = job.confirm, .confirmedAt = now / 1000.,
	};
	auto confirmation = DeletionConfirmation();
	confirmation.published(job.confirm, 100);
	const auto decision = [&] {
		return confirmation.action(job, &verdict, Covers(verdict, job, manifest), now, 200);
	};
	Check(decision() == ConfirmationAction::Ready, "the previously verified video is covered");
	auto root = QTemporaryDir();
	const auto store = Store(root.path(), job.target.account);
	Check(root.isValid() && store.prepare() && QDir().mkpath(store.folder(job)),
		"prepare a synthetic automation export");
	const auto checkBlocked = [&](QStringView mime, const QString &filename) {
		const auto file = DocumentKind(mime, { filename }, false, true);
		const auto selection = Select({ { 456, Kind::Video }, { 789, file } }, {});
		Check(selection.ambiguousDocument && selection.videos == QList<qsizetype>{ 0 },
			"an untagged container blocks the scan alongside a verified video");
		manifest.scanComplete = !selection.ambiguousDocument;
		Check(!Exported(manifest) && decision() != ConfirmationAction::Ready,
			"the scan cannot authorize deletion using only the verified video");
		Check(Export::VideoFiles::Write(store.folder(job), manifest).isEmpty(), "persist the failed scan");
		auto issue = Export::AutomationDisk::ManifestIssue::None;
		Check(!Covers(verdict, job, store.manifest(job, &issue))
			&& issue == Export::AutomationDisk::ManifestIssue::Incomplete,
			"the persisted scan goes to attention despite the verified regular video");
	};
	checkBlocked(u"audio/mp4", u"clip.m4a"_s);
	checkBlocked(u"application/octet-stream", u"clip.hevc"_s);
}

void TestDeletionConfirmation() {
	using Action = ConfirmationAction;
	auto job = Example();
	job.state = State::Deleting;
	job.confirm = u"nonce-first"_s;
	constexpr auto kCheckedAt = 1765300020.125;
	constexpr auto kCheckedMs = 1765300020125LL;
	constexpr auto kPublishedMs = 1400000LL;
	const auto key = u"222:123:456"_s;
	const auto sha = QString(64, 'a');
	auto manifest = Export::VideoFiles::Manifest{
		.account = job.target.account, .peer = job.target.peer, .scanComplete = true,
	};
	manifest.entries[key] = {
		.peer = job.target.peer, .message = u"123"_s, .document = u"456"_s,
		.status = u"complete"_s, .sha256 = sha,
	};
	auto json = QJsonObject{
		{ u"schema"_s, 1 }, { u"account"_s, job.target.account },
		{ u"peer"_s, job.target.peer }, { u"run"_s, job.run() },
		{ u"status"_s, u"verified"_s }, { u"videos"_s, QJsonObject{ { key, sha } } },
		{ u"confirmation"_s, job.confirm }, { u"confirmedAt"_s, kCheckedAt },
	};
	auto confirmation = DeletionConfirmation();
	auto verdict = ParseVerdict(json);
	Check(verdict && verdict->confirmation == job.confirm && verdict->confirmedAt == kCheckedAt,
		"parse the nonce and the fractional timestamp emitted by the ingest service");
	const auto prepared = verdict;
	Check(prepared == ParseVerdict(json), "an unchanged poll preserves the prepared verdict");
	auto changed = json;
	changed.insert(u"confirmedAt"_s, kCheckedAt + 1);
	Check(prepared != ParseVerdict(changed), "a different confirmation invalidates preparation");
	changed.insert(u"status"_s, u"pending"_s);
	Check(prepared != ParseVerdict(changed), "an observed revocation invalidates preparation");
	const auto decide = [&](qint64 nowMs, qint64 monotonicMs = kPublishedMs) {
		return confirmation.action(job, verdict ? &*verdict : nullptr,
			verdict && Covers(*verdict, job, manifest), nowMs, monotonicMs);
	};
	Check(decide(kCheckedMs, kPublishedMs) == Action::Request
		&& !confirmation.consume(job, *verdict, kCheckedMs, kPublishedMs),
		"a new process must not reuse a published nonce from disk");
	confirmation.published(job.confirm, kPublishedMs);
	Check(decide(kCheckedMs - 1) == Action::Wait, "future timestamps cannot authorize deletion");
	Check(decide(kCheckedMs + 59999) == Action::Ready, "fresh until just before 60 seconds");
	Check(decide(kCheckedMs + 60000) == Action::Request, "rotate at exactly 60 seconds");
	Check(!confirmation.consume(job, *verdict, kCheckedMs + 60000, kPublishedMs),
		"expiry between reading the verdict and sending still blocks the request");
	Check(decide(kCheckedMs + 1, kPublishedMs + 59999) == Action::Ready,
		"a backwards wall-clock adjustment cannot invalidate a still-fresh nonce");
	Check(decide(kCheckedMs + 1, kPublishedMs + 60000) == Action::Request
		&& !confirmation.consume(job, *verdict, kCheckedMs + 1, kPublishedMs + 60000),
		"a rolled-back wall clock cannot authorize a nonce after its publication deadline");
	verdict.reset();
	Check(decide(kCheckedMs + 59999, kPublishedMs + 59999) == Action::Wait,
		"an unanswered nonce can wait until its monotonic deadline");
	Check(decide(kCheckedMs + 59999, kPublishedMs + 60000) == Action::Request,
		"the publication deadline rotates an unanswered nonce even without a verdict");
	verdict = ParseVerdict(json);
	verdict->confirmation.clear();
	Check(decide(kCheckedMs, kPublishedMs) == Action::Wait, "initial coverage is not a confirmation");
	Check(decide(kCheckedMs, kPublishedMs + 60000) == Action::Request,
		"a slow verified verdict without a matching nonce cannot extend the deadline");
	verdict->confirmation = job.confirm;
	verdict->confirmedAt = 0.;
	Check(decide(kCheckedMs, kPublishedMs) == Action::Wait, "missing confirmation timestamp");
	verdict->confirmedAt = kCheckedAt;
	verdict->run = u"111_222@1765300000000"_s;
	Check(decide(kCheckedMs, kPublishedMs) == Action::Wait, "a prior run cannot confirm this job");
	verdict->run = job.run();
	verdict->status = VerdictStatus::Pending;
	Check(decide(kCheckedMs, kPublishedMs) == Action::Wait, "revocation cannot confirm this job");
	verdict->status = VerdictStatus::Verified;
	verdict->videos[key] = QString(64, 'b');
	Check(decide(kCheckedMs, kPublishedMs) == Action::Wait, "matching nonce cannot override incomplete coverage");
	verdict->videos[key] = sha;
	Check(confirmation.consume(job, *verdict, kCheckedMs, kPublishedMs), "consume a fresh confirmation");
	Check(decide(kCheckedMs, kPublishedMs) == Action::Request
		&& !confirmation.consume(job, *verdict, kCheckedMs, kPublishedMs),
		"a confirmation is single-use even within its window");
	job.groupDeletion = GroupDeletion::Left;
	job.confirm = u"nonce-second"_s;
	confirmation.published(job.confirm, kPublishedMs);
	Check(decide(kCheckedMs, kPublishedMs) == Action::Wait, "the leave verdict cannot authorize history deletion");
	verdict->confirmation = job.confirm;
	Check(confirmation.consume(job, *verdict, kCheckedMs, kPublishedMs), "new confirmation for the next phase");

	json.insert(u"status"_s, u"attention"_s);
	json.insert(u"detail"_s, u"удаление не удалось подтвердить вовремя"_s);
	verdict = ParseVerdict(json);
	Check(decide(kCheckedMs, kPublishedMs + 60000) == Action::Attention
		&& !confirmation.consume(job, *verdict, kCheckedMs, kPublishedMs + 60000)
		&& CanTransition(job.state, State::Attention),
		"The ingest service's final attention verdict stops nonce rotation and cannot authorize deletion");
	verdict->run = u"111_222@1765300000000"_s;
	Check(decide(kCheckedMs, kPublishedMs + 60000) == Action::Request,
		"attention for an old run does not stop the current nonce rotation");
}

void TestSaved() {
	constexpr auto self = quint64(111);
	constexpr auto other = quint64(222);
	const auto input = QVector<SavedMessage>{
		{ .id = 260, .replyTo = 10,
			.authoredBySelf = IsOwnSavedMessage(self, self, std::nullopt, false), .text = u"$R2"_s },
		{ .id = 271, .replyTo = 10, .authoredBySelf = true, .text = u"$r2 keep"_s },
		{ .id = 261, .source = u"300"_s, .forwarded = true },
		{ .id = 10, .source = u"200"_s, .forwarded = true },
		{ .id = 262, .authoredBySelf = true, .text = u"$r2"_s },
		{ .id = 263, .replyTo = 262, .authoredBySelf = true, .text = u"$r2"_s },
		{ .id = 264, .source = u"?"_s, .forwarded = true },
		{ .id = 265, .replyTo = 264, .authoredBySelf = true, .text = u"$r2"_s },
		{ .id = 266, .replyTo = 261, .authoredBySelf = true, .text = u"$r2 please"_s },
		{ .id = 267, .replyTo = 261,
			.authoredBySelf = IsOwnSavedMessage(self, self, other, false), .text = u"$r2"_s },
		{ .id = 268, .replyTo = 261, .authoredBySelf = true, .text = u"$r2"_s, .forwarded = true },
		{ .id = 269, .replyTo = 50, .authoredBySelf = true, .text = u"$r2"_s },
		{ .id = 270, .replyTo = 261,
			.authoredBySelf = IsOwnSavedMessage(self, self, self, false), .text = u"$r2"_s },
		{ .id = 272, .replyTo = 261,
			.authoredBySelf = IsOwnSavedMessage(self, self, self, true), .text = u"$r2"_s },
		{ .id = 273, .replyTo = 261,
			.authoredBySelf = IsOwnSavedMessage(self, other, self, false), .text = u"$r2"_s },
	};
	const auto result = MatchSaved(input, 100);
	Check(result.size() == 2, "only direct self-authored replies in Saved Messages qualify");
	Check(result[0].id == 260 && result[0].replyTo == 10 && result[0].peer == u"200"_s,
		"self reply with no sender or out flag selects only the replied-to copy, even before the cursor");
	Check(result[1].id == 270 && result[1].replyTo == 261 && result[1].peer == u"300"_s,
		"self reply with an explicit sender and no out flag selects its own copy");
	Check(MatchSaved(input, 270).isEmpty(), "cursor prevents replay");
}

void TestSavedObservationStart() {
	auto root = QTemporaryDir();
	auto otherRoot = QTemporaryDir();
	const auto account = u"111"_s;
	const auto store = Store(root.path(), account);
	Check(root.isValid() && otherRoot.isValid() && store.prepare(), "prepare observation store");
	const auto reply = SavedCommand{ 20, u"222"_s, 19 };
	Check(!store.startSavedObservation() && !store.savedCursor().precedes(20)
		&& !store.queueSaved(reply) && !store.advanceSavedCursor(30),
		"do not inspect or advance Saved Messages before persisting a history head");

	const auto initial = store.startSavedObservation(19);
	Check(initial && initial->observationTopId == 19 && initial->id == 19 && initial->pending.isEmpty(),
		"first observation records the current history head as its cursor");
	const auto reopened = Store(root.path(), account);
	const auto resumed = reopened.startSavedObservation();
	Check(resumed && resumed->observationTopId == 19 && resumed->id == 19
		&& !resumed->precedes(18) && !resumed->precedes(19) && resumed->precedes(20),
		"accept a higher ID even in the same server second or on a later restart");
	const auto matched = MatchSaved({
		{ .id = 18, .source = u"222"_s, .forwarded = true },
		{ .id = 19, .replyTo = 18, .authoredBySelf = true, .text = u"$r2"_s },
		{ .id = 20, .replyTo = 18, .authoredBySelf = true, .text = u"$r2"_s },
	}, resumed->id);
	Check(matched.size() == 1 && matched.front().id == 20,
		"ignore the old reply and accept the new reply to the same older forward");
	Check(reopened.queueSaved(reply) && reopened.advanceSavedCursor(30),
		"persist the offline reply and advance its history cursor");
	const auto advanced = reopened.startSavedObservation(400);
	Check(advanced && advanced->observationTopId == 19 && advanced->id == 30
		&& advanced->pending.size() == 1 && advanced->pending.front().id == 20
		&& !advanced->precedes(30) && advanced->precedes(31),
		"a later history head cannot replace an established observation or swallow offline replies");

	const auto otherAccount = Store(root.path(), u"333"_s);
	const auto otherStore = Store(otherRoot.path(), account);
	Check(otherAccount.prepare() && otherStore.prepare(), "prepare independent observation stores");
	const auto accountStart = otherAccount.startSavedObservation(500);
	const auto rootStart = otherStore.startSavedObservation(0);
	const auto empty = otherStore.startSavedObservation();
	Check(accountStart && accountStart->observationTopId == 500
		&& rootStart && empty && empty->observationTopId == 0 && empty->id == 0 && empty->precedes(1),
		"account and root have independent observation starts, including persistently empty history");

	const auto file = root.filePath(u"gugram/111/saved.json"_s);
	for (const auto &oldClock : { u"startedAt"_s, u"serverStartedAt"_s }) {
		WriteJson(file, {
			{ u"schema"_s, 1 }, { u"cursor"_s, 50 }, { oldClock, 900 },
			{ u"pending"_s, QJsonArray{ QJsonObject{
				{ u"id"_s, 20 }, { u"peer"_s, u"222"_s }, { u"replyTo"_s, 19 },
			} } },
		});
		Check(!reopened.startSavedObservation() && !reopened.advanceSavedCursor(60),
			"an old timestamp cannot establish a message ID boundary");
		const auto top = oldClock == u"startedAt"_s ? 70 : 40;
		const auto next = std::max(50, top);
		const auto migrated = reopened.startSavedObservation(top);
		Check(migrated && migrated->observationTopId == top && migrated->id == next
			&& migrated->pending.size() == 1 && migrated->pending.front().id == 20
			&& !migrated->precedes(next) && migrated->precedes(next + 1),
			"migration preserves queued replies and never moves the cursor backwards");
	}
	Check(QFile::remove(file) && QDir().mkdir(file) && !reopened.startSavedObservation(0)
		&& !reopened.queueSaved(reply) && !reopened.advanceSavedCursor(60),
		"observation must not start unless its boundary can be saved");
	Check(QDir().rmdir(file) && reopened.startSavedObservation(0) && reopened.advanceSavedCursor(60),
		"observation can proceed when storage recovers");
}

void TestCommandAcceptance() {
	auto root = QTemporaryDir();
	const auto peer = u"222"_s;
	const auto title = u"Example"_s;
	const auto store = Store(root.path(), u"111"_s);
	Check(root.isValid() && store.prepare(), "prepare command store");
	Check(!store.acceptDraft(peer, title, 0).handled, "a draft must have a server date");
	const auto draft = store.acceptDraft(peer, title, 100).job;
	Check(draft && draft->origin == u"draft"_s, "a Telegram draft starts a job");

	const auto saved = SavedCommand{ 30, peer, 10 };
	Check(store.startSavedObservation(0) && store.queueSaved(saved) && store.advanceSavedCursor(50),
		"persist unresolved Saved command and advance the cursor");
	const auto reopened = Store(root.path(), u"111"_s);
	const auto pending = reopened.savedCursor();
	Check(pending.id == 50 && pending.pending.size() == 1
		&& pending.pending.front().id == 30 && pending.pending.front().replyTo == 10,
		"the Saved command keeps its forwarded-message context across restart");
	const auto reply = reopened.acceptSaved({ 30, u"999"_s, 20 }, title).job;
	Check(reply && reply->origin == u"saved"_s && reply->target.peer == peer
		&& reply->acceptedAt > draft->acceptedAt,
		"a distinct Saved ID starts a new run and cannot retarget a queued reply");
	Check(reopened.queueSaved(saved) && !reopened.acceptSaved(saved, title).job
		&& !reopened.acceptDraft(peer, title, 100).job,
		"neither command can replay after a new run");

	const auto late = reopened.acceptDraft(peer, title, 80).job;
	Check(late && late->acceptedAt > reply->acceptedAt,
		"an unseen draft date starts a run even if lower than a previous date");
	const auto other = reopened.acceptDraft(u"333"_s, title, 80).job;
	Check(other.has_value(), "draft identity includes the peer");

	Check(QFile::remove(root.filePath(u"jobs/111_222.json"_s))
		&& !reopened.acceptDraft(peer, title, 100).job
		&& !reopened.acceptDraft(peer, title, 80).job
		&& !reopened.acceptSaved(saved, title).job && !reopened.jobs().contains(peer),
		"archiving a job does not let either source replay");
	Check(reopened.acceptDraft(peer, title, 101).job.has_value(),
		"a fresh draft can retry after archival");
}

void TestDestinationConflict() {
	auto root = QTemporaryDir();
	const auto store = Store(root.path(), u"111"_s);
	const auto title = u"Example"_s;
	Check(root.isValid() && store.prepare(), "prepare destination conflict store");
	const auto destination = root.filePath(u"exports/account_111/Example_222"_s);
	WriteJson(destination, { { u"untouched"_s, true } });
	const auto rejected = store.acceptDraft(u"222"_s, title, 100);
	Check(rejected.handled && rejected.job && rejected.job->state == State::Attention
		&& !rejected.job->detail.isEmpty() && QFileInfo(destination).isFile(),
		"blocked export destination becomes attention without changing the obstacle");

	const auto jobDirectory = root.filePath(u"jobs/111_333.json"_s);
	Check(QDir().mkdir(jobDirectory), "block a primary job file with a directory");
	const auto rejectedPath = store.acceptDraft(u"333"_s, title, 100);
	Check(rejectedPath.handled && rejectedPath.job && rejectedPath.job->state == State::Attention,
		"directory at job path produces durable attention");
	Check(!QFileInfo::exists(root.filePath(u"exports/account_111/Example_333"_s)),
		"blocked job file is detected before touching the export destination");

	const auto linkPath = root.filePath(u"jobs/111_444.json"_s);
	Check(QFile::link(root.filePath(u"nonexistent"_s), linkPath), "create a dangling job symlink");
	const auto command = SavedCommand{ 31, u"444"_s, 10 };
	Check(store.startSavedObservation(0) && store.queueSaved(command), "queue Saved reply for blocked job path");
	const auto saved = store.acceptSaved(command, title);
	Check(saved.handled && saved.job && saved.job->state == State::Attention
		&& QFileInfo(linkPath).isSymLink() && store.savedCursor().pending.isEmpty(),
		"a dangling symlink is not overwritten and the Saved command is retired");

	const auto reopened = Store(root.path(), u"111"_s);
	reopened.recoverCommands();
	Check(reopened.jobs().size() == 3
		&& !reopened.acceptDraft(u"333"_s, title, 100).job
		&& reopened.acceptDraft(u"555"_s, title, 100).job.has_value(),
		"blocked paths remain distinct and do not prevent another job after restart");
	Check(QDir().rmdir(jobDirectory), "unblock the primary job path");
	const auto retry = reopened.acceptDraft(u"333"_s, title, 101).job;
	Check(retry && retry->state == State::Exporting && retry->acceptedAt > rejectedPath.job->acceptedAt
		&& QFile::remove(jobDirectory) && !reopened.jobs().contains(u"333"_s),
		"a new command retries a repaired path without resurrecting stale local attention");
}

#ifdef Q_OS_UNIX
void TestManifestFifo() {
	auto root = QTemporaryDir();
	const auto account = u"111"_s;
	const auto store = Store(root.path(), account);
	const auto title = u"Example"_s;
	Check(root.isValid() && store.prepare(), "prepare FIFO test store");
	const auto folder = root.filePath(u"exports/account_111/Example_222"_s);
	const auto fifo = QFile::encodeName(QDir(folder).filePath(u"video-export.json"_s));
	Check(QDir().mkdir(folder) && ::mkfifo(fifo.constData(), 0600) == 0,
		"put a FIFO with no writer in place of the manifest");

	Check(store.queueDraft(u"222"_s, { u"$r2"_s, 100 }), "observe a command for the affected chat");
	const auto affected = store.acceptDraft(u"222"_s, title, 100);
	Check(affected.handled && affected.job && store.folder(*affected.job) == folder
		&& store.pendingDrafts().isEmpty(), "the FIFO must not block command intake");
	auto issue = Export::AutomationDisk::ManifestIssue::None;
	const auto incomplete = store.manifest(*affected.job, &issue);
	Check(issue == Export::AutomationDisk::ManifestIssue::Incomplete && !incomplete.scanComplete,
		"the FIFO must not count as a readable manifest");

	const auto otherPeer = u"333"_s;
	auto other = store.acceptDraft(otherPeer, title, 101);
	Check(other.handled && other.job, "accept a command for another chat on the same account");
	auto manifest = Export::VideoFiles::Manifest{ account, otherPeer, title, u"complete"_s, true };
	manifest.privateFiles = manifest.telegramDownloadsOnly = true;
	Check(Export::VideoFiles::Write(store.folder(*other.job), manifest).isEmpty(),
		"write the other chat's manifest");
	const auto complete = store.manifest(*other.job, &issue);
	other.job->state = State::Exported;
	Check(issue == Export::AutomationDisk::ManifestIssue::None && Exported(complete)
		&& store.update(*other.job) && store.jobs().value(otherPeer).state == State::Exported,
		"the other chat reaches exported while the FIFO is still in place");
	struct stat info = {};
	Check(::lstat(fifo.constData(), &info) == 0 && S_ISFIFO(info.st_mode),
		"reading must leave the FIFO unchanged");
}
#endif // Q_OS_UNIX

void TestCommandRecovery() {
	auto root = QTemporaryDir();
	const auto store = Store(root.path(), u"111"_s);
	Check(root.isValid() && store.prepare(), "prepare interrupted command store");
	const auto job = Example();
	const auto peer = job.target.peer;
	const auto title = u"Example"_s;
	const auto primary = root.filePath(u"jobs/111_222.json"_s);
	const auto journal = root.filePath(u"gugram/111/pending/222.json"_s);
	WriteJson(journal, {
		{ u"schema"_s, 1 },
		{ u"job"_s, Serialize(job) },
		{ u"token"_s, u"draft/222/100"_s },
	});
	Check(store.jobs().isEmpty() && QDir().mkdir(primary),
		"the path became blocked after staging a command");
	const auto restarted = Store(root.path(), u"111"_s);
	restarted.recoverCommands();
	const auto restored = restarted.jobs().value(peer);
	Check(restored.run() == job.run() && restored.state == State::Attention
		&& QFileInfo(primary).isDir() && !QFileInfo::exists(journal)
		&& !restarted.acceptDraft(peer, title, 100).job,
		"recovery acknowledges the same run as local attention without overwriting the obstruction");
}

void TestCorruptCommandRecovery() {
	auto root = QTemporaryDir();
	const auto account = u"111"_s;
	const auto peer = u"222"_s;
	const auto title = u"Example"_s;
	const auto store = Store(root.path(), account);
	Check(root.isValid() && store.prepare(), "prepare corrupt journal store");

	const auto initial = store.acceptDraft(peer, title, 100).job;
	Check(initial.has_value(), "accept the first draft");
	auto old = *initial;
	for (const auto state : { State::Exported, State::Rescanning, State::Deleting }) {
		old.state = state;
		Check(store.update(old), "advance the old run to deletion");
	}
	Check(store.requestDeletionConfirmation(old, u"old-nonce"_s), "publish an old nonce");
	old = store.jobs().value(peer);
	Check(store.armDeletion(old, 15) && store.confirmPartialDeletion(old, 15),
		"leave an old deletion armed with partial history");

	const auto dir = QDir(root.filePath(u"gugram/111/pending"_s));
	const auto journal = dir.filePath(u"222.json"_s);
	const auto payload = QByteArray("{ invalid json");
	{
		auto file = QFile(journal);
		Check(file.open(QIODevice::WriteOnly) && file.write(payload) == payload.size(),
			"write a malformed journal for the armed chat");
	}
	WriteJson(dir.filePath(u"999.json"_s), {});
	Check(!store.jobs().contains(peer) && !store.armDeletion(old, 15),
		"the journal blocks deletion before recovery");

	const auto reopened = Store(root.path(), account);
	reopened.recoverCommands();
	const auto held = reopened.jobs().value(peer);
	Check(held.run() == old.run() && held.state == State::Attention && !held.detail.isEmpty()
		&& !held.deleteMaxId && held.confirm.isEmpty() && !held.partialHistory
		&& !reopened.armDeletion(old, 15),
		"recovery exposes attention without reviving the old deletion");
	const auto archived = dir.entryList({ u"222.json.*.corrupt"_s }, QDir::Files);
	Check(!QFileInfo::exists(journal) && archived.size() == 1, "quarantine the corrupt journal");
	auto file = QFile(dir.filePath(archived.front()));
	Check(file.open(QIODevice::ReadOnly) && file.readAll() == payload,
		"quarantine preserves the bytes of the invalid journal");
	Check(reopened.jobs().value(u"999"_s).state == State::Attention
		&& !reopened.jobs().value(u"999"_s).detail.isEmpty()
		&& reopened.acceptDraft(u"777"_s, title, 100).job.has_value(),
		"corruption before first publication is visible and does not block other chats");

	Check(!reopened.acceptDraft(peer, title, 100).job, "an accepted draft still cannot replay");
	const auto retry = reopened.acceptDraft(peer, title, 101).job;
	Check(retry && retry->acceptedAt > old.acceptedAt && retry->state == State::Exporting
		&& !retry->deleteMaxId && retry->confirm.isEmpty() && !retry->partialHistory
		&& retry->groupDeletion == GroupDeletion::None && !reopened.armDeletion(old, 15),
		"a fresh draft replaces attention with an unarmed run");
	reopened.recoverCommands();
	Check(reopened.jobs().value(peer).run() == retry->run()
		&& dir.entryList({ u"222.json.*.corrupt"_s }, QDir::Files) == archived,
		"a later restart ignores the preserved journal");
}

void TestRescanRestartLimit() {
	auto root = QTemporaryDir();
	const auto account = u"111"_s;
	const auto peer = u"222"_s;
	const auto store = Store(root.path(), account);
	Check(root.isValid() && store.prepare(), "prepare rescan retry store");
	const auto original = store.acceptDraft(peer, u"Example"_s, 100).job;
	Check(original && original->rescanRestarts == 0, "new jobs have the full rescan budget");
	auto job = *original;
	job.state = State::Exported;
	Check(store.update(job), "finish the initial export");

	for (auto attempt = 0; attempt != 6; ++attempt) {
		const auto reopened = Store(root.path(), account);
		job = reopened.jobs().value(peer);
		Check(job.rescanRestarts == attempt && job.run() == original->run(),
			"reopening the store preserves the count for the same run");
		job.state = State::Rescanning;
		Check(reopened.update(job), "begin a final rescan");
		job.state = RestartUnstableRescan(job);
		Check(job.state == (attempt < 5 ? State::Exported : State::Attention),
			"retry the first five unstable scans and stop at the sixth");
		Check(reopened.update(job), "persist the retry or terminal attention");
	}
	Check(store.jobs().value(peer).state == State::Attention,
		"the exhausted run cannot resume automatically");
	const auto retry = store.acceptDraft(peer, u"Example"_s, 101).job;
	Check(retry && retry->run() != original->run() && retry->rescanRestarts == 0,
		"only a new run starts with an untouched rescan budget");
}

void TestReservedFolders() {
	auto temporary = QTemporaryDir();
	const auto root = temporary.filePath(u"automation"_s);
	const auto alias = temporary.filePath(u"alias"_s);
	const auto looksSimilar = temporary.filePath(u"automation-other"_s);
	Check(temporary.isValid() && QDir().mkdir(root) && QFile::link(root, alias),
		"prepare a reserved folder with a symlink alias");
	using Export::AutomationDisk::InAutomationRoot;
	Check(InAutomationRoot(root, root)
		&& InAutomationRoot(root, root + u"/exports/nonexistent"_s)
		&& InAutomationRoot(root, alias + u"/exports/nonexistent"_s),
		"manual export cannot use the root, descendants or symlink aliases");
	Check(!InAutomationRoot(root, temporary.path()) && !InAutomationRoot(root, looksSimilar),
		"a parent or a sibling sharing the prefix is not inside the reserved root");
}

void TestBoundedHistoryRecovery() {
	const auto getHistory = [](QVector<int> history, int offsetId, int maxId) {
		const auto first = std::find_if(history.cbegin(), history.cend(), [=](int id) {
			return !offsetId || id < offsetId;
		});
		return first != history.cend() && (!maxId || *first < maxId)
			? std::optional(*first)
			: std::nullopt;
	};
	Check(!EmptyHistoryDeleteBound(true, {}), "no retained IDs cannot authorize empty-history deletion");
	Check(!EmptyHistoryDeleteBound(true, { 0, -1, qint64(std::numeric_limits<int>::max()) + 1 }),
		"invalid retained IDs cannot turn into an unbounded request");
	Check(EmptyHistoryDeleteBound(true, { 19, 7, 38, 0 }) == 38,
		"only the highest verified retained ID supplies the empty-history request bound");
	Check(!EmptyHistoryDeleteBound(false, { 19, 7, 38 }),
		"a group or channel cannot automatically leave an empty history");
	const auto bound = 20;
	const auto offset = BoundedHistoryOffset(bound);
	Check(!getHistory({ 22, 20, 18 }, 0, bound + 1),
		"the old first page loses the in-range message because max_id follows limit");
	Check(getHistory({ 22, 20, 18 }, offset, offset) == bound,
		"a message newer than the deletion bound must not hide history at the bound");
	Check(!getHistory({ 22, 21 }, offset, offset), "an entirely newer history is empty in range");
	Check(BoundedHistoryOffset(std::numeric_limits<int>::max()) == 0,
		"the largest possible ID needs no upper bound");
}

void TestChannelScanVersion() {
	auto version = ChannelScanVersion();
	Check(!version.matches(100) && !version.pts(), "a missing scan cannot authorize leave");
	Check(!version.observe(std::nullopt) && !version.observe(0), "each page needs a usable channel pts");
	Check(version.observe(100) && version.observe(100), "all channel pages have the same pts");
	Check(!version.observe(101) && !version.observe(99), "either pts change invalidates the scan");
	Check(version.matches(100) && !version.matches(std::nullopt) && !version.matches(101),
		"final history must report the scan's pts even when its top message ID is unchanged");
	Check(!version.matches(99) && version.pts() == 100,
		"local channel updates cannot lag behind a rescan either");
}

void TestFullScan() {
	namespace Files = Export::VideoFiles;
	auto manifest = Files::Manifest{ .scanComplete = true };
	const auto current = u"222:15:7"_s;
	const auto migrated = u"223:15:7"_s;
	manifest.entries[current] = {
		.peer = u"222"_s, .message = u"15"_s, .document = u"7"_s,
		.name = u"complete.mp4"_s, .size = 1, .status = u"complete"_s,
		.sha256 = QString(64, 'a'),
	};
	manifest.entries[migrated] = {
		.peer = u"223"_s, .message = u"15"_s, .document = u"7"_s,
		.name = u"stale.mp4"_s, .size = 1, .status = u"pending"_s,
	};
	Check(SameOccurrences(manifest, { current, migrated }), "matching full history");
	Check(!SameOccurrences(manifest, { current }), "missing migrated occurrence invalidates scan");
	Check(!SameOccurrences(manifest, { current, migrated, u"222:16:8"_s }),
		"new video invalidates scan");
	Check(!SameOccurrences(manifest, { current, u"223:15:9"_s }),
		"document replaced in an existing message invalidates scan");
	Check(!Exported(manifest), "stale pending entry prevents exported state");

	auto folder = QTemporaryDir();
	auto stale = QFile(QDir(folder.path()).filePath(u"stale.mp4"_s));
	Check(folder.isValid() && stale.open(QIODevice::WriteOnly) && stale.write("x") == 1,
		"write a synthetic stale file");
	stale.close();
	PruneUnseen(manifest, { current });
	Check(stale.exists() && manifest.entries.size() == 1 && Exported(manifest),
		"drop missing occurrence from the manifest without touching the file");

	auto retained = manifest.entries[current];
	retained.peer = u"223"_s;
	retained.name = u"retained.mp4"_s;
	retained.retained = true;
	manifest.entries[migrated] = retained;
	Check(SameOccurrences(manifest, { current, migrated })
		&& !MissingRetainedOccurrences(manifest, { current, migrated }),
		"include retained media from a migrated chat in final coverage");
	manifest.unavailable += MissingRetainedOccurrences(manifest, { current });
	PruneUnseen(manifest, { current });
	Check(manifest.entries.contains(migrated) && manifest.unavailable == 1
		&& !Exported(manifest),
		"losing retained history on restart blocks deletion without pruning its receipt");
	manifest.entries.remove(current);
	manifest.unavailable = MissingRetainedOccurrences(manifest, { migrated });
	Check(SameOccurrences(manifest, { migrated }) && Exported(manifest),
		"retained video alone completes a scan when server history contains no videos");
}

void TestDisplayedVideoCoverage() {
	namespace Files = Export::VideoFiles;
	auto manifest = Files::Manifest();
	const auto serverVideo = u"222:15:7"_s;
	const auto replacement = u"222:15:8"_s;
	const auto migrated = u"223:15:8"_s;
	const auto hash = QString(64, 'a');
	manifest.entries[serverVideo] = {
		.peer = u"222"_s, .message = u"15"_s, .document = u"7"_s,
		.name = u"complete.mp4"_s, .size = 12, .status = u"complete"_s, .sha256 = hash,
	};
	auto verdict = Verdict{
		.status = VerdictStatus::Verified,
		.videos = { { serverVideo, hash } },
	};
	const auto shown = DisplayedVideos{ { serverVideo, 12 } };

	Check(DisplayedVideosCovered(shown, manifest, verdict),
		"a visible video can be covered by its server-history receipt");
	Check(DisplayedVideosCovered({}, manifest, verdict),
		"a verified server occurrence does not have to remain visible");
	Check(!DisplayedVideosCovered({ { serverVideo, 12 }, { replacement, 20 } }, manifest, verdict),
		"an unverified video in an updated preview blocks cleanup");
	Check(!DisplayedVideosCovered({ { replacement, 12 } }, manifest, verdict),
		"an anchored replacement in the same message cannot reuse the original receipt");
	Check(!DisplayedVideosCovered({ { serverVideo, 13 } }, manifest, verdict),
		"the same document ID with a different size blocks cleanup");

	auto local = manifest.entries[serverVideo];
	local.document = u"8"_s;
	local.retained = true;
	manifest.entries[replacement] = local;
	verdict.videos[replacement] = hash;
	Check(DisplayedVideosCovered({ { replacement, 12 } }, manifest, verdict),
		"a locally kept replacement can be covered even without a server occurrence");
	Check(!DisplayedVideosCovered({ { migrated, 12 } }, manifest, verdict),
		"the same video and message ID in a migrated source need their own receipt");
	verdict.videos[serverVideo] = QString(64, 'b');
	Check(!DisplayedVideosCovered(shown, manifest, verdict),
		"a displayed attachment needs the verdict's matching hash");
	verdict.videos.remove(serverVideo);
	Check(!DisplayedVideosCovered(shown, manifest, verdict),
		"a displayed attachment without a verdict entry cannot be removed");
	verdict.status = VerdictStatus::Pending;
	Check(!DisplayedVideosCovered({}, manifest, verdict),
		"even empty display coverage requires a verified verdict");
}

void TestDisplayedRichBlocks() {
	enum class Kind { Unsupported, Text, Video, File, Album, List };
	struct Media {
		Kind kind = Kind::Text;
		int id = 0;
	};
	struct Block;
	struct ListItem {
		QList<Block> blocks;
	};
	struct Block {
		Kind kind = Kind::Text;
		int id = 0;
		QList<Media> mediaItems;
		QList<Block> blocks;
		QList<ListItem> listItems;
	};
	const auto blocks = QList<Block>{
		{ .kind = Kind::Video, .id = 1 },
		{ .kind = Kind::Album, .mediaItems = { { Kind::Video, 2 }, { Kind::Text, 3 } } },
		{ .kind = Kind::List, .listItems = { { { { .kind = Kind::Video, .id = 4 } } } } },
		{ .blocks = { { .kind = Kind::Video }, { .kind = Kind::File, .id = 5 } } },
		{ .kind = Kind::Unsupported },
	};
	auto videos = QList<int>();
	auto files = QList<int>();
	auto unidentified = 0;
	Export::WalkDisplayedRichBlocks(blocks, [&](const auto &attachment, bool expectedVideo) {
		if (expectedVideo && attachment.id) {
			videos.push_back(attachment.id);
		} else if (expectedVideo) {
			++unidentified;
		} else if (attachment.kind == Kind::File) {
			files.push_back(attachment.id);
		}
	}, [&] { ++unidentified; });
	Check(videos == QList<int>({ 1, 2, 4 }) && files == QList<int>({ 5 }),
		"walk visible videos and files through galleries, lists and nested blocks");
	Check(unidentified == 2, "unidentified video and unsupported blocks fail closed");
}

void TestLookup() {
	Check(!PeerLookupExhausted(false, true, true), "offline lookup is never exhausted");
	Check(!PeerLookupExhausted(true, false, true), "another peer's search does not settle this lookup");
	Check(!PeerLookupExhausted(true, true, false), "dialog search must finish after direct miss");
	Check(PeerLookupExhausted(true, true, true), "only definitive online absence is exhausted");
}

void TestRequests() {
	auto temp = QTemporaryDir();
	const auto account = u"111"_s;
	const auto peer = u"222"_s;
	const auto otherAccount = u"333"_s;
	const auto title = u"Example"_s;
	const auto store = Store(temp.path(), account);
	const auto other = Store(temp.path(), otherAccount);
	Check(temp.isValid() && store.prepare() && other.prepare(), "prepare request stores");
	const auto payload = QJsonObject{
		{ u"schema"_s, 1 }, { u"account"_s, account }, { u"peer"_s, peer },
	};
	Check(ParseRequest(payload).has_value(), "the request schema needs only an account and peer");
	const auto submit = [&](const QString &uuid, const QJsonObject &json) {
		const auto file = temp.filePath(u"requests/"_s + uuid + u".json"_s);
		WriteJson(file, json);
		return file;
	};
	const auto first = submit(u"ffffffff-ffff-4fff-8fff-ffffffffffff"_s, payload);
	const auto malformed = temp.filePath(u"requests/00000000-0000-4000-8000-000000000007.json"_s);
	{
		auto file = QFile(malformed);
		Check(file.open(QIODevice::WriteOnly) && file.write("{") == 1, "write malformed JSON");
	}
	const auto mode = submit(u"00000000-0000-4000-8000-000000000002"_s,
		QJsonObject{ { u"schema"_s, 1 }, { u"account"_s, account }, { u"peer"_s, peer },
			{ u"deleteChat"_s, false } });
	const auto sequenced = submit(u"10-00000000-0000-4000-8000-000000000003"_s, payload);
	const auto badPeer = submit(u"00000000-0000-4000-8000-000000000004"_s,
		QJsonObject{ { u"schema"_s, 1 }, { u"account"_s, account }, { u"peer"_s, u"0222"_s } });
	const auto signedOut = submit(u"00000000-0000-4000-8000-000000000005"_s,
		QJsonObject{ { u"schema"_s, 1 }, { u"account"_s, u"999"_s }, { u"peer"_s, peer } });
	const auto oldSequencePath = temp.filePath(u"gugram/111/request-sequences"_s);
	WriteJson(oldSequencePath, {});
	Check(store.prepare(), "an obsolete sequence path cannot block the account store");

	Check(other.requests().isEmpty() && QFileInfo::exists(first),
		"another account cannot consume a request for a signed-in account");
	for (const auto &file : { mode, sequenced, badPeer, malformed }) {
		Check(!QFileInfo::exists(file) && QFileInfo::exists(file + u".rejected"_s),
			"invalid request is renamed instead of accepted");
	}
	Check(QFileInfo::exists(signedOut) && !QFileInfo::exists(signedOut + u".rejected"_s),
		"requests for signed-out accounts stay in the queue");
	const auto returning = Store(temp.path(), u"999"_s);
	Check(returning.prepare() && returning.requests().size() == 1
		&& returning.requests().front().file == signedOut,
		"the request is visible when the target account returns");
	const auto requests = store.requests();
	Check(requests.size() == 1 && requests.front().file == first, "the target account sees the request");
	const auto why = u"agent/"_s + QFileInfo(first).fileName();
	const auto accepted = store.acceptRequest(requests.front().target, title, why);
	Check(accepted.handled && accepted.job && QFileInfo::exists(first)
		&& store.jobs().value(peer).run() == accepted.job->run(),
		"the job is durable before removing its request");
	const auto reopened = Store(temp.path(), account);
	const auto duplicate = reopened.acceptRequest(requests.front().target, title, why);
	Check(duplicate.handled && !duplicate.job && reopened.acknowledge(first, false)
		&& !QFileInfo::exists(first), "recovery after lost acknowledgement does not start a second run");
	const auto late = submit(u"00000000-0000-4000-8000-000000000001"_s, payload);
	const auto next = reopened.requests();
	Check(next.size() == 1 && next.front().file == late, "a lower filename still starts a fresh run");
	const auto restarted = reopened.acceptRequest(next.front().target, title,
		u"agent/"_s + QFileInfo(late).fileName()).job;
	Check(restarted && restarted->origin == u"agent"_s && restarted->state == State::Exporting
		&& restarted->acceptedAt > accepted.job->acceptedAt
		&& restarted->folder == accepted.job->folder && reopened.acknowledge(late, false),
		"no sequence state can suppress a fresh request or retain the previous run");
	const auto unreadable = submit(u"00000000-0000-4000-8000-000000000006"_s, payload);
	Check(QFile::setPermissions(unreadable, {}), "make a valid request temporarily unreadable");
	if (auto readProbe = QFile(unreadable); !readProbe.open(QIODevice::ReadOnly)) {
		Check(reopened.requests().isEmpty()
			&& QFileInfo::exists(unreadable) && !QFileInfo::exists(unreadable + u".rejected"_s),
			"an unreadable request stays in the queue");
	}
	Check(QFile::setPermissions(unreadable, QFileDevice::ReadOwner | QFileDevice::WriteOwner)
		&& reopened.requests().size() == 1 && reopened.requests().front().file == unreadable,
		"a previously unreadable request can be read after permissions recover");
}

void TestPendingOutcomeWrites() {
	for (const auto attention : { false, true }) {
		auto root = QTemporaryDir();
		auto armed = Example();
		armed.state = State::Deleting;
		armed.deleteMaxId = 42;
		armed.confirm = u"leave-nonce"_s;
		const auto store = Store(root.path(), armed.target.account);
		Check(root.isValid() && store.prepare(), "prepare the outcome store");
		const auto file = root.filePath(u"jobs/"_s + armed.name() + u".json"_s);
		WriteJson(file, Serialize(armed));
		auto terminal = armed;
		terminal.state = State::Attention;
		terminal.detail = u"Test write recovery"_s;
		terminal.deleteMaxId.reset();
		terminal.confirm.clear();
		const auto save = [&] {
			return attention ? store.update(terminal)
				: store.confirmGroupDeletion(armed, *armed.deleteMaxId, GroupDeletion::Left);
		};
		const auto parked = file + u".parked"_s;
		Check(QFile::rename(file, parked) && QDir().mkdir(file), "block the outcome file");
		auto backoff = RetryBackoff();
		for (auto now = qint64(0); now < 40'000; now += 10'000) {
			Check(backoff.ready(now) && !save(), "a blocked known outcome remains unwritten");
			backoff.failed(now, 10'000);
			Check(!backoff.ready(now + 9'999), "outcome retries are delayed even after three failures");
		}
		Check(QDir().rmdir(file) && QFile::rename(parked, file) && backoff.ready(40'000) && save(),
			"the same outcome can be written when the filesystem recovers");
		const auto saved = store.jobs().value(armed.target.peer);
		Check(saved.run() == armed.run() && !saved.deleteMaxId && !store.armDeletion(armed, 42),
			"the saved outcome invalidates the previously armed request");
		Check(attention ? (saved.state == State::Attention && saved.detail == terminal.detail)
			: (saved.state == State::Deleting && saved.groupDeletion == GroupDeletion::Left),
			"leave remains a distinct confirmed step and attention remains terminal");
		const auto next = store.acceptRequest(armed.target, u"Example"_s, u"new-request"_s);
		Check(next.handled && next.job && next.job->state == State::Exporting
			&& next.job->acceptedAt > armed.acceptedAt,
			"a new command can replace a run after its outcome is saved");
	}
}

void TestSchedulerWithBlockedRequests() {
	auto root = QTemporaryDir();
	const auto account = u"111"_s;
	const auto donePeer = u"222"_s;
	const auto activePeer = u"333"_s;
	const auto readyPeer = u"444"_s;
	const auto title = u"Example"_s;
	const auto store = Store(root.path(), account);
	Check(root.isValid() && store.prepare(), "prepare scheduler store");
	auto done = Example();
	done.state = State::Done;
	const auto doneFile = root.filePath(u"jobs/111_222.json"_s);
	WriteJson(doneFile, Serialize(done));
	Check(store.acceptRequest({ account, activePeer }, title, u"active"_s).job.has_value(),
		"persist a job that must resume independently of request intake");

	const auto submit = [&](int id, const QString &peer) {
		const auto name = QString::number(id).rightJustified(12, '0');
		WriteJson(root.filePath(u"requests/00000000-0000-4000-8000-"_s + name + u".json"_s), {
			{ u"schema"_s, 1 }, { u"account"_s, account }, { u"peer"_s, peer },
		});
	};
	for (auto id = 1; id <= 8; ++id) {
		submit(id, donePeer);
	}
	submit(9, readyPeer);

	const auto reopened = Store(root.path(), account);
	auto scheduler = JobScheduler();
	auto activePasses = 0;
	auto requestAttempts = 0;
	const auto run = [&](bool jobUsesSlot) {
		const auto jobs = reopened.jobs();
		const auto requests = reopened.requests();
		scheduler.runPass(jobs, [] { return false; }, [&](const Job &job) {
			if (job.target.peer != activePeer) {
				return false;
			}
			++activePasses;
			return jobUsesSlot;
		}, [&] {
			for (const auto &request : requests) {
				if (WaitingForArchive(jobs, request.target.peer)) {
					continue;
				}
				++requestAttempts;
				const auto token = u"agent/"_s + QFileInfo(request.file).fileName();
				const auto accepted = reopened.acceptRequest(request.target, title, token);
				Check(accepted.handled && reopened.acknowledge(request.file, false),
					"an eligible request consumes the free slot");
				return true;
			}
			return false;
		});
	};
	for (auto pass = 0; pass != 20; ++pass) {
		run(pass % 2 == 0);
	}
	Check(activePasses == 19, "only the accepted request takes a slot from the resumed job");
	Check(requestAttempts == 1 && reopened.requests().size() == 8
		&& reopened.jobs().contains(readyPeer)
		&& reopened.jobs().value(donePeer).state == State::Done,
		"blocked requests stay queued without taking the slot from another chat");

	Check(QFile::remove(doneFile), "simulate the ingest service archiving the completed job");
	run(false);
	Check(requestAttempts == 2 && reopened.requests().size() == 7
		&& reopened.jobs().value(donePeer).state == State::Exporting,
		"a deferred request becomes eligible after archival");

	auto nextPeers = QVector<QString>();
	const auto jobs = reopened.jobs();
	for (auto pass = 0; pass != jobs.size(); ++pass) {
		scheduler.runPass(jobs, [] { return false; }, [&](const Job &job) {
			nextPeers.push_back(job.target.peer);
			return true;
		}, [] { return false; });
	}
	Check(QSet<QString>(nextPeers.cbegin(), nextPeers.cend()).size() == jobs.size(),
		"jobs competing for the single file slot each get a turn");
}

void TestCommandIntakeFairness() {
	auto scheduler = CommandScheduler();
	auto consumed = QString();
	const auto take = [&](QChar source) { consumed += source; return true; };
	for (auto pass = 0; pass != 7; ++pass) {
		Check(scheduler.runPass([&] { return take(u'D'); }, [&] { return take(u'S'); },
			[&] { return take(u'R'); }), "one busy source claims the pass");
	}
	Check(consumed == u"DSRDSRD"_s, "retrying drafts cannot starve Saved Messages or CLI requests");
	const auto unavailable = [] { return false; };
	Check(scheduler.runPass([&] { return take(u'D'); }, unavailable,
		[&] { return take(u'R'); }) && consumed == u"DSRDSRDR"_s,
		"an unavailable source yields to the next ready source");
	Check(!scheduler.runPass(unavailable, unavailable, unavailable), "idle sources do not claim a pass");
}

void TestRequestIntakeGrace() {
	auto root = QTemporaryDir();
	const auto job = Example();
	const auto store = Store(root.path(), job.target.account);
	Check(root.isValid() && store.prepare(), "prepare the request queue");
	const auto request = root.filePath(u"requests/00000000-0000-4000-8000-000000000001.json"_s);
	WriteJson(request, {
		{ u"schema"_s, 1 }, { u"account"_s, job.target.account }, { u"peer"_s, job.target.peer },
	});
	const auto ready = [&] { return !store.requests().isEmpty(); };
	auto grace = RequestIntakeGrace();
	Check(!grace.blocks(false, 5'000), "no request does not use the grace period");
	Check(grace.blocks(ready(), 10'000) && grace.blocks(ready(), 69'999),
		"a ready request gets up to 60 seconds to supersede deletion");
	Check(!grace.blocks(false, 69'999) && !grace.blocks(ready(), 70'000)
		&& !grace.blocks(ready(), 80'000) && ready(),
		"request backoff cannot renew the deadline, and expiry leaves the request queued");
	auto next = RequestIntakeGrace();
	Check(next.blocks(true, 80'000), "a different run has an independent grace period");
}

void TestSchedulerWithFailedStateWrites() {
	auto scheduler = JobScheduler();
	auto jobs = QMap<QString, Job>();
	auto retries = QMap<QString, RetryBackoff>();
	auto writes = QMap<QString, int>();
	for (auto i = 1; i <= 6; ++i) {
		auto job = Example();
		job.target.peer = QString::number(200 + i);
		jobs.insert(job.target.peer, job);
		retries.insert(job.target.peer, RetryBackoff());
	}
	auto intake = 0;
	auto lastIntake = -1;
	auto maxGap = 0;
	for (auto pass = 0; pass < 60; ++pass) {
		const auto now = qint64(pass) * 2'000;
		scheduler.runPass(jobs, [] { return false; }, [&](const Job &job) {
			auto &retry = retries[job.target.peer];
			if (!retry.ready(now)) {
				return false;
			}
			// The write failed. Keep the outcome pending and retry indefinitely.
			++writes[job.target.peer];
			retry.failed(now, 10'000);
			return true;
		}, [&] {
			maxGap = std::max(maxGap, pass - lastIntake);
			lastIntake = pass;
			++intake;
			return true;
		});
	}
	Check(intake == 30 && maxGap <= 2,
		"six permanently failing state writes cannot starve command intake");
	Check(writes.size() == 6 && std::all_of(writes.cbegin(), writes.cend(),
		[](int count) { return count == 5; }),
		"every failing write keeps getting turns without a retry limit");
}

void TestCommandLookupRetryCycles() {
	for (const auto delay : { 15'000LL, 60'000LL }) {
		auto lookup = RetryCycle();
		auto job = JobWaits();
		job.observe(WaitReason::PeerLookup, true, 0);
		auto now = 0LL;
		for (auto failure = 1; failure <= 6; ++failure) {
			Check(lookup.ready(now, RetryMode::Repeating), "command lookups resume after each delay");
			Check(lookup.ready(now, RetryMode::SingleBurst) == (failure <= 3),
				"a job alone cannot drive another lookup burst");
			const auto pause = failure % 3 == 0;
			Check(lookup.failed(now, delay) == pause, "every third transient failure ends a burst");
			const auto next = now + (pause ? 600'000LL : delay);
			Check(!lookup.ready(next - 1), "neither backoff nor cycle pause can be skipped");
			now = next;
		}
		Check(lookup.ready(now) && lookup.hasFailedBurst(),
			"pending commands can recover without clearing the first burst's failure");
		const auto timeout = job.expired(now);
		Check(timeout && timeout->reason == WaitReason::PeerLookup,
			"new discovery cycles do not renew an existing job's lookup deadline");
	}
	auto dialogs = RetryCycle();
	dialogs.failed(0, 15'000);
	dialogs.failed(15'000, 15'000);
	dialogs.failed(30'000, 15'000);
	Check(!dialogs.ready(629'999, RetryMode::Repeating), "the failed dialog page must pause");
	Check(dialogs.ready(630'000, RetryMode::Repeating)
		&& !dialogs.ready(630'000, RetryMode::SingleBurst),
		"a pending command can resume a failed dialog page after backoff");
	dialogs = {};
	Check(!dialogs.hasFailedBurst() && dialogs.ready(630'000, RetryMode::SingleBurst),
		"a successful dialog response gives the next page a fresh budget");
	auto flooded = RetryCycle();
	flooded.failed(0, 15'000);
	flooded.failed(15'000, 15'000);
	flooded.failed(30'000, 900'000);
	Check(!flooded.ready(929'999) && flooded.ready(930'000),
		"the cycle pause must honor a longer Telegram flood wait");
}

void TestLegacyRecords() {
	auto temp = QTemporaryDir();
	const auto store = Store(temp.path(), u"111"_s);
	const auto peer = u"222"_s;
	const auto title = u"Example"_s;
	Check(temp.isValid() && store.prepare(), "prepare older record test");
	const auto job = store.acceptDraft(peer, title, 100).job;
	Check(job.has_value(), "create a draft and its command receipt");
	const auto receipts = QDir(temp.filePath(u"gugram/111/receipts"_s));
	const auto names = receipts.entryList({ u"*.json"_s }, QDir::Files);
	Check(names.size() == 1, "one draft receipt");
	auto record = Serialize(*job);
	record.insert(u"deleteChat"_s, true);
	WriteJson(receipts.filePath(names.front()), record);
	record.insert(u"origin"_s, u"agent"_s);
	record.insert(u"state"_s, u"exported"_s);
	record.insert(u"deleteChat"_s, false);
	WriteJson(temp.filePath(u"jobs/111_222.json"_s), record);
	Check(store.jobs().isEmpty(), "a legacy non-deleting job must not resume as a deletion job");
	const auto fresh = store.acceptDraft(peer, title, 100).job;
	Check(fresh && fresh->acceptedAt > job->acceptedAt && store.jobs().value(peer).run() == fresh->run(),
		"an unreadable receipt cannot suppress acceptance of the same draft");
	Check(store.acceptDraft(peer, title, 100).handled
		&& !store.acceptDraft(peer, title, 100).job, "a current receipt still prevents replay");
}

void TestDraftQueueDuringDeletion() {
	auto temp = QTemporaryDir();
	const auto account = u"111"_s;
	const auto peer = u"222"_s;
	const auto title = u"Example"_s;
	const auto store = Store(temp.path(), account);
	Check(temp.isValid() && store.queueDraft(peer, { u"$r2"_s, 100 }) && store.prepare(),
		"observe the draft even before the regular store is prepared");
	auto job = store.acceptDraft(peer, title, 100).job.value();
	Check(store.pendingDrafts().isEmpty(), "acknowledge an accepted observation");
	for (const auto phase : { State::Exported, State::Rescanning, State::Deleting }) {
		job.state = phase;
		Check(store.update(job), "advance to deletion");
	}
	Check(store.requestDeletionConfirmation(job, u"nonce"_s), "publish a nonce");
	job = store.jobs().value(peer);
	Check(store.armDeletion(job, 42), "arm the old deletion");
	Check(store.queueDraft(peer, { u"$r2"_s, 101 }) && store.queueDraft(peer, { u"$r2"_s, 101 })
		&& store.queueDraft(peer, { u"$r2"_s, 102 }) && !store.queueDraft(peer, { u"$r2"_s, 0 }),
		"durably stage unique valid observations while deletion is armed");
	const auto reopened = Store(temp.path(), account);
	Check(reopened.pendingDrafts() == QVector<std::pair<QString, int>>{ { peer, 101 }, { peer, 102 } }
		&& reopened.jobs().value(peer).deleteMaxId == 42
		&& reopened.jobs().value(peer).run() == job.run(),
		"restart restores observations without replacing the armed job");
	auto done = reopened.jobs().value(peer);
	done.state = State::Done;
	Check(reopened.update(done) && !reopened.acceptDraft(peer, title, 101).handled
		&& reopened.pendingDrafts().size() == 2,
		"keep the drafts while the completed run waits for archival");
	Check(QFile::remove(temp.filePath(u"jobs/111_222.json"_s)), "archive the completed test job");
	const auto next = reopened.acceptDraft(peer, title, 101);
	Check(next.handled && next.job && next.job->acceptedAt > job.acceptedAt
		&& !next.job->deleteMaxId && reopened.pendingDrafts().size() == 1,
		"accept the observed draft after reconciliation and archival");
	Check(reopened.queueDraft(peer, { u"$r2"_s, 101 }), "stage a repeated observation");
	const auto duplicate = reopened.acceptDraft(peer, title, 101);
	Check(duplicate.handled && !duplicate.job && reopened.pendingDrafts().size() == 1,
		"acknowledge a replay without losing the other queued date");
}

void TestDelayedStateAfterFailedCommandReceipt() {
	auto root = QTemporaryDir();
	const auto account = u"111"_s;
	const auto peer = u"222"_s;
	const auto title = u"Example"_s;
	const auto store = Store(root.path(), account);
	Check(root.isValid() && store.prepare(), "prepare the synthetic intake store");
	auto old = store.acceptDraft(peer, title, 100).job.value();
	for (const auto phase : { State::Exported, State::Rescanning, State::Deleting }) {
		old.state = phase;
		Check(store.update(old), "advance the old run to deletion");
	}
	Check(store.requestDeletionConfirmation(old, u"old-nonce"_s), "publish the old nonce");
	old = store.jobs().value(peer);
	constexpr auto maxId = 42;
	Check(store.armDeletion(old, maxId) && store.deletionStillArmed(old, maxId),
		"the old run can send while its final authorization still matches");
	Check(!store.deletionStillArmed(old, maxId + 1), "a changed boundary refuses submission");
	auto stale = old;
	stale.confirm = u"different-nonce"_s;
	Check(!store.deletionStillArmed(stale, maxId), "a different nonce refuses submission");
	stale = old;
	stale.state = State::Exported;
	Check(!store.deletionStillArmed(stale, maxId), "a non-deleting snapshot refuses submission");
	const auto otherJournal = root.filePath(u"gugram/111/pending/333.json"_s);
	Check(QDir().mkdir(otherJournal) && !store.deletionStillArmed(old, maxId)
		&& QDir().rmdir(otherJournal), "an unfinished command journal blocks account deletion");

	// GetState has already been sent for the old run. Fail only receipt publication.
	const auto token = u"agent/synthetic-request"_s;
	const auto receipt = root.filePath(u"gugram/111/receipts/"_s + QString::fromLatin1(
		QCryptographicHash::hash(token.toUtf8(), QCryptographicHash::Sha256).toHex()) + u".json"_s);
	Check(QDir().mkdir(receipt), "make the new command's receipt path unwritable");
	const auto accepted = store.acceptRequest(old.target, title, token);
	Check(!accepted.handled && !accepted.job, "a failed receipt cannot attach the new run in memory");
	const auto pending = root.filePath(u"gugram/111/pending/222.json"_s);
	Check(QFileInfo::exists(pending), "command intake remains unfinished");
	QFile file(root.filePath(u"jobs/111_222.json"_s));
	Check(file.open(QIODevice::ReadOnly), "read the current job from disk before recovery");
	const auto replacement = ParseJob(QJsonDocument::fromJson(file.readAll()).object());
	file.close();
	Check(replacement && replacement->acceptedAt > old.acceptedAt
		&& replacement->state == State::Exporting && !replacement->deleteMaxId,
		"the replacement was written even though its receipt failed");

	auto deletionRequests = 0;
	const auto onDelayedState = [&] {
		if (store.deletionStillArmed(old, maxId)) {
			++deletionRequests;
		}
	};
	onDelayedState();
	Check(!deletionRequests, "the delayed GetState callback cannot send the old deletion");
	Check(QDir().rmdir(receipt), "restore the receipt path");
	store.recoverCommands();
	Check(!QFileInfo::exists(pending) && store.jobs().value(peer).run() == replacement->run(),
		"command recovery completes the replacement without restoring the old job");
	onDelayedState();
	Check(!deletionRequests, "the old run stays blocked after the journal is recovered");
}

void TestDeletionRecoveryBudget() {
	auto first = DeletionRecovery();
	auto second = DeletionRecovery();
	first.start(1000);
	first.sent(1000);
	Check(!first.probeExpired(60'999) && first.probeExpired(61'000), "probe has a 60-second deadline");
	first.retry(61'000);
	Check(!first.ready(75'999) && first.ready(76'000) && second.ready(61'000),
		"only the interrupted chat waits for its next probe");
	first.sent(76'000);
	first.retry(77'000, 30'000);
	Check(!first.ready(106'999) && first.ready(107'000), "honour a flood wait before the next probe");
	first.sent(107'000);
	first.retry(167'000);
	Check(first.exhausted(167'000) && !first.ready(168'000), "three failures exhaust reconciliation");
	second.start(10'000);
	second.start(100'000);
	Check(!second.exhausted(309'999) && second.exhausted(310'000),
		"offline or unresolved peers do not restart the overall deadline");
}

void TestDownloadProgress() {
	auto progress = DownloadProgress();
	progress.start(1'000);
	Check(!progress.stalled(0, 120'999) && progress.stalled(0, 121'000),
		"an automated download stalls after 120 seconds without bytes");
	progress.start(122'000);
	Check(!progress.stalled(64, 240'000) && !progress.stalled(64, 359'999)
		&& progress.stalled(32, 360'000),
		"only new bytes reset the no-progress clock");
	progress.start(361'000);
	Check(!progress.stalled(0, 361'000), "a replacement starts with a fresh deadline");
}

void TestScanRequestRetry() {
	auto retry = ScanRequestRetry();
	Check(!retry.expired(60'000), "no deadline before sending");
	retry.sent(1'000);
	Check(!retry.expired(60'999) && retry.expired(61'000),
		"an unanswered scan request expires 60 seconds after sending");
	retry.received();
	Check(!retry.expired(61'000) && retry.retryAt(61'000) == 63'000,
		"a timed out attempt counts and schedules a replacement");
	retry.sent(63'000);
	retry.received();
	Check(retry.retryAt(65'000, 120'000) == 185'000,
		"an error shares the retry budget and honours Telegram flood waits");
	retry.sent(185'000);
	retry.received();
	Check(!retry.retryAt(186'000), "a third unsuccessful attempt cannot retry");
	retry.progressed();
	retry.sent(187'000);
	Check(!retry.expired(246'999) && retry.expired(247'000),
		"a new page gets its own deadline");
	retry.received();
	Check(retry.retryAt(247'000) == 249'000, "successful progress resets the retry budget");
}

void TestSavedSyncAndQuiz() {
	auto sync = SavedHistorySync();
	Check(!sync.ready(), "Saved Messages must sync after startup");
	const auto initial = sync.revision();
	Check(sync.finish(initial) && sync.ready(), "first known Saved Messages snapshot");
	const auto query = sync.revision();
	sync.invalidate();
	Check(!sync.ready() && !sync.finish(query), "a Saved edit or unknown gap makes an in-flight snapshot stale");
	Check(sync.finish(sync.revision()) && sync.ready(), "a fresh query restores readiness");

	Check(!QuizSolutionComplete(true, true, true, true)
		&& !QuizSolutionComplete(false, false, false, false),
		"partial results or undisclosed answers never prove that media is absent");
	Check(QuizSolutionComplete(false, true, false, false)
		&& QuizSolutionComplete(false, false, true, false)
		&& QuizSolutionComplete(false, false, false, true),
		"full, disclosed results support checking the optional attachment");
}

void TestIndependentWaits() {
	auto blocked = JobWaits();
	auto independent = JobWaits();
	blocked.observe(WaitReason::DraftSync, true, 10'000);
	blocked.observe(WaitReason::ChannelSync, true, 20'000);
	independent.observe(WaitReason::DownloadSlot, true, 40'000);
	blocked.observe(WaitReason::DraftSync, true, 609'999);
	Check(!blocked.expired(609'999), "polling must not renew a job deadline");
	const auto timeout = blocked.expired(610'000);
	Check(timeout && timeout->state == State::Attention
		&& timeout->reason == WaitReason::DraftSync && !WaitDetail(timeout->reason).isEmpty(),
		"the scheduler's expired wait selects attention with the matching reason");
	Check(!independent.expired(610'000), "one affected job cannot exhaust another job's budget");
	blocked.clear(WaitReason::DraftSync);
	const auto channel = blocked.expired(620'000);
	Check(channel && channel->reason == WaitReason::ChannelSync,
		"finishing one wait does not reset another wait");
	Check(independent.expired(640'000).has_value(), "download slot wait also reaches its deadline");
	independent.observe(WaitReason::DownloadSlot, false, 640'000);
	independent.observe(WaitReason::DownloadSlot, true, 641'000);
	Check(!independent.expired(1'240'999), "actual progress starts a new wait");

	auto rpc = RetryBudget();
	Check(rpc.ready(10'000), "first attempt is available");
	rpc.failed(10'000, 500);
	Check(!rpc.ready(10'499) && rpc.ready(10'500), "backoff uses the supplied monotonic clock");
	rpc.failed(10'500, 100);
	rpc.failed(10'600, 100);
	Check(rpc.exhausted() && !rpc.ready(800'000), "three attempts exhaust only this budget");
}

void TestStore() {
	auto temporary = QTemporaryDir();
	Check(temporary.isValid(), "temporary directory");
	const auto first = Store(temporary.path(), u"111"_s);
	const auto second = Store(temporary.path(), u"333"_s);
	Check(first.prepare() && second.prepare(), "prepare account namespaces");
	const auto wanted = Example().target;
	const auto accepted = first.acceptRequest(wanted, u"Example"_s, u"request-1"_s).job;
	Check(accepted && first.jobs().size() == 1 && second.jobs().isEmpty(), "account-scoped job");
	const auto duplicate = first.acceptRequest(wanted, u"Example"_s, u"request-1"_s);
	Check(duplicate.handled && !duplicate.job && first.jobs().value(wanted.peer).run() == accepted->run(),
		"retry after lost acknowledgment does not create a new run");
	const auto next = first.acceptRequest(wanted, u"Renamed"_s, u"request-2"_s).job;
	Check(next && next->acceptedAt > accepted->acceptedAt && next->folder == accepted->folder,
		"new run and stable folder after rename");
	auto stale = *accepted;
	stale.state = State::Exported;
	Check(!first.update(stale), "old job cannot overwrite retry");
	auto exported = *next;
	exported.state = State::Exported;
	Check(first.update(exported), "persist export state");
	const auto root = QDir(temporary.path());
	const auto key = u"222:1:2"_s;
	const auto sha = QString(64, 'b');
	auto manifest = Export::VideoFiles::Manifest{
		.account = u"111"_s, .peer = u"222"_s, .scanComplete = true,
		.privateFiles = true,
		.telegramDownloadsOnly = true,
	};
	manifest.entries[key] = {
		.peer = u"222"_s, .message = u"1"_s, .document = u"2"_s,
		.name = u"synthetic.mp4"_s, .size = 1, .status = u"complete"_s, .sha256 = sha,
	};
	Check(Export::VideoFiles::Write(first.folder(exported), manifest).isEmpty(),
		"write synthetic manifest");
	const auto verdictPath = root.filePath(u"verdicts/111_222.json"_s);
	auto verdictJson = QJsonObject{
		{ u"schema"_s, 1 }, { u"account"_s, u"111"_s }, { u"peer"_s, u"222"_s },
		{ u"run"_s, exported.run() }, { u"status"_s, u"verified"_s },
		{ u"videos"_s, QJsonObject{ { key, sha } } },
	};
	WriteJson(verdictPath, verdictJson);
	auto verdict = first.verdict(exported);
	Check(verdict && Covers(*verdict, exported, first.manifest(exported)),
		"disk verdict covers the actual manifest");
	const auto authorized = first.verdictBytes(exported);
	Check(!authorized.isEmpty() && first.verdictUnchanged(exported, authorized),
		"the final guard rereads the exact verified verdict");
	{
		auto file = QFile(verdictPath);
		Check(file.open(QIODevice::Append) && file.write(" ") == 1, "replace authorized bytes");
	}
	Check(!first.verdictUnchanged(exported, authorized), "changed bytes fail closed");
	WriteJson(verdictPath, verdictJson);
	const auto exportedFolder = first.folder(exported);
	manifest.telegramDownloadsOnly = false;
	manifest.scanComplete = false;
	Check(Export::VideoFiles::Write(exportedFolder, manifest).isEmpty(), "write paused manual manifest");
	auto manifestIssue = Export::AutomationDisk::ManifestIssue::None;
	Check(!Covers(*verdict, exported, first.manifest(exported, &manifestIssue))
		&& manifestIssue == Export::AutomationDisk::ManifestIssue::NotAutomated,
		"a paused manual manifest is detected without relying on a verdict");
	{
		auto file = QFile(QDir(exportedFolder).filePath(u"video-export.json"_s));
		Check(file.open(QIODevice::ReadWrite)
			&& file.resize(Export::VideoFiles::kManifestMaxBytes + 1), "create oversize manifest");
	}
	manifestIssue = Export::AutomationDisk::ManifestIssue::None;
	Check(!Covers(*verdict, exported, first.manifest(exported, &manifestIssue))
		&& manifestIssue == Export::AutomationDisk::ManifestIssue::TooLarge,
		"oversize manifests report attention even without parsing a verdict");
	manifest.telegramDownloadsOnly = true;
	Check(Export::VideoFiles::Write(exportedFolder, manifest).isEmpty(), "write incomplete automation manifest");
	Check(!Exported(first.manifest(exported, &manifestIssue))
		&& manifestIssue == Export::AutomationDisk::ManifestIssue::Incomplete,
		"an incomplete automation manifest cannot wait indefinitely at exported");
	manifest.scanComplete = true;
	Check(Export::VideoFiles::Write(exportedFolder, manifest).isEmpty(), "restore valid manifest");
	verdictJson.insert(u"status"_s, u"pending"_s);
	WriteJson(verdictPath, verdictJson);
	verdict = first.verdict(exported);
	Check(verdict && !Covers(*verdict, exported, first.manifest(exported)),
		"rereading from disk observes a revoked verdict");
	Check(!first.verdictUnchanged(exported, authorized), "a revoked verdict cannot be reused");
	Check(QFile::remove(verdictPath) && !first.verdictUnchanged(exported, authorized),
		"a missing verdict cannot be reused");
	Check(first.startSavedObservation(0) && first.advanceSavedCursor(91) && first.advanceSavedCursor(90)
		&& first.savedCursor().id == 91 && second.savedCursor().id == 0,
		"Saved cursor is persistent, monotonic, and account local");
	Check(!first.armDeletion(exported, 15), "cannot arm from exported state");
	auto attempt = exported;
	attempt.state = State::Rescanning;
	Check(first.update(attempt), "persist rescan");
	attempt.state = State::Deleting;
	Check(first.update(attempt), "persist unarmed deletion");
	Check(!first.jobs().value(attempt.target.peer).deleteMaxId, "unarmed job must rescan on restore");
	Check(!first.armDeletion(stale, 15), "an old run cannot arm a deletion");
	Check(!first.armDeletion(attempt, 15), "cannot arm without a published nonce");
	Check(!first.requestDeletionConfirmation(stale, u"stale-nonce"_s)
		&& !first.requestDeletionConfirmation(attempt, QString()),
		"only the current deleting run can publish a nonempty nonce");
	const auto leaveNonce = u"leave-nonce"_s;
	Check(first.requestDeletionConfirmation(attempt, leaveNonce), "publish leave nonce");
	Check(!first.requestDeletionConfirmation(attempt, u"stale-write"_s)
		&& !first.armDeletion(attempt, 15), "stale snapshots cannot replace or arm a nonce");
	attempt = first.jobs().value(attempt.target.peer);
	Check(attempt.confirm == leaveNonce
		&& !first.requestDeletionConfirmation(attempt, leaveNonce), "nonce is persisted once");
	Check(first.armDeletion(attempt, 15) && first.armDeletion(attempt, 15)
		&& !first.armDeletion(attempt, 16), "persist and preserve the original ceiling");
	Check(!first.confirmGroupDeletion(attempt, 15, GroupDeletion::HistoryDeleted)
		&& !first.confirmGroupDeletion(attempt, 16, GroupDeletion::Left)
		&& !first.confirmGroupDeletion(stale, 15, GroupDeletion::Left),
		"confirmation requires the same armed run, bound and preceding phase");
	Check(first.confirmGroupDeletion(attempt, 15, GroupDeletion::Left)
		&& first.confirmGroupDeletion(attempt, 15, GroupDeletion::Left),
		"leave confirmation is idempotent");
	const auto reopened = Store(temporary.path(), u"111"_s);
	const auto left = reopened.jobs().value(attempt.target.peer);
	Check(left.groupDeletion == GroupDeletion::Left && !left.deleteMaxId,
		"restart keeps leave separate from a pending history request");
	const auto historyNonce = u"history-nonce"_s;
	Check(left.confirm == leaveNonce && reopened.requestDeletionConfirmation(left, historyNonce)
		&& !reopened.armDeletion(left, 15), "replace the old nonce for the next group phase");
	const auto history = reopened.jobs().value(attempt.target.peer);
	Check(!reopened.confirmGroupDeletion(left, 15, GroupDeletion::HistoryDeleted)
		&& history.confirm == historyNonce && reopened.armDeletion(history, 15)
		&& !reopened.finishDeletion(history, 16)
		&& reopened.confirmGroupDeletion(history, 15, GroupDeletion::HistoryDeleted),
		"confirm history only after arming that phase");
	Check(!reopened.confirmPartialDeletion(history, 16)
		&& reopened.confirmPartialDeletion(history, 15),
		"a partial history result must match the armed deletion bound");

	const auto restored = reopened.jobs().value(attempt.target.peer);
	Check(restored.state == State::Deleting && restored.run() == attempt.run()
		&& restored.deleteMaxId == 15 && restored.groupDeletion == GroupDeletion::HistoryDeleted
		&& restored.partialHistory,
		"restore the completed history step for the same run");
	auto unarmed = restored;
	unarmed.state = State::Exporting;
	unarmed.groupDeletion = GroupDeletion::Left;
	Check(!first.update(unarmed), "history changes cannot roll back a confirmed history deletion");
	auto attention = restored;
	attention.state = State::Attention;
	Check(!first.update(attention) && !first.finishDeletion(left, std::nullopt),
		"confirmed history deletion cannot become attention or regress to leave-only");
	const auto file = root.filePath(u"jobs/111_222.json"_s);
	const auto parked = file + u".parked"_s;
	Check(QFile::rename(file, parked) && QDir().mkdir(file), "temporarily block the job path");
	auto backoff = RetryBackoff();
	for (auto now = qint64(10'000); now < 50'000; now += 10'000) {
		Check(backoff.ready(now) && !first.finishDeletion(restored, std::nullopt),
			"retry only local finalization even after three failures");
		backoff.failed(now, 10'000);
		Check(!backoff.ready(now + 9'999), "finalization retries wait for backoff");
	}
	Check(QDir().rmdir(file) && QFile::rename(parked, file) && backoff.ready(50'000)
		&& first.finishDeletion(restored, std::nullopt), "publish done once storage recovers");
	const auto done = reopened.jobs().value(attempt.target.peer);
	Check(done.state == State::Done && done.groupDeletion == GroupDeletion::HistoryDeleted
		&& !done.deleteMaxId && done.confirm.isEmpty(), "done retains only the final history outcome");
	Check(!first.acceptRequest(wanted, u"Example"_s, u"request-3"_s).handled,
		"completed folder must be retired before replacing its job");
	const auto perms = QFileInfo(root.filePath(u"jobs/111_222.json"_s)).permissions();
	Check((perms & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther)) == 0,
		"private job file");

}

} // namespace

int main(int argc, char *argv[]) {
	auto app = QCoreApplication(argc, argv);
#ifdef Q_OS_UNIX
	if (app.arguments().contains(u"--manifest-fifo"_s)) {
		TestManifestFifo();
		return 0;
	}
#endif // Q_OS_UNIX
	TestCommands();
	TestOneShotTransportHandoff();
	TestStatusDraftDeadline();
	TestStatusDrafts();
	TestStatusDraftStore();
	TestStatusSaveDoesNotGateCommandsOrDeletion();
	TestRecordsAndCoverage();
	TestClosedMediaCannotAuthorizeDeletion();
	TestMutablePollAndAmbiguousFileBlockVerifiedVideo();
	TestDeletionConfirmation();
	TestSaved();
	TestSavedObservationStart();
	TestCommandAcceptance();
	TestDestinationConflict();
	TestCommandRecovery();
	TestCorruptCommandRecovery();
	TestRescanRestartLimit();
	TestReservedFolders();
	TestBoundedHistoryRecovery();
	TestChannelScanVersion();
	TestFullScan();
	TestDisplayedVideoCoverage();
	TestDisplayedRichBlocks();
	TestLookup();
	TestSavedSyncAndQuiz();
	TestIndependentWaits();
	TestRequests();
	TestPendingOutcomeWrites();
	TestSchedulerWithBlockedRequests();
	TestCommandIntakeFairness();
	TestRequestIntakeGrace();
	TestSchedulerWithFailedStateWrites();
	TestCommandLookupRetryCycles();
	TestLegacyRecords();
	TestDraftQueueDuringDeletion();
	TestDelayedStateAfterFailedCommandReceipt();
	TestDeletionRecoveryBudget();
	TestDownloadProgress();
	TestScanRequestRetry();
	TestStore();
}
