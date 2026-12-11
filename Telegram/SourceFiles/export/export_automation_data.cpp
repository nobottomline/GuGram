#include "export/export_automation_data.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QJsonArray>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

using namespace Qt::StringLiterals;

namespace Export::AutomationData {
namespace {

constexpr auto kStates = std::array{
	u"exporting", u"exported", u"rescanning", u"deleting", u"done", u"attention",
};
const auto kStatusProgress = QStringLiteral("⏳ r2: скачано %1 из %2 · в облаке %3 из %2");
const auto kStatusAttentionPrefix = QStringLiteral("⚠ r2: ");
constexpr auto kConfirmationTtl = 60000;
constexpr auto kMaxRescanRestarts = 5;

bool ValidSha(const QString &sha) {
	static const auto pattern = QRegularExpression(u"^[0-9a-f]{64}$"_s);
	return pattern.match(sha).hasMatch();
}

bool Schema(const QJsonObject &json) {
	return json.value(u"schema"_s) == QJsonValue(1);
}

std::optional<Target> ParseTarget(const QJsonObject &json) {
	const auto account = json.value(u"account"_s).toString();
	const auto peer = json.value(u"peer"_s).toString();
	if (!Schema(json) || !ValidId(account) || !ValidId(peer)) {
		return std::nullopt;
	}
	return Target{ account, peer };
}

bool ValidFolder(const QString &folder, const Target &target) {
	const auto parts = folder.split('/');
	return parts.size() == 3
		&& parts[0] == u"exports"_s
		&& parts[1] == u"account_"_s + target.account
		&& parts[2].size() > target.peer.size() + 1
		&& parts[2].endsWith('_' + target.peer)
		&& !parts[2].contains('\\')
		&& !parts[2].contains(QChar(0))
		&& QDir::cleanPath(folder) == folder;
}

} // namespace

std::optional<DraftVersion> ParseDraftVersion(const QJsonObject &json) {
	const auto text = json.value(u"text"_s).toString();
	const auto date = json.value(u"date"_s).toInt();
	const auto fields = json.value(u"fields"_s);
	if (text.isEmpty() || date <= 0 || (!fields.isUndefined() && !ValidSha(fields.toString()))) {
		return std::nullopt;
	}
	return DraftVersion{ text, date, QByteArray::fromHex(fields.toString().toLatin1()) };
}

QJsonObject SerializeDraftVersion(const DraftVersion &draft) {
	auto json = QJsonObject{ { u"text"_s, draft.text }, { u"date"_s, draft.date } };
	if (!draft.fieldsHash.isEmpty()) {
		json.insert(u"fields"_s, QString::fromLatin1(draft.fieldsHash.toHex()));
	}
	return json;
}

bool DraftSnapshot::empty() const {
	return content == DraftContent();
}

DraftVersion DraftSnapshot::version() const {
	auto fields = QByteArray();
	auto stream = QDataStream(&fields, QIODeviceBase::WriteOnly);
	stream.setVersion(QDataStream::Qt_6_0);
	stream << content.entities << content.reply << content.media
		<< content.noWebpage << content.invertMedia
		<< content.effect.has_value() << content.effect.value_or(0)
		<< content.suggestedPost << content.richMessage;
	return { content.text, date, QCryptographicHash::hash(fields, QCryptographicHash::Sha256) };
}

void SavedHistorySync::invalidate() {
	++_revision;
}

quint64 SavedHistorySync::revision() const {
	return _revision;
}

bool SavedHistorySync::finish(quint64 revision) {
	if (revision != _revision) {
		return false;
	}
	_synced = revision;
	return true;
}

bool SavedHistorySync::ready() const {
	return _synced == _revision;
}

QString WaitDetail(WaitReason reason) {
	switch (reason) {
	case WaitReason::AccountSync: return u"Не удалось синхронизировать историю аккаунта"_s;
	case WaitReason::ChannelSync: return u"Не удалось синхронизировать состояние канала"_s;
	case WaitReason::DraftSync: return u"Не удалось сверить облачные черновики"_s;
	case WaitReason::SavedSync: return u"Не удалось синхронизировать Избранное"_s;
	case WaitReason::PeerLookup: return u"Не удалось найти чат в этом аккаунте"_s;
	case WaitReason::ExportStart: return u"Не освободилась папка автоматического экспорта"_s;
	case WaitReason::ScanRequest: return u"Telegram слишком надолго отложил запрос истории или вложений"_s;
	case WaitReason::ScanSlot: return u"Не освободилось место в очереди сканирования"_s;
	case WaitReason::DownloadSlot: return u"Не освободилось место в очереди загрузки"_s;
	case WaitReason::Document: return u"Другая загрузка удерживает нужное видео"_s;
	case WaitReason::ManualDocument: return u"Ручная загрузка удерживает нужное видео"_s;
	case WaitReason::ExportFile: return u"Файлы экспорта не обработаны вовремя"_s;
	case WaitReason::CoverageFile: return u"Не удалось вовремя прочитать манифест и вердикт"_s;
	case WaitReason::JobFile: return u"Не удалось вовремя записать состояние задания"_s;
	case WaitReason::Rights: return u"Telegram не подтвердил права на удаление чата"_s;
	case WaitReason::HistoryHead: return u"Telegram не подтвердил последнее сообщение чата"_s;
	case WaitReason::AccountState: return u"Telegram не подтвердил состояние аккаунта"_s;
	case WaitReason::DeletionOutcome: return u"исход удаления неизвестен"_s;
	case WaitReason::DeletionFlood: return u"Telegram слишком надолго отложил удаление чата"_s;
	case WaitReason::Confirmation: return u"Сервис загрузки не подтвердил удаление вовремя"_s;
	}
	return {};
}

void JobWaits::observe(WaitReason reason, bool blocked, qint64 now, qint64 limit) {
	if (blocked) {
		_deadlines.try_emplace(reason, now + limit);
	} else {
		clear(reason);
	}
}

void JobWaits::clear(WaitReason reason) {
	_deadlines.erase(reason);
}

std::optional<WaitTimeout> JobWaits::expired(qint64 now) const {
	for (const auto &[reason, deadline] : _deadlines) {
		if (now >= deadline) {
			return WaitTimeout{ State::Attention, reason };
		}
	}
	return std::nullopt;
}

bool RetryBudget::ready(qint64 now) const {
	return !exhausted() && now >= _next;
}

bool RetryBudget::exhausted() const {
	return _failures >= 3;
}

void RetryBudget::failed(qint64 now, qint64 delay) {
	++_failures;
	_next = now + delay;
}

bool RetryBackoff::ready(qint64 now) const {
	return now >= _next;
}

void RetryBackoff::failed(qint64 now, qint64 delay) {
	_next = now + delay;
}

bool RetryCycle::ready(qint64 now, RetryMode mode) const {
	return (mode == RetryMode::Repeating || !_failedBurst)
		&& _pause.ready(now)
		&& _burst.ready(now);
}

bool RetryCycle::hasFailedBurst() const {
	return _failedBurst;
}

bool RetryCycle::failed(qint64 now, qint64 delay) {
	_burst.failed(now, delay);
	if (!_burst.exhausted()) {
		return false;
	}
	_failedBurst = true;
	_pause.failed(now, std::max(qint64(600'000), delay));
	_burst = {};
	return true;
}

bool QuizSolutionComplete(
		bool partial,
		bool hasMedia,
		bool hasExplanation,
		bool correctExposed) {
	// An absent attachment is meaningful only when the solution is visible.
	return !partial && (hasMedia || hasExplanation || correctExposed);
}

bool MutablePollAttachments(bool openAnswers, bool closed, bool answerMedia) {
	return openAnswers || (!closed && answerMedia);
}

QString Job::name() const {
	return target.account + '_' + target.peer;
}

QString Job::run() const {
	return name() + '@' + QString::number(acceptedAt);
}

bool ValidId(const QString &id) {
	const auto number = id.toULongLong();
	return number && QString::number(number) == id;
}

std::optional<Config> ParseConfig(const QJsonObject &json) {
	const auto root = json.value(u"root"_s).toString();
	const auto command = json.value(u"command"_s).toString();
	if (!Schema(json)
		|| json.value(u"enabled"_s) != QJsonValue(true)
		|| !QDir::isAbsolutePath(root)
		|| root.contains(QChar(0))
		|| QDir::cleanPath(root) == u"/"_s
		|| command.compare(u"$r2"_s, Qt::CaseInsensitive) != 0) {
		return std::nullopt;
	}
	return Config{ QDir::cleanPath(root) };
}

bool IsCommand(const QString &text) {
	return text.trimmed().compare(u"$r2"_s, Qt::CaseInsensitive) == 0;
}

void StatusDraftPermission::start(StatusDraftReadContext context) {
	_start = context;
}

void StatusDraftPermission::invalidate() {
	_start.reset();
}

void StatusDraftPermission::observe(int date, int floor) {
	if (!date || date >= floor) {
		invalidate();
	}
}

qint64 StatusDraftPermission::remaining(StatusDraftReadContext context) const {
#ifdef Q_OS_WIN
	constexpr auto kClockGranularity = 32;
#else
	constexpr auto kClockGranularity = 2;
#endif
	if (!_start || context.now < _start->now || _start->pauseGeneration != context.pauseGeneration
		|| _start->connectionGeneration != context.connectionGeneration
		|| std::abs(context.suspended - _start->suspended) > kClockGranularity) {
		return 0;
	}
	return std::max(qint64(0), kStatusDraftReadLimit - (context.now - _start->now));
}

bool ClosesStatusDrafts(State state) {
	return state == State::Rescanning || state == State::Deleting;
}

bool StatusDraftEligible(const Job &job) {
	return !job.statusClosed && !ClosesStatusDrafts(job.state) && job.state != State::Done;
}

bool IsStatusDraftText(const QString &text) {
	static const auto progress = QRegularExpression(
		u"\\A⏳ r2: скачано [0-9]+ из ([0-9]+[+]?) · в облаке [0-9]+ из \\1\\z"_s);
	return text.startsWith(kStatusAttentionPrefix) || progress.match(text).hasMatch();
}

bool IsStatusDraft(const DraftSnapshot &draft) {
	return draft.date > 0 && IsStatusDraftText(draft.content.text)
		&& draft.content == DraftContent{ .text = draft.content.text };
}

bool OwnsDraft(
		const Job &job,
		const StatusDraftRecord &record,
		const DraftVersion &current) {
	return !current.fieldsHash.isEmpty()
		&& (current == job.acceptedDraft || current == record.last);
}

StatusDraftAction CheckStatusDraft(
		const Job &job,
		const StatusDraftRecord &record,
		const std::optional<DraftSnapshot> &current,
		const QString &text,
		qint64 now,
		qint64 nextWrite,
		bool localInputUnsynced) {
	if (!StatusDraftEligible(job) || record.stopped) {
		return StatusDraftAction::Stop;
	}
	if (!current) {
		return StatusDraftAction::Wait;
	} else if (!current->empty() && !OwnsDraft(job, record, current->version())) {
		return StatusDraftAction::Stop;
	}
	return (localInputUnsynced || text.isEmpty() || text == current->content.text
		|| (record.last && text == record.last->text) || now < nextWrite)
		? StatusDraftAction::Wait : StatusDraftAction::Write;
}

std::optional<DraftVersion> ConfirmStatusDraft(
		bool saved,
		const DraftContent &sent,
		const std::optional<DraftSnapshot> &readback) {
	return (saved && readback && readback->date > 0 && readback->content == sent)
		? std::optional(readback->version()) : std::nullopt;
}

QString StatusDraftText(
		const Job &job,
		const VideoFiles::Manifest &manifest,
		const QJsonObject &progress) {
	if (!StatusDraftEligible(job)) {
		return {};
	} else if (job.state == State::Attention) {
		return kStatusAttentionPrefix + job.detail;
	}
	const auto complete = std::count_if(
		manifest.entries.cbegin(), manifest.entries.cend(),
		[](const auto &entry) { return entry.status == u"complete"_s; });
	const auto inCloud = Schema(progress)
		&& progress.value(u"account"_s).toString() == job.target.account
		&& progress.value(u"peer"_s).toString() == job.target.peer
		&& progress.value(u"run"_s).toString() == job.run()
		? std::max(0, progress.value(u"inCloud"_s).toInt()) : 0;
	const auto total = QString::number(manifest.entries.size())
		+ (manifest.scanComplete ? QString() : u"+"_s);
	return kStatusProgress
		.arg(complete).arg(total).arg(std::min<qsizetype>(inCloud, complete));
}

std::optional<StatusDraftRecord> ParseStatusDraft(
		const QJsonObject &json, const Job &job) {
	if (!Schema(json) || json.value(u"run"_s).toString() != job.run()) {
		return std::nullopt;
	}
	const auto value = json.value(u"last"_s);
	const auto last = ParseDraftVersion(value.toObject());
	const auto stopped = json.value(u"stopped"_s);
	if (!stopped.isBool()
		|| (!value.isUndefined() && (!last || !IsStatusDraftText(last->text)))) {
		return std::nullopt;
	}
	return StatusDraftRecord{ last, stopped.toBool() };
}

QJsonObject SerializeStatusDraft(const StatusDraftRecord &record, const Job &job) {
	auto json = QJsonObject{
		{ u"schema"_s, 1 }, { u"run"_s, job.run() },
		{ u"stopped"_s, record.stopped },
	};
	if (record.last) {
		json.insert(u"last"_s, SerializeDraftVersion(*record.last));
	}
	return json;
}

std::optional<Target> ParseRequest(const QJsonObject &json) {
	return (json.size() == 3) ? ParseTarget(json) : std::nullopt;
}

std::optional<Job> ParseJob(const QJsonObject &json) {
	// Do not resume records from a mode-bearing schema as deletion jobs.
	static const auto fields = QSet<QString>{
		u"schema"_s, u"account"_s, u"peer"_s, u"folder"_s, u"origin"_s,
		u"acceptedAt"_s, u"updatedAt"_s, u"state"_s, u"detail"_s,
		u"deleteMaxId"_s, u"groupDeletion"_s, u"confirm"_s,
		u"partialHistory"_s, u"rescanRestarts"_s, u"acceptedDraft"_s, u"statusClosed"_s,
	};
	for (auto i = json.constBegin(); i != json.constEnd(); ++i) {
		if (!fields.contains(i.key())) {
			return std::nullopt;
		}
	}
	const auto target = ParseTarget(json);
	const auto folder = json.value(u"folder"_s).toString();
	const auto origin = json.value(u"origin"_s).toString();
	const auto accepted = json.value(u"acceptedAt"_s).toInteger();
	const auto updated = json.value(u"updatedAt"_s).toInteger();
	const auto detail = json.value(u"detail"_s);
	const auto state = json.value(u"state"_s).toString();
	const auto maxId = json.value(u"deleteMaxId"_s);
	const auto bound = maxId.toInt(-1);
	const auto group = json.value(u"groupDeletion"_s);
	const auto phase = group.toString();
	const auto confirm = json.value(u"confirm"_s);
	const auto partial = json.value(u"partialHistory"_s);
	const auto restarts = json.value(u"rescanRestarts"_s).toInt(-1);
	const auto draft = json.value(u"acceptedDraft"_s);
	const auto acceptedDraft = ParseDraftVersion(draft.toObject());
	const auto statusClosed = json.value(u"statusClosed"_s);
	const auto i = std::find_if(kStates.begin(), kStates.end(), [&](auto value) {
		return state == QStringView(value);
	});
	if (!target || !ValidFolder(folder, *target)
		|| (origin != u"draft"_s && origin != u"saved"_s && origin != u"agent"_s)
		|| accepted <= 0 || updated < accepted
		|| !detail.isString() || i == kStates.end()
		|| (!maxId.isUndefined() && (bound < 0 || state != u"deleting"_s))
		|| (!group.isUndefined() && phase != u"left"_s && phase != u"history-deleted"_s)
		|| (!confirm.isUndefined() && (confirm.toString().isEmpty()
			|| state != u"deleting"_s))
		|| (!partial.isUndefined() && (!partial.toBool()
			|| state == u"exporting"_s))
		|| (json.contains(u"rescanRestarts"_s) && (restarts < 0
			|| restarts > kMaxRescanRestarts))
		|| (!draft.isUndefined() && (origin != u"draft"_s || !acceptedDraft
			|| !IsCommand(acceptedDraft->text)))
		|| (!statusClosed.isUndefined() && statusClosed != QJsonValue(true))) {
		return std::nullopt;
	}
	return Job{
		*target, folder, origin, accepted, updated,
		State(i - kStates.begin()), detail.toString(),
		maxId.isUndefined() ? std::nullopt : std::optional(bound),
		group.isUndefined() ? GroupDeletion::None
			: (phase == u"left"_s) ? GroupDeletion::Left : GroupDeletion::HistoryDeleted,
		confirm.toString(),
		partial.toBool(),
		std::max(restarts, 0),
		acceptedDraft,
		statusClosed.toBool(),
	};
}

QJsonObject Serialize(const Job &job) {
	auto result = QJsonObject{
		{ u"schema"_s, 1 },
		{ u"account"_s, job.target.account },
		{ u"peer"_s, job.target.peer },
		{ u"folder"_s, job.folder },
		{ u"origin"_s, job.origin },
		{ u"acceptedAt"_s, job.acceptedAt },
		{ u"updatedAt"_s, job.updatedAt },
		{ u"state"_s, QStringView(kStates[std::size_t(job.state)]).toString() },
		{ u"detail"_s, job.detail },
	};
	if (job.state == State::Deleting && job.deleteMaxId) {
		result.insert(u"deleteMaxId"_s, *job.deleteMaxId);
	}
	if (job.state == State::Deleting && !job.confirm.isEmpty()) {
		result.insert(u"confirm"_s, job.confirm);
	}
	if (job.groupDeletion != GroupDeletion::None) {
		result.insert(u"groupDeletion"_s, job.groupDeletion == GroupDeletion::Left
			? u"left"_s : u"history-deleted"_s);
	}
	if (job.partialHistory) {
		result.insert(u"partialHistory"_s, true);
	}
	if (job.rescanRestarts) {
		result.insert(u"rescanRestarts"_s, job.rescanRestarts);
	}
	if (job.acceptedDraft) {
		result.insert(u"acceptedDraft"_s, SerializeDraftVersion(*job.acceptedDraft));
	}
	if (job.statusClosed) {
		result.insert(u"statusClosed"_s, true);
	}
	return result;
}

std::optional<Verdict> ParseVerdict(const QJsonObject &json) {
	const auto account = json.value(u"account"_s).toString();
	const auto peer = json.value(u"peer"_s).toString();
	const auto run = json.value(u"run"_s).toString();
	const auto prefix = account + '_' + peer + '@';
	const auto status = json.value(u"status"_s).toString();
	if (!Schema(json) || !ValidId(account) || !ValidId(peer)
		|| !run.startsWith(prefix) || !ValidId(run.mid(prefix.size()))) {
		return std::nullopt;
	}
	auto result = Verdict{ account, peer, run };
	if (status == u"attention"_s) {
		result.status = VerdictStatus::Attention;
		result.detail = json.value(u"detail"_s).toString().simplified().left(180);
	} else if (status == u"pending"_s) {
		result.status = VerdictStatus::Pending;
	} else if (status == u"verified"_s) {
		const auto videos = json.value(u"videos"_s).toObject();
		if (videos.isEmpty()) {
			return std::nullopt;
		}
		for (auto i = videos.begin(); i != videos.end(); ++i) {
			const auto key = i.key();
			const auto ids = key.split(':');
			const auto sha = i.value().toString();
			if (ids.size() != 3 || !ValidId(ids[0]) || !ValidId(ids[1])
				|| !ValidId(ids[2]) || !ValidSha(sha)) {
				return std::nullopt;
			}
			result.videos.insert(key, sha);
		}
		result.status = VerdictStatus::Verified;
		result.confirmation = json.value(u"confirmation"_s).toString();
		result.confirmedAt = json.value(u"confirmedAt"_s).toDouble();
	} else {
		return std::nullopt;
	}
	return result;
}

bool PeerLookupExhausted(bool connected, bool directAnswered, bool dialogsComplete) {
	return connected && directAnswered && dialogsComplete;
}

bool SameOccurrences(const VideoFiles::Manifest &manifest, const QSet<QString> &seen) {
	return manifest.entries.size() == seen.size()
		&& std::all_of(manifest.entries.keyBegin(), manifest.entries.keyEnd(), [&](const auto &key) {
			return seen.contains(key);
		});
}

void PruneUnseen(VideoFiles::Manifest &manifest, const QSet<QString> &seen) {
	manifest.entries.removeIf([&](QMap<QString, VideoFiles::Entry>::iterator entry) {
		return !entry->retained && !seen.contains(entry.key());
	});
}

int MissingRetainedOccurrences(
		const VideoFiles::Manifest &manifest,
		const QSet<QString> &seen) {
	auto result = 0;
	for (auto i = manifest.entries.cbegin(); i != manifest.entries.cend(); ++i) {
		result += i->retained && !seen.contains(i.key());
	}
	return result;
}

bool Exported(const VideoFiles::Manifest &manifest) {
	return manifest.scanComplete && !manifest.unavailable
		&& std::all_of(manifest.entries.begin(), manifest.entries.end(), [](const auto &entry) {
			return entry.status == u"complete"_s && ValidSha(entry.sha256);
		});
}

bool RequestIntakeGrace::blocks(bool ready, qint64 now) {
	if (!ready) {
		return false;
	}
	if (!_deadline) {
		_deadline = now + 60'000;
	}
	return now < *_deadline;
}

bool ForRun(const Verdict &verdict, const Job &job) {
	return verdict.account == job.target.account
		&& verdict.peer == job.target.peer
		&& verdict.run == job.run();
}

bool Covers(
		const Verdict &verdict,
		const Job &job,
		const VideoFiles::Manifest &manifest) {
	return ForRun(verdict, job)
		&& verdict.status == VerdictStatus::Verified
		&& manifest.account == job.target.account
		&& manifest.peer == job.target.peer
		&& Exported(manifest)
		&& !manifest.entries.isEmpty()
		&& verdict.videos.size() == manifest.entries.size()
		&& std::all_of(manifest.entries.begin(), manifest.entries.end(), [&](const auto &entry) {
			return verdict.videos.value(VideoFiles::Key(entry)) == entry.sha256;
		});
}

bool DisplayedVideosCovered(
		const DisplayedVideos &current,
		const VideoFiles::Manifest &manifest,
		const Verdict &verdict) {
	if (verdict.status != VerdictStatus::Verified) {
		return false;
	}
	for (auto i = current.cbegin(); i != current.cend(); ++i) {
		const auto entry = manifest.entries.constFind(i.key());
		if (entry == manifest.entries.cend() || entry->size != i.value()
			|| entry->status != u"complete"_s || !ValidSha(entry->sha256)
			|| verdict.videos.value(i.key()) != entry->sha256) {
			return false;
		}
	}
	return true;
}

void DeletionConfirmation::published(QString nonce, qint64 monotonicMs) {
	_nonce = std::move(nonce);
	_deadline = monotonicMs + kConfirmationTtl;
}

ConfirmationAction DeletionConfirmation::action(
		const Job &job,
		const Verdict *verdict,
		bool covered,
		qint64 nowMs,
		qint64 monotonicMs) const {
	using Action = ConfirmationAction;
	if (job.state != State::Deleting) {
		return Action::Wait;
	} else if (verdict && verdict->status == VerdictStatus::Attention && ForRun(*verdict, job)) {
		return Action::Attention;
	} else if (_nonce.isEmpty() || job.confirm != _nonce || monotonicMs >= _deadline) {
		return Action::Request;
	} else if (!verdict || !covered || verdict->status != VerdictStatus::Verified
		|| !ForRun(*verdict, job) || verdict->confirmation != _nonce
		|| !std::isfinite(verdict->confirmedAt) || verdict->confirmedAt <= 0.) {
		return Action::Wait;
	}
	const auto age = nowMs - 1000. * verdict->confirmedAt;
	return (age >= kConfirmationTtl) ? Action::Request
		: (age < 0.) ? Action::Wait
		: Action::Ready;
}

bool DeletionConfirmation::consume(
		const Job &job,
		const Verdict &verdict,
		qint64 nowMs,
		qint64 monotonicMs) {
	if (action(job, &verdict, true, nowMs, monotonicMs) != ConfirmationAction::Ready) {
		return false;
	}
	_nonce.clear();
	return true;
}

void ScanRequestRetry::sent(qint64 monotonicMs) {
	_deadline = monotonicMs + 60'000;
}

bool ScanRequestRetry::expired(qint64 monotonicMs) const {
	return _deadline && monotonicMs >= *_deadline;
}

void ScanRequestRetry::received() {
	_deadline.reset();
}

void ScanRequestRetry::progressed() {
	_failures = 0;
}

std::optional<qint64> ScanRequestRetry::retryAt(qint64 monotonicMs, qint64 minimumDelayMs) {
	constexpr auto kMaxAttempts = 3;
	return (++_failures < kMaxAttempts)
		? std::optional(monotonicMs + std::max(minimumDelayMs, qint64(2000 * _failures)))
		: std::nullopt;
}

void DeletionRecovery::start(qint64 monotonicMs) {
	if (!_deadline) {
		_deadline = monotonicMs + 300'000;
	}
}

void DeletionRecovery::sent(qint64 monotonicMs) {
	_probe.sent(monotonicMs);
}

void DeletionRecovery::retry(qint64 monotonicMs, qint64 floodDelayMs) {
	_probe.received();
	_nextProbe = _probe.retryAt(monotonicMs, std::max(15'000LL, floodDelayMs));
}

bool DeletionRecovery::probeExpired(qint64 monotonicMs) const {
	return _probe.expired(monotonicMs);
}

bool DeletionRecovery::exhausted(qint64 monotonicMs) const {
	return !_nextProbe || (_deadline && monotonicMs >= *_deadline);
}

bool DeletionRecovery::ready(qint64 monotonicMs) const {
	return !exhausted(monotonicMs) && monotonicMs >= *_nextProbe;
}

void DownloadProgress::start(qint64 monotonicMs) {
	_bytes = 0;
	_lastProgress = monotonicMs;
}

bool DownloadProgress::stalled(qint64 bytes, qint64 monotonicMs) {
	if (bytes > _bytes) {
		_bytes = bytes;
		_lastProgress = monotonicMs;
	}
	return monotonicMs - _lastProgress >= 120'000;
}

bool ChannelScanVersion::observe(std::optional<int> pts) {
	if (!pts || *pts <= 0 || (_pts && _pts != pts)) {
		return false;
	}
	_pts = pts;
	return true;
}

bool ChannelScanVersion::matches(std::optional<int> pts) const {
	return _pts && _pts == pts;
}

int ChannelScanVersion::pts() const {
	return _pts.value_or(0);
}

State RestartUnstableRescan(Job &job) {
	if (job.rescanRestarts >= kMaxRescanRestarts) {
		return State::Attention;
	}
	++job.rescanRestarts;
	return State::Exported;
}

bool CanTransition(State from, State to) {
	if (to == State::Attention) {
		return from != State::Done && from != State::Attention;
	}
	switch (from) {
	case State::Exporting: return to == State::Exported;
	case State::Exported: return to == State::Rescanning;
	case State::Rescanning: return to == State::Exporting || to == State::Exported || to == State::Deleting;
	case State::Deleting: return to == State::Exporting || to == State::Exported || to == State::Done;
	case State::Attention:
	case State::Done: return false;
	}
	return false;
}

std::optional<int> EmptyHistoryDeleteBound(
		bool privateDialog,
		const QVector<qint64> &retainedIds) {
	if (!privateDialog) {
		return std::nullopt;
	}
	auto result = 0;
	for (const auto id : retainedIds) {
		if (id > 0 && id <= std::numeric_limits<int>::max()) {
			result = std::max(result, int(id));
		}
	}
	return result ? std::optional(result) : std::nullopt;
}

int BoundedHistoryOffset(int inclusiveMaxId) {
	return inclusiveMaxId < std::numeric_limits<int>::max() ? inclusiveMaxId + 1 : 0;
}

bool WaitingForArchive(const QMap<QString, Job> &jobs, const QString &peer) {
	const auto job = jobs.constFind(peer);
	return job != jobs.cend() && job->state == State::Done;
}

bool SavedCursor::precedes(int messageId) const {
	return observationTopId && messageId > id;
}

SavedCursor ParseSavedCursor(const QJsonObject &json) {
	if (!Schema(json)) {
		return {};
	}
	auto result = SavedCursor{
		.id = std::max(0, json.value(u"cursor"_s).toInt()),
	};
	const auto top = json.value(u"observationTopId"_s).toInt(-1);
	if (top >= 0 && top <= result.id) {
		result.observationTopId = top;
	}
	for (const auto &value : json.value(u"pending"_s).toArray()) {
		const auto item = value.toObject();
		const auto id = item.value(u"id"_s).toInt();
		const auto peer = item.value(u"peer"_s).toString();
		const auto replyTo = item.value(u"replyTo"_s).toInt();
		if (item.size() == 3 && id <= result.id && replyTo > 0 && replyTo < id && ValidId(peer)) {
			result.pending.push_back({ id, peer, replyTo });
		}
	}
	return result;
}

QJsonObject Serialize(const SavedCursor &cursor) {
	auto pending = QJsonArray();
	for (const auto &item : cursor.pending) {
		pending.append(QJsonObject{
			{ u"id"_s, item.id },
			{ u"peer"_s, item.peer },
			{ u"replyTo"_s, item.replyTo },
		});
	}
	return {
		{ u"schema"_s, 1 },
		{ u"cursor"_s, cursor.id },
		{ u"observationTopId"_s, cursor.observationTopId
			? QJsonValue(*cursor.observationTopId)
			: QJsonValue() },
		{ u"pending"_s, pending },
	};
}

bool IsOwnSavedMessage(
		quint64 self,
		quint64 peer,
		std::optional<quint64> sender,
		bool guest) {
	// Telegram can omit the sender and the outgoing flag in Saved Messages.
	return peer == self && sender.value_or(peer) == self && !guest;
}

QVector<SavedCommand> MatchSaved(
		QVector<SavedMessage> messages,
		int cursor) {
	std::sort(messages.begin(), messages.end(), [](const auto &a, const auto &b) {
		return a.id < b.id;
	});
	auto result = QVector<SavedCommand>();
	for (const auto &message : messages) {
		if (!message.authoredBySelf || message.forwarded || !IsCommand(message.text)
			|| message.id <= cursor || message.replyTo <= 0 || message.replyTo >= message.id) {
			continue;
		}
		const auto copy = std::lower_bound(
			messages.cbegin(), messages.cend(), message.replyTo,
			[](const auto &item, int id) { return item.id < id; });
		if (copy != messages.cend() && copy->id == message.replyTo
			&& copy->forwarded && ValidId(copy->source)) {
			result.push_back({ message.id, copy->source, message.replyTo });
		}
	}
	return result;
}

} // namespace Export::AutomationData
