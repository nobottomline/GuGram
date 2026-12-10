#include "export/export_automation_disk.h"
#include "export/export_json_file.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QRegularExpression>
#include <QtCore/QSaveFile>
#include <QtCore/QUuid>

#include <algorithm>
#include <limits>

using namespace Qt::StringLiterals;

namespace Export::AutomationDisk {
namespace {

constexpr auto kPrivateFile = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
constexpr auto kPrivateDir = kPrivateFile | QFileDevice::ExeOwner;
constexpr auto kJobRecordBytes = 64 * 1024;

QString ConfigPath() {
	return QDir::home().filePath(u".config/gugram/automation.json"_s);
}

QJsonObject Read(const QString &path, qint64 limit = kJsonFileMaxBytes) {
	return QJsonDocument::fromJson(ReadJsonFile(path, limit).bytes).object();
}

bool Write(const QString &path, const QJsonObject &object) {
	auto file = QSaveFile(path);
	const auto bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
	return !QFileInfo(path).isSymLink()
		&& file.open(QIODevice::WriteOnly)
		&& file.setPermissions(kPrivateFile)
		&& file.write(bytes) == bytes.size()
		&& file.commit();
}

bool PrivateDir(const QString &path) {
	const auto info = QFileInfo(path);
	return !info.isSymLink()
		&& (info.isDir() || QDir().mkpath(path))
		&& QFile::setPermissions(path, kPrivateDir);
}

QString ResolvePath(const QString &path) {
	auto info = QFileInfo(QDir::cleanPath(QFileInfo(path).absoluteFilePath()));
	auto tail = QString();
	while (true) {
		const auto canon = info.canonicalFilePath();
		if (!canon.isEmpty() || info.fileName().isEmpty()) {
			return QDir::cleanPath((canon.isEmpty() ? info.absoluteFilePath() : canon) + tail);
		}
		tail = '/' + info.fileName() + tail;
		info = QFileInfo(info.absolutePath());
	}
}

struct RequestRead {
	std::optional<Target> target;
	bool invalid = false;
};

RequestRead ReadRequest(const QString &path, const QString &name) {
	static const auto filename = QRegularExpression(
		u"\\A[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-"
		u"[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\.json\\z"_s);
	const auto file = ReadJsonFile(path, 8192);
	if (file.status == JsonFileResult::Status::TooLarge) {
		return { std::nullopt, true };
	}
	if (file.status != JsonFileResult::Status::Read) {
		return {};
	}
	const auto target = filename.match(name).hasMatch()
		? ParseRequest(QJsonDocument::fromJson(file.bytes).object()) : std::nullopt;
	return { target, !target };
}

qint64 ReceiptStamp(const QString &file, const Target &target) {
	const auto job = ParseJob(Read(file, kJobRecordBytes));
	return job && job->target.account == target.account && job->target.peer == target.peer
		? job->acceptedAt : 0;
}

QString Receipt(const QString &token) {
	return QString::fromLatin1(QCryptographicHash::hash(
		token.toUtf8(), QCryptographicHash::Sha256).toHex()) + u".json"_s;
}

bool SameDeletion(const Job &current, const Job &expected) {
	return current.run() == expected.run()
		&& current.state == State::Deleting && expected.state == State::Deleting
		&& !expected.confirm.isEmpty() && current.confirm == expected.confirm
		&& current.groupDeletion == expected.groupDeletion
		&& current.partialHistory == expected.partialHistory;
}

} // namespace

Store::Store(QString root, QString account)
: _root(std::move(root))
, _account(std::move(account)) {
}

bool Store::prepare() const {
	return prepareDrafts()
		&& PrivateDir(path(u"exports"_s))
		&& PrivateDir(path(u"exports/account_"_s + _account))
		&& PrivateDir(path(u"jobs"_s))
		&& PrivateDir(path(u"requests"_s))
		&& PrivateDir(path(u"verdicts"_s))
		&& PrivateDir(record(u"receipts"_s))
		&& PrivateDir(record(u"pending"_s))
		&& PrivateDir(record(u"attention"_s));
}

bool Store::prepareDrafts() const {
	return PrivateDir(_root) && PrivateDir(path(u"gugram"_s))
		&& PrivateDir(record(QString())) && PrivateDir(record(u"drafts"_s));
}

QString Store::path(const QString &relative) const {
	return QDir(_root).filePath(relative);
}

QString Store::record(const QString &name) const {
	return path(u"gugram/"_s + _account + '/' + name);
}

QString Store::receiptFile(const QString &token) const {
	return record(u"receipts/"_s + Receipt(token));
}

QString Store::jobFile(const Job &job) const {
	return path(u"jobs/"_s + job.name() + u".json"_s);
}

QString Store::pendingFile(const QString &peer) const {
	return record(u"pending/"_s + peer + u".json"_s);
}

QString Store::attentionFile(const QString &peer) const {
	return record(u"attention/"_s + peer + u".json"_s);
}

std::optional<Job> Store::currentJob(const QString &peer) const {
	const auto read = [&](const QString &file) -> std::optional<Job> {
		const auto job = ParseJob(Read(file, kJobRecordBytes));
		return job && job->target.account == _account && job->target.peer == peer
			? job : std::nullopt;
	};
	const auto primary = read(jobFile(Job{ { _account, peer } }));
	const auto local = read(attentionFile(peer));
	return local && local->state == State::Attention
		&& (!primary || local->acceptedAt >= primary->acceptedAt)
		? local : primary;
}

QMap<QString, Job> Store::jobs() const {
	auto result = QMap<QString, Job>();
	const auto collect = [&](const QDir &dir, const QString &prefix) {
		for (const auto &name : dir.entryList({ prefix + u"*.json"_s }, QDir::Files)) {
			const auto peer = name.mid(prefix.size()).chopped(5);
			if (ValidId(peer) && !result.contains(peer)) {
				const auto pending = QFileInfo(pendingFile(peer));
				if (!pending.exists() && !pending.isSymLink()) {
					if (const auto job = currentJob(peer)) {
						result.insert(peer, *job);
					}
				}
			}
		}
	};
	collect(QDir(path(u"jobs"_s)), _account + '_');
	collect(QDir(record(u"attention"_s)), QString());
	return result;
}

QVector<PendingRequest> Store::requests() const {
	auto result = QVector<PendingRequest>();
	const auto dir = QDir(path(u"requests"_s));
	for (const auto &entry : dir.entryList({ u"*.json"_s }, QDir::Files | QDir::System)) {
		const auto file = dir.filePath(entry);
		const auto [target, invalid] = ReadRequest(file, entry);
		if (invalid) {
			[[maybe_unused]] const auto rejected = acknowledge(file, true);
		} else if (target && target->account == _account) {
			result.push_back({ file, *target });
		}
	}
	return result;
}

void Store::recoverCommands() const {
	const auto dir = QDir(record(u"pending"_s));
	for (const auto &name : dir.entryList(
			{ u"*.json"_s }, QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot)) {
		const auto peer = name.chopped(5);
		if (!ValidId(peer) || !recoverCommand(peer)) {
			continue;
		}
	}
}

bool Store::recoverCommand(const QString &peer) const {
	const auto file = pendingFile(peer);
	const auto info = QFileInfo(file);
	if (!info.exists() && !info.isSymLink()) {
		return true;
	}
	const auto transaction = Read(file, kJobRecordBytes);
	auto job = ParseJob(transaction.value(u"job"_s).toObject());
	const auto token = transaction.value(u"token"_s).toString();
	if (transaction.value(u"schema"_s) != 1 || !job || token.isEmpty()
		|| job->target.account != _account || job->target.peer != peer) {
		return quarantineCommand(peer, file);
	}
	const auto receipt = receiptFile(token);
	if (const auto stamp = ReceiptStamp(receipt, job->target); stamp > 0) {
		return (stamp == job->acceptedAt)
			? QFile::remove(file)
			: quarantineCommand(peer, file);
	}
	const auto current = currentJob(peer);
	if (!current || current->acceptedAt < job->acceptedAt) {
		const auto usableJobFile = validateDestination(*job)
			&& !transaction.value(u"local"_s).toBool();
		const auto local = attentionFile(peer);
		if (!Write(usableJobFile ? jobFile(*job) : local, Serialize(*job))) {
			return false;
		}
	} else if (current->acceptedAt == job->acceptedAt) {
		job = current;
	}
	const auto local = attentionFile(peer);
	if (const auto fallback = ParseJob(Read(local, kJobRecordBytes)); fallback
		&& fallback->acceptedAt < job->acceptedAt && !QFile::remove(local)) {
		return false;
	}
	return Write(receipt, Serialize(*job)) && QFile::remove(file);
}

bool Store::quarantineCommand(const QString &peer, const QString &file) const {
	auto job = currentJob(peer);
	if (!job) {
		job = createJob({ _account, peer }, u"Chat"_s, u"agent"_s, std::nullopt);
		if (!job) {
			return false;
		}
	}
	job->statusClosed = job->statusClosed || ClosesStatusDrafts(job->state);
	job->state = State::Attention;
	job->detail = u"Повреждён журнал приёма команды. Отправьте команду заново"_s;
	job->updatedAt = std::max(job->updatedAt, QDateTime::currentMSecsSinceEpoch());
	job->deleteMaxId.reset();
	job->groupDeletion = GroupDeletion::None;
	job->confirm.clear();
	job->partialHistory = false;
	job->rescanRestarts = 0;
	// Invalidate the previous job before removing the journal's deletion guard.
	if (const auto primary = QFileInfo(jobFile(*job));
		(primary.isSymLink() || !Write(primary.filePath(), Serialize(*job)))
		&& !Write(attentionFile(peer), Serialize(*job))) {
		return false;
	}
	return QDir().rename(file, file + '.'
		+ QUuid::createUuid().toString(QUuid::WithoutBraces) + u".corrupt"_s);
}

bool Store::validateDestination(Job &job) const {
	const auto file = QFileInfo(jobFile(job));
	const auto usableJobFile = !file.isSymLink()
		&& (!file.exists() || (file.isFile() && file.isWritable()));
	if (!usableJobFile) {
		job.state = State::Attention;
		job.detail = u"Путь к файлу задания недоступен или занят"_s;
	} else if (job.state != State::Attention) {
		const auto destination = folder(job);
		const auto info = QFileInfo(destination);
		const auto ready = !info.isSymLink() && (info.exists()
			? info.isDir() && info.isReadable() && info.isWritable() && info.isExecutable()
			: PrivateDir(destination));
		if (!ready) {
			job.state = State::Attention;
			job.detail = u"Папка назначения недоступна или занята файлом"_s;
		}
	}
	return usableJobFile;
}

CommandAcceptance Store::accept(
		const Target &target,
		const QString &title,
		const QString &origin,
		const QString &token,
		std::optional<DraftVersion> draft) const {
	if (target.account != _account || !ValidId(target.peer) || !recoverCommand(target.peer)) {
		return {};
	}
	const auto receipt = receiptFile(token);
	if (ReceiptStamp(receipt, target) > 0) {
		return { true };
	}
	auto job = createJob(target, title, origin, currentJob(target.peer));
	if (!job) {
		return {};
	}
	job->acceptedDraft = std::move(draft);
	const auto usableJobFile = validateDestination(*job);
	const auto transaction = QJsonObject{
		{ u"schema"_s, 1 },
		{ u"job"_s, Serialize(*job) },
		{ u"token"_s, token },
		{ u"local"_s, !usableJobFile },
	};
	if (!Write(pendingFile(target.peer), transaction) || !recoverCommand(target.peer)) {
		return {};
	}
	return { true, ParseJob(Read(receipt, kJobRecordBytes)) };
}

CommandAcceptance Store::acceptRequest(
		const Target &target,
		const QString &title,
		const QString &token) const {
	return accept(target, title, u"agent"_s, token);
}

QString Store::draftFile(const QString &peer, int date) const {
	return record(u"drafts/"_s + peer + '_' + QString::number(date) + u".json"_s);
}

bool Store::queueDraft(const QString &peer, const DraftVersion &draft) const {
	if (!ValidId(peer) || draft.date <= 0 || !IsCommand(draft.text) || !prepareDrafts()) {
		return false;
	}
	const auto file = draftFile(peer, draft.date);
	const auto existing = Read(file, kJobRecordBytes);
	// Acceptance is per server date. Preserve the exact first observation.
	if (existing.value(u"schema"_s) == 1
		&& (!existing.contains(u"text"_s) || IsCommand(existing.value(u"text"_s).toString()))) {
		return true;
	}
	auto json = SerializeDraftVersion(draft);
	json.insert(u"schema"_s, 1);
	return Write(file, json);
}

QVector<std::pair<QString, int>> Store::pendingDrafts() const {
	auto result = QVector<std::pair<QString, int>>();
	const auto dir = QDir(record(u"drafts"_s));
	for (const auto &name : dir.entryList({ u"*.json"_s }, QDir::Files | QDir::NoSymLinks)) {
		const auto separator = name.indexOf('_');
		if (separator < 0) {
			continue;
		}
		const auto peer = name.left(separator);
		const auto date = name.chopped(5).mid(separator + 1).toInt();
		const auto file = dir.filePath(name);
		const auto json = Read(file, kJobRecordBytes);
		if (ValidId(peer) && date > 0 && file == draftFile(peer, date)
			&& json.value(u"schema"_s) == 1
			&& (!json.contains(u"text"_s) || IsCommand(json.value(u"text"_s).toString()))) {
			result.push_back({ peer, date });
		}
	}
	return result;
}

CommandAcceptance Store::acceptDraft(
		const QString &peer,
		const QString &title,
		int date) const {
	if (date <= 0 || !ValidId(peer)) {
		return {};
	}
	auto json = Read(draftFile(peer, date), kJobRecordBytes);
	json.insert(u"date"_s, date);
	const auto draft = ParseDraftVersion(json);
	auto result = accept({ _account, peer }, title, u"draft"_s,
		u"draft/"_s + peer + '/' + QString::number(date),
		(json.value(u"schema"_s) == 1 && draft && IsCommand(draft->text))
			? draft : std::nullopt);
	if (result.handled) {
		const auto file = QFileInfo(draftFile(peer, date));
		result.handled = (!file.exists() && !file.isSymLink()) || QFile::remove(file.filePath());
	}
	return result;
}

bool Store::queueSaved(const SavedCommand &command) const {
	auto cursor = savedCursor();
	if (!cursor.observationTopId) {
		return false;
	}
	if (command.id <= cursor.id) {
		return true;
	}
	if (!ValidId(command.peer) || command.replyTo <= 0 || command.replyTo >= command.id) {
		return false;
	}
	cursor.pending.push_back(command);
	cursor.id = command.id;
	return writeSavedCursor(cursor);
}

CommandAcceptance Store::acceptSaved(const SavedCommand &command, const QString &title) const {
	auto cursor = savedCursor();
	if (!cursor.observationTopId) {
		return {};
	}
	const auto i = std::find_if(cursor.pending.begin(), cursor.pending.end(), [&](const auto &item) {
		return item.id == command.id;
	});
	if (i == cursor.pending.end()) {
		return { true };
	}
	const auto result = accept({ _account, i->peer }, title, u"saved"_s,
		u"saved/"_s + QString::number(i->id));
	if (!result.handled) {
		return result;
	}
	cursor.pending.erase(i);
	return writeSavedCursor(cursor) ? result : CommandAcceptance{};
}

std::optional<Job> Store::createJob(
		const Target &target,
		const QString &title,
		const QString &origin,
		const std::optional<Job> &old) const {
	if (old && old->state == State::Done) {
		return std::nullopt;
	}
	auto job = Job{ target, QString(), origin };
	const auto clock = record(u"clock.json"_s);
	const auto last = std::max(
		Read(clock, 8192).value(u"value"_s).toInteger(),
		old ? old->acceptedAt : 0);
	if (last == std::numeric_limits<qint64>::max()) {
		return std::nullopt;
	}
	const auto stamp = std::max(QDateTime::currentMSecsSinceEpoch(), last + 1);
	job.acceptedAt = job.updatedAt = stamp;
	const auto exports = path(u"exports"_s);
	const auto chosen = old ? folder(*old)
		: VideoFiles::ChatFolder(exports, target.account, target.peer, title);
	const auto relative = QDir(_root).relativeFilePath(chosen);
	const auto prefix = u"exports/account_"_s + _account + '/';
	job.folder = relative.startsWith(prefix)
		? relative
		: prefix + VideoFiles::SafeName(title) + '_' + target.peer;
	return ParseJob(Serialize(job))
		&& Write(clock, { { u"schema"_s, 1 }, { u"value"_s, stamp } })
		? std::optional(job) : std::nullopt;
}

bool Store::update(const Job &job) const {
	const auto file = jobFile(job);
	const auto current = ParseJob(Read(file, kJobRecordBytes));
	if (!current || job.acceptedAt != current->acceptedAt
		|| job.groupDeletion != current->groupDeletion
		|| (current->groupDeletion == GroupDeletion::HistoryDeleted && job.state != State::Done)
		|| !CanTransition(current->state, job.state)) {
		return false;
	}
	auto updated = job;
	updated.statusClosed = job.statusClosed || current->statusClosed
		|| ClosesStatusDrafts(current->state) || ClosesStatusDrafts(job.state);
	const auto serialized = Serialize(updated);
	return Write(file, serialized)
		|| (job.state == State::Attention && Write(attentionFile(job.target.peer), serialized));
}

bool Store::requestDeletionConfirmation(const Job &job, const QString &nonce) const {
	const auto file = jobFile(job);
	auto current = ParseJob(Read(file, kJobRecordBytes));
	if (!current || current->run() != job.run() || current->state != State::Deleting
		|| current->groupDeletion != job.groupDeletion
		|| current->confirm != job.confirm || nonce.isEmpty() || nonce == job.confirm) {
		return false;
	}
	current->confirm = nonce;
	current->updatedAt = std::max(current->updatedAt, QDateTime::currentMSecsSinceEpoch());
	return Write(file, Serialize(*current));
}

bool Store::armDeletion(const Job &job, int maxId) const {
	const auto pending = QFileInfo(pendingFile(job.target.peer));
	if (pending.exists() || pending.isSymLink()) {
		return false;
	}
	const auto file = jobFile(job);
	auto current = currentJob(job.target.peer);
	if (!current || !SameDeletion(*current, job) || maxId < 0) {
		return false;
	}
	if (current->deleteMaxId) {
		return *current->deleteMaxId == maxId;
	}
	current->deleteMaxId = maxId;
	return Write(file, Serialize(*current));
}

bool Store::deletionStillArmed(const Job &job, int maxId) const {
	const auto current = currentJob(job.target.peer);
	if (!current || !SameDeletion(*current, job) || current->deleteMaxId != maxId) {
		return false;
	}
	const auto pending = QFileInfo(record(u"pending"_s));
	return pending.isDir() && !pending.isSymLink() && pending.isReadable() && pending.isExecutable()
		&& QDir(pending.filePath()).entryList({ u"*.json"_s }, QDir::AllEntries
			| QDir::System | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty();
}

bool Store::confirmGroupDeletion(const Job &job, int maxId, GroupDeletion phase) const {
	const auto file = jobFile(job);
	auto current = ParseJob(Read(file, kJobRecordBytes));
	if (!current || current->run() != job.run() || current->state != State::Deleting
		|| phase == GroupDeletion::None) {
		return false;
	}
	if (current->groupDeletion == phase) {
		return true;
	}
	if (current->deleteMaxId != maxId || int(phase) != int(current->groupDeletion) + 1) {
		return false;
	}
	current->groupDeletion = phase;
	current->rescanRestarts = 0;
	if (phase == GroupDeletion::Left) {
		current->deleteMaxId.reset();
	}
	return Write(file, Serialize(*current));
}

bool Store::confirmPartialDeletion(const Job &job, int maxId) const {
	const auto file = jobFile(job);
	auto current = ParseJob(Read(file, kJobRecordBytes));
	if (!current || current->run() != job.run() || current->state != State::Deleting
		|| current->deleteMaxId != maxId || current->confirm != job.confirm) {
		return false;
	}
	current->partialHistory = true;
	current->rescanRestarts = 0;
	return Write(file, Serialize(*current));
}

bool Store::finishDeletion(Job job, std::optional<int> confirmedGroupBound) const {
	if (job.state != State::Deleting) {
		return false;
	}
	if (job.groupDeletion == GroupDeletion::Left) {
		if (!confirmedGroupBound
			|| !confirmGroupDeletion(job, *confirmedGroupBound, GroupDeletion::HistoryDeleted)) {
			return false;
		}
		job.groupDeletion = GroupDeletion::HistoryDeleted;
		job.rescanRestarts = 0;
	}
	job.state = State::Done;
	job.deleteMaxId.reset();
	job.confirm.clear();
	job.updatedAt = std::max(job.updatedAt, QDateTime::currentMSecsSinceEpoch());
	job.detail.clear();
	return update(job);
}

bool Store::acknowledge(const QString &file, bool reject) const {
	if (QFileInfo(file).absolutePath() != path(u"requests"_s)
		|| !file.endsWith(u".json"_s)) {
		return false;
	}
	return reject
		? QFile::rename(file, file + u".rejected"_s)
		: QFile::remove(file);
}

std::optional<Verdict> Store::verdict(const Job &job) const {
	return ParseVerdict(QJsonDocument::fromJson(verdictBytes(job)).object());
}

QString Store::statusText(const Job &job) const {
	if (job.state == State::Attention) {
		return StatusDraftText(job);
	}
	auto manifest = VideoFiles::Manifest{ job.target.account, job.target.peer };
	const auto directory = folder(job);
	if (QFileInfo(directory).isSymLink() || !VideoFiles::Read(directory, manifest).isEmpty()
		|| !manifest.telegramDownloadsOnly) {
		manifest = {};
	}
	return StatusDraftText(job, manifest,
		Read(path(u"progress/"_s + job.name() + u".json"_s), 8192));
}

QString Store::statusFile(const Job &job) const {
	return record(u"status/"_s + job.target.peer + u".json"_s);
}

StatusDraftRecord Store::statusDraft(const Job &job) const {
	const auto file = QFileInfo(statusFile(job));
	if (!file.exists() && !file.isSymLink()) {
		return {};
	}
	const auto json = Read(file.filePath(), kJobRecordBytes);
	const auto run = json.value(u"run"_s).toString();
	const auto prefix = job.name() + '@';
	if (json.value(u"schema"_s) == 1 && run.startsWith(prefix) && run != job.run()
		&& ValidId(run.mid(prefix.size()))
		&& run.mid(prefix.size()).toULongLong() < quint64(job.acceptedAt)) {
		return {};
	}
	return ParseStatusDraft(json, job).value_or(StatusDraftRecord{ .stopped = true });
}

bool Store::saveStatusDraft(const Job &job, const StatusDraftRecord &state) const {
	return PrivateDir(record(u"status"_s))
		&& Write(statusFile(job), SerializeStatusDraft(state, job));
}

QByteArray Store::verdictBytes(const Job &job, qint64 limit) const {
	return ReadJsonFile(path(u"verdicts/"_s + job.name() + u".json"_s), limit).bytes;
}

bool Store::verdictUnchanged(const Job &job, const QByteArray &authorized) const {
	return !authorized.isEmpty() && verdictBytes(job, authorized.size()) == authorized;
}

VideoFiles::Manifest Store::manifest(const Job &job, ManifestIssue *issue) const {
	auto result = VideoFiles::Manifest{ job.target.account, job.target.peer };
	const auto exported = folder(job);
	const auto exists = QFileInfo(QDir(exported).filePath(u"video-export.json"_s)).isFile();
	const auto error = QFileInfo(exported).isSymLink()
		? u"Invalid export directory."_s : VideoFiles::Read(exported, result);
	auto problem = ManifestIssue::None;
	if (error == VideoFiles::ManifestTooLargeError()) {
		problem = ManifestIssue::TooLarge;
	} else if (error.isEmpty() && exists && !result.telegramDownloadsOnly) {
		problem = ManifestIssue::NotAutomated;
	} else if (!error.isEmpty() || !result.telegramDownloadsOnly || !Exported(result)
		|| std::any_of(result.entries.begin(), result.entries.end(), [](const auto &entry) {
			return !ValidId(entry.peer) || !ValidId(entry.message) || !ValidId(entry.document);
		})) {
		problem = ManifestIssue::Incomplete;
	}
	if (issue) {
		*issue = problem;
	}
	if (problem != ManifestIssue::None) {
		result.scanComplete = false;
	}
	return result;
}

std::optional<SavedCursor> Store::startSavedObservation(std::optional<int> topId) const {
	const auto file = QFileInfo(record(u"saved.json"_s));
	const auto json = Read(file.filePath());
	if (file.isSymLink() || (file.exists() && json.value(u"schema"_s) != 1)) {
		return std::nullopt;
	}
	auto cursor = ParseSavedCursor(json);
	if (cursor.observationTopId) {
		return cursor;
	}
	if (!topId || *topId < 0) {
		return std::nullopt;
	}
	cursor.observationTopId = *topId;
	cursor.id = std::max(cursor.id, *topId);
	return writeSavedCursor(cursor) ? std::optional(std::move(cursor)) : std::nullopt;
}

SavedCursor Store::savedCursor() const {
	return ParseSavedCursor(Read(record(u"saved.json"_s)));
}

bool Store::writeSavedCursor(const SavedCursor &cursor) const {
	return Write(record(u"saved.json"_s), Serialize(cursor));
}

bool Store::advanceSavedCursor(int id) const {
	auto cursor = savedCursor();
	if (!cursor.observationTopId) {
		return false;
	}
	if (id <= cursor.id) {
		return true;
	}
	cursor.id = id;
	return writeSavedCursor(cursor);
}

QString Store::folder(const Job &job) const {
	return path(job.folder);
}

bool Store::forget(const QString &token) const {
	const auto file = receiptFile(token);
	return !QFileInfo::exists(file) || QFile::remove(file);
}

std::optional<Config> ReadConfig() {
	return ParseConfig(Read(ConfigPath(), 8192));
}

bool InAutomationRoot(const QString &root, const QString &folder) {
#if defined Q_OS_MACOS || defined Q_OS_WIN
	constexpr auto sensitivity = Qt::CaseInsensitive;
#else
	constexpr auto sensitivity = Qt::CaseSensitive;
#endif
	const auto reserved = ResolvePath(root);
	const auto inside = [&](const QString &candidate, const QString &boundary) {
		return candidate.compare(boundary, sensitivity) == 0
			|| candidate.startsWith(boundary + '/', sensitivity);
	};
	const auto absolute = QDir::cleanPath(QFileInfo(folder).absoluteFilePath());
	return inside(absolute, QDir::cleanPath(root))
		|| inside(absolute, reserved) || inside(ResolvePath(folder), reserved);
}

} // namespace Export::AutomationDisk
