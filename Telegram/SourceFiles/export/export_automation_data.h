#pragma once

#include "export/export_video_files.h"

#include <QtCore/QMap>
#include <QtCore/QSet>
#include <QtCore/QVector>
#include <map>
#include <optional>
#include <utility>

namespace Export::AutomationData {

struct Config {
	QString root;
	bool operator==(const Config &) const = default;
};

enum class State {
	Exporting, Exported, Rescanning, Deleting, Done, Attention,
};

struct Target {
	QString account;
	QString peer;
};

enum class GroupDeletion { None, Left, HistoryDeleted };

struct DraftVersion {
	QString text;
	int date = 0;
	QByteArray fieldsHash;
	bool operator==(const DraftVersion &) const = default;
};

struct DraftContent {
	QString text;
	QByteArray entities;
	QByteArray reply;
	QByteArray media;
	bool noWebpage = false;
	bool invertMedia = false;
	std::optional<qint64> effect;
	QByteArray suggestedPost;
	QByteArray richMessage;
	bool operator==(const DraftContent &) const = default;
};

struct DraftSnapshot {
	DraftContent content;
	int date = 0;
	[[nodiscard]] bool empty() const;
	[[nodiscard]] DraftVersion version() const;
};

[[nodiscard]] std::optional<DraftVersion> ParseDraftVersion(const QJsonObject &json);
[[nodiscard]] QJsonObject SerializeDraftVersion(const DraftVersion &draft);

struct Job {
	Target target;
	QString folder;
	QString origin;
	qint64 acceptedAt = 0;
	qint64 updatedAt = 0;
	State state = State::Exporting;
	QString detail;
	std::optional<int> deleteMaxId;
	GroupDeletion groupDeletion = GroupDeletion::None;
	QString confirm;
	bool partialHistory = false;
	int rescanRestarts = 0;
	std::optional<DraftVersion> acceptedDraft;
	bool statusClosed = false;

	[[nodiscard]] QString name() const;
	[[nodiscard]] QString run() const;
};

struct StatusDraftReadContext {
	qint64 now = 0;
	qint64 suspended = 0;
	quint64 pauseGeneration = 0;
	quint64 connectionGeneration = 0;
};

class StatusDraftPermission {
public:
	void start(StatusDraftReadContext context);
	void invalidate();
	void observe(int date, int floor);
	[[nodiscard]] qint64 remaining(StatusDraftReadContext context) const;

private:
	std::optional<StatusDraftReadContext> _start;
};

inline constexpr auto kStatusDraftReadLimit = qint64(5'000);
inline constexpr auto kStatusDraftSaveLimit = qint64(30'000);
inline constexpr auto kStatusDraftInterval = qint64(30'000);

struct StatusDraftRecord {
	std::optional<DraftVersion> last;
	bool stopped = false;
	bool operator==(const StatusDraftRecord &) const = default;
};

enum class StatusDraftAction { Stop, Wait, Write };

[[nodiscard]] bool ClosesStatusDrafts(State state);
[[nodiscard]] bool StatusDraftEligible(const Job &job);
[[nodiscard]] bool IsStatusDraftText(const QString &text);
[[nodiscard]] bool IsStatusDraft(const DraftSnapshot &draft);

[[nodiscard]] bool OwnsDraft(
	const Job &job,
	const StatusDraftRecord &record,
	const DraftVersion &current);
[[nodiscard]] StatusDraftAction CheckStatusDraft(
	const Job &job,
	const StatusDraftRecord &record,
	const std::optional<DraftSnapshot> &current,
	const QString &text,
	qint64 now,
	qint64 nextWrite,
	bool localInputUnsynced = false);
[[nodiscard]] std::optional<DraftVersion> ConfirmStatusDraft(
	bool saved,
	const DraftContent &sent,
	const std::optional<DraftSnapshot> &readback);
[[nodiscard]] QString StatusDraftText(
	const Job &job,
	const VideoFiles::Manifest &manifest = {},
	const QJsonObject &progress = {});
[[nodiscard]] std::optional<StatusDraftRecord> ParseStatusDraft(
	const QJsonObject &json, const Job &job);
[[nodiscard]] QJsonObject SerializeStatusDraft(
	const StatusDraftRecord &record, const Job &job);

[[nodiscard]] bool WaitingForArchive(const QMap<QString, Job> &jobs, const QString &peer);

class JobScheduler {
public:
	template <typename ProcessPriorityJob, typename ProcessJob, typename ProcessCommands>
	void runPass(
			const QMap<QString, Job> &jobs,
			ProcessPriorityJob processPriorityJob,
			ProcessJob processJob,
			ProcessCommands processCommands) {
		const auto commandsFirst = std::exchange(_commandsNext, false);
		if (commandsFirst && processCommands()) {
			return;
		}
		if (processPriorityJob()) {
			_commandsNext = true;
			return;
		}
		auto i = jobs.upperBound(_lastJob);
		for (auto remaining = jobs.size(); remaining > 0; --remaining, ++i) {
			if (i == jobs.cend()) {
				i = jobs.cbegin();
			}
			// A job that claims the file worker yields first place on the next pass.
			if (processJob(*i)) {
				_lastJob = i.key();
				_commandsNext = true;
				return;
			}
		}
		if (!commandsFirst) {
			processCommands();
		}
	}

private:
	QString _lastJob;
	bool _commandsNext = false;
};

class CommandScheduler {
public:
	template <typename Drafts, typename Saved, typename Requests>
	bool runPass(Drafts drafts, Saved saved, Requests requests) {
		for (auto offset = 0; offset != 3; ++offset) {
			const auto source = (_next + offset) % 3;
			if (source == 0 ? drafts() : source == 1 ? saved() : requests()) {
				_next = (source + 1) % 3;
				return true;
			}
		}
		return false;
	}

private:
	int _next = 0;
};

class RequestIntakeGrace {
public:
	[[nodiscard]] bool blocks(bool ready, qint64 now);

private:
	std::optional<qint64> _deadline;
};

enum class VerdictStatus { Verified, Pending, Attention };

struct Verdict {
	QString account;
	QString peer;
	QString run;
	VerdictStatus status = VerdictStatus::Pending;
	QMap<QString, QString> videos;
	QString detail;
	QString confirmation;
	double confirmedAt = 0.;
	bool operator==(const Verdict &) const = default;
};

enum class ConfirmationAction { Request, Wait, Ready, Attention };

class DeletionConfirmation {
public:
	void published(QString nonce, qint64 monotonicMs);
	[[nodiscard]] ConfirmationAction action(
		const Job &job, const Verdict *verdict, bool covered, qint64 nowMs, qint64 monotonicMs) const;
	[[nodiscard]] bool consume(
		const Job &job, const Verdict &verdict, qint64 nowMs, qint64 monotonicMs);

private:
	QString _nonce;
	qint64 _deadline = 0;
};

class ScanRequestRetry {
public:
	void sent(qint64 monotonicMs);
	[[nodiscard]] bool expired(qint64 monotonicMs) const;
	void received();
	void progressed();
	[[nodiscard]] std::optional<qint64> retryAt(qint64 monotonicMs, qint64 minimumDelayMs = 0);

private:
	std::optional<qint64> _deadline;
	int _failures = 0;
};

class DeletionRecovery {
public:
	void start(qint64 monotonicMs);
	void sent(qint64 monotonicMs);
	void retry(qint64 monotonicMs, qint64 floodDelayMs = 0);
	[[nodiscard]] bool probeExpired(qint64 monotonicMs) const;
	[[nodiscard]] bool exhausted(qint64 monotonicMs) const;
	[[nodiscard]] bool ready(qint64 monotonicMs) const;

private:
	ScanRequestRetry _probe;
	std::optional<qint64> _deadline;
	std::optional<qint64> _nextProbe = 0;

};

class DownloadProgress {
public:
	void start(qint64 monotonicMs);
	[[nodiscard]] bool stalled(qint64 bytes, qint64 monotonicMs);

private:
	qint64 _bytes = 0;
	qint64 _lastProgress = 0;

};

class ChannelScanVersion {
public:
	[[nodiscard]] bool observe(std::optional<int> pts);
	[[nodiscard]] bool matches(std::optional<int> pts) const;
	[[nodiscard]] int pts() const;

private:
	std::optional<int> _pts;
};

class SavedHistorySync {
public:
	void invalidate();
	[[nodiscard]] quint64 revision() const;
	[[nodiscard]] bool finish(quint64 revision);
	[[nodiscard]] bool ready() const;

private:
	quint64 _revision = 1;
	quint64 _synced = 0;
};

// A wait belongs to one run and one operation. Polling does not renew it.
enum class WaitReason {
	AccountSync, ChannelSync, DraftSync, SavedSync, PeerLookup, ExportStart,
	ScanSlot, ScanRequest, DownloadSlot, Document, ManualDocument, ExportFile, JobFile, CoverageFile,
	Rights, HistoryHead, AccountState, DeletionOutcome, Confirmation, DeletionFlood,
};

[[nodiscard]] QString WaitDetail(WaitReason reason);

struct WaitTimeout {
	State state;
	WaitReason reason;
};

class JobWaits {
public:
	void observe(WaitReason reason, bool blocked, qint64 now, qint64 limit = 600'000);
	void clear(WaitReason reason);
	[[nodiscard]] std::optional<WaitTimeout> expired(qint64 now) const;

private:
	std::map<WaitReason, qint64> _deadlines;
};

class RetryBudget {
public:
	[[nodiscard]] bool ready(qint64 now) const;
	[[nodiscard]] bool exhausted() const;
	void failed(qint64 now, qint64 delay);

private:
	qint64 _next = 0;
	int _failures = 0;
};

class RetryBackoff {
public:
	[[nodiscard]] bool ready(qint64 now) const;
	void failed(qint64 now, qint64 delay);

private:
	qint64 _next = 0;
};

enum class RetryMode { SingleBurst, Repeating };

// Discovery is not tied to any one job. A failed burst pauses it, then
// grants a fresh budget without renewing any job's deadline.
class RetryCycle {
public:
	[[nodiscard]] bool ready(qint64 now, RetryMode mode = RetryMode::Repeating) const;
	[[nodiscard]] bool hasFailedBurst() const;
	bool failed(qint64 now, qint64 delay);

private:
	RetryBudget _burst;
	RetryBackoff _pause;
	bool _failedBurst = false;
};

[[nodiscard]] bool QuizSolutionComplete(
	bool partial, bool hasMedia, bool hasExplanation, bool correctExposed);

[[nodiscard]] bool MutablePollAttachments(bool openAnswers, bool closed, bool answerMedia);

[[nodiscard]] bool IsOwnSavedMessage(
	quint64 self, quint64 peer, std::optional<quint64> sender, bool guest);

struct SavedMessage {
	int id = 0;
	int replyTo = 0;
	bool authoredBySelf = false;
	QString text;
	QString source;
	bool forwarded = false;
};

struct SavedCommand {
	int id = 0;
	QString peer;
	int replyTo = 0;
};

struct SavedCursor {
	int id = 0;
	QVector<SavedCommand> pending;
	std::optional<int> observationTopId;

	[[nodiscard]] bool precedes(int messageId) const;
};

[[nodiscard]] bool ValidId(const QString &id);
[[nodiscard]] std::optional<Config> ParseConfig(const QJsonObject &json);
[[nodiscard]] bool IsCommand(const QString &text);
[[nodiscard]] std::optional<Target> ParseRequest(const QJsonObject &json);
[[nodiscard]] std::optional<Job> ParseJob(const QJsonObject &json);
[[nodiscard]] std::optional<Verdict> ParseVerdict(const QJsonObject &json);
[[nodiscard]] QJsonObject Serialize(const Job &job);
[[nodiscard]] bool PeerLookupExhausted(
	bool connected, bool directAnswered, bool dialogsComplete);
[[nodiscard]] bool SameOccurrences(
	const VideoFiles::Manifest &manifest, const QSet<QString> &seen);
[[nodiscard]] int MissingRetainedOccurrences(
	const VideoFiles::Manifest &manifest, const QSet<QString> &seen);
void PruneUnseen(VideoFiles::Manifest &manifest, const QSet<QString> &seen);
[[nodiscard]] bool Exported(const VideoFiles::Manifest &manifest);
[[nodiscard]] bool ForRun(const Verdict &verdict, const Job &job);
[[nodiscard]] bool Covers(
	const Verdict &verdict,
	const Job &job,
	const VideoFiles::Manifest &manifest);
using DisplayedVideos = QMap<QString, qint64>; // Occurrence key -> size.
[[nodiscard]] bool DisplayedVideosCovered(
	const DisplayedVideos &current,
	const VideoFiles::Manifest &manifest,
	const Verdict &verdict);
[[nodiscard]] State RestartUnstableRescan(Job &job);
[[nodiscard]] bool CanTransition(State from, State to);
[[nodiscard]] SavedCursor ParseSavedCursor(const QJsonObject &json);
[[nodiscard]] QJsonObject Serialize(const SavedCursor &cursor);
[[nodiscard]] int BoundedHistoryOffset(int inclusiveMaxId);
// Only private dialogs can use a retained ID in place of a zero server head.
[[nodiscard]] std::optional<int> EmptyHistoryDeleteBound(
	bool privateDialog,
	const QVector<qint64> &retainedIds);
[[nodiscard]] QVector<SavedCommand> MatchSaved(
	QVector<SavedMessage> messages,
	int cursor);

} // namespace Export::AutomationData
