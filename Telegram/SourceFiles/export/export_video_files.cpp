#include "export/export_video_files.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QSaveFile>
#include <QtCore/QRegularExpression>
#include <QtCore/QCryptographicHash>

namespace Export::VideoFiles {
namespace {

constexpr auto kPrivateFile = QFileDevice::ReadOwner | QFileDevice::WriteOwner;

constexpr struct {
	const char *key;
	qint64 ScanSourceStats::*counter;
} kScanCounters[] = {
	{ "history_pages", &ScanSourceStats::historyPages },
	{ "messages_scanned", &ScanSourceStats::messagesScanned },
	{ "empty", &ScanSourceStats::empty },
	{ "service", &ScanSourceStats::service },
	{ "no_media", &ScanSourceStats::noMedia },
	{ "document_video_attribute", &ScanSourceStats::documentVideoAttribute },
	{ "document_video_mime", &ScanSourceStats::documentVideoMime },
	{ "document_other", &ScanSourceStats::documentOther },
	{ "photo", &ScanSourceStats::photo },
	{ "webpage", &ScanSourceStats::webpage },
	{ "paid_media", &ScanSourceStats::paidMedia },
	{ "poll", &ScanSourceStats::poll },
	{ "unsupported", &ScanSourceStats::unsupported },
	{ "other", &ScanSourceStats::other },
	{ "rich_message", &ScanSourceStats::richMessage },
	{ "webpage_with_embed", &ScanSourceStats::webpageWithEmbed },
	{ "webpage_video_preview_without_document", &ScanSourceStats::webpageVideoPreviewWithoutDocument },
	{ "message_noforwards", &ScanSourceStats::messageNoForwards },
	{ "retained_deleted_video_messages", &ScanSourceStats::retainedDeletedVideoMessages },
};

QList<ScanSourceStats> ReadScanStats(const QJsonObject &object) {
	auto result = QList<ScanSourceStats>();
	for (const auto value : object.value(QStringLiteral("sources")).toArray()) {
		if (!value.isObject()) {
			continue;
		}
		const auto source = value.toObject();
		auto stats = ScanSourceStats();
		for (const auto &[key, counter] : kScanCounters) {
			stats.*counter = std::max(0, source.value(QLatin1String(key)).toInt());
		}
		stats.requiresBypass = source.value(QStringLiteral("requires_bypass")).toBool();
		stats.bypassEnabled = source.value(QStringLiteral("bypass_enabled")).toBool();
		result.push_back(stats);
	}
	return result;
}

QJsonObject WriteScanStats(const QList<ScanSourceStats> &sources) {
	auto pages = qint64(0);
	auto array = QJsonArray();
	for (const auto &stats : sources) {
		auto source = QJsonObject();
		for (const auto &[key, counter] : kScanCounters) {
			source.insert(QLatin1String(key), stats.*counter);
		}
		source.insert(QStringLiteral("requires_bypass"), stats.requiresBypass);
		source.insert(QStringLiteral("bypass_enabled"), stats.bypassEnabled);
		array.append(source);
		pages += stats.historyPages;
	}
	return {
		{ QStringLiteral("history_pages"), pages },
		{ QStringLiteral("sources"), array },
	};
}

QString ManifestPath(const QString &folder) {
	return QDir(folder).filePath(QStringLiteral("video-export.json"));
}

bool ValidName(const QString &name) {
	return !name.isEmpty()
		&& name != QStringLiteral(".")
		&& name != QStringLiteral("..")
		&& !name.contains('/')
		&& !name.contains('\\')
		&& !name.contains(QRegularExpression(QStringLiteral("[\\x00-\\x1f<>:\"|?*]")))
		&& !QDir::isAbsolutePath(name);
}

} // namespace

QString Key(const Entry &entry) {
	return entry.peer + ':' + entry.message + ':' + entry.document;
}

QString SafeName(QString name) {
	name.replace(QRegularExpression(QStringLiteral("[\\x00-\\x1f<>:\"/\\\\|?*]")), QStringLiteral("_"));
	name = name.trimmed();
	while (name.toUtf8().size() > 100) {
		const auto last = QChar(name.back());
		name.chop(1);
		if (last.isLowSurrogate() && !name.isEmpty() && name.back().isHighSurrogate()) {
			name.chop(1);
		}
	}
	while (name.endsWith('.') || name.endsWith(' ')) {
		name.chop(1);
	}
	return name.isEmpty() ? QStringLiteral("video") : name;
}

QString FileName(const Entry &entry, const QString &original) {
	auto suffix = QFileInfo(original).suffix();
	if (!QRegularExpression(QStringLiteral("^[a-zA-Z0-9]{1,10}$")).match(suffix).hasMatch()) {
		suffix = QStringLiteral("mp4");
	}
	const auto name = SafeName(QFileInfo(original).completeBaseName()) + '.' + suffix;
	return entry.peer + '_' + entry.message + '_' + entry.document + '_' + name;
}

QString ChatFolder(
		const QString &parent,
		const QString &account,
		const QString &peer,
		const QString &title) {
	const auto accountFolder = QDir(parent).filePath(QStringLiteral("account_") + account);
	const auto name = SafeName(title) + '_' + peer;
	const auto legacy = QDir(parent).filePath(name);
	const auto belongs = [&](const QString &folder) {
		if (QFileInfo(folder).isSymLink()) {
			return false;
		}
		const auto file = ReadJsonFile(ManifestPath(folder), kManifestMaxBytes);
		const auto root = QJsonDocument::fromJson(file.bytes).object();
		return root.value(QStringLiteral("schema")).toInt() == 1
			&& root.value(QStringLiteral("account")).toString() == account
			&& root.value(QStringLiteral("peer")).toString() == peer;
	};
	const auto entries = QDir(accountFolder).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
	for (const auto &entry : entries) {
		if (entry.endsWith('_' + peer)) {
			const auto folder = QDir(accountFolder).filePath(entry);
			if (belongs(folder)) {
				return folder;
			}
		}
	}
	if (belongs(legacy)) {
		return legacy;
	}
	const auto oldEntries = QDir(parent).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
	for (const auto &entry : oldEntries) {
		if (entry.endsWith('_' + peer)) {
			const auto folder = QDir(parent).filePath(entry);
			if (belongs(folder)) {
				return folder;
			}
		}
	}
	return QDir(accountFolder).filePath(name);
}

QString ManifestTooLargeError() {
	return QStringLiteral("The export manifest exceeds 64 MiB.");
}

QString Read(const QString &folder, Manifest &manifest) {
	const auto file = ReadJsonFile(ManifestPath(folder), kManifestMaxBytes);
	switch (file.status) {
	case JsonFileResult::Status::Missing:
		return {};
	case JsonFileResult::Status::NotRegular:
		return QStringLiteral("The export manifest must be a regular file.");
	case JsonFileResult::Status::TooLarge:
		return ManifestTooLargeError();
	case JsonFileResult::Status::Unreadable:
		return QStringLiteral("Could not read the export manifest.");
	case JsonFileResult::Status::Read:
		break;
	}
	auto error = QJsonParseError();
	const auto json = QJsonDocument::fromJson(file.bytes, &error);
	const auto root = json.object();
	if (error.error != QJsonParseError::NoError
		|| root.value(QStringLiteral("schema")).toInt() != 1
		|| root.value(QStringLiteral("account")).toString() != manifest.account
		|| root.value(QStringLiteral("peer")).toString() != manifest.peer
		|| !root.value(QStringLiteral("videos")).isArray()) {
		return QStringLiteral("The export manifest is invalid or belongs to another account/chat.");
	}
	auto entries = QMap<QString, Entry>();
	for (const auto value : root.value(QStringLiteral("videos")).toArray()) {
		const auto object = value.toObject();
		auto entry = Entry{
			object.value(QStringLiteral("peer")).toString(),
			object.value(QStringLiteral("message")).toString(),
			object.value(QStringLiteral("document")).toString(),
			object.value(QStringLiteral("file")).toString(),
			object.value(QStringLiteral("bytes")).toString().toLongLong(),
			object.value(QStringLiteral("status")).toString(),
			object.value(QStringLiteral("error")).toString(),
			object.value(QStringLiteral("sha256")).toString(),
			object.value(QStringLiteral("retained")) == QJsonValue(true),
		};
		const auto key = Key(entry);
		if (!ValidName(entry.name) || entry.size <= 0 || entries.contains(key)) {
			return QStringLiteral("The export manifest contains an invalid file.");
		}
		entries.insert(key, std::move(entry));
	}
	manifest.entries = std::move(entries);
	manifest.scanComplete = root.value(QStringLiteral("scan_complete")) == QJsonValue(true);
	manifest.unavailable = root.value(QStringLiteral("unavailable_media")).toInt(-1);
	manifest.telegramDownloadsOnly = root.value(QStringLiteral("telegram_downloads_only")) == QJsonValue(true);
	manifest.scanStats = ReadScanStats(root.value(QStringLiteral("scan_stats")).toObject());
	if (manifest.privateFiles && !manifest.telegramDownloadsOnly) {
		for (auto &entry : manifest.entries) {
			entry.sha256.clear();
		}
	}
	return {};
}

QString Write(const QString &folder, const Manifest &manifest) {
	auto videos = QJsonArray();
	for (const auto &entry : manifest.entries) {
		auto object = QJsonObject{
			{ QStringLiteral("peer"), entry.peer },
			{ QStringLiteral("message"), entry.message },
			{ QStringLiteral("document"), entry.document },
			{ QStringLiteral("file"), entry.name },
			{ QStringLiteral("bytes"), QString::number(entry.size) },
			{ QStringLiteral("status"), entry.status },
			{ QStringLiteral("error"), entry.error },
			{ QStringLiteral("sha256"), entry.sha256 },
		};
		if (entry.retained) {
			object.insert(QStringLiteral("retained"), true);
		}
		videos.append(object);
	}
	auto root = QJsonObject{
		{ QStringLiteral("schema"), 1 },
		{ QStringLiteral("account"), manifest.account },
		{ QStringLiteral("peer"), manifest.peer },
		{ QStringLiteral("title"), manifest.title },
		{ QStringLiteral("state"), manifest.state },
		{ QStringLiteral("scan_complete"), manifest.scanComplete },
		{ QStringLiteral("unavailable_media"), manifest.unavailable },
		{ QStringLiteral("videos"), videos },
	};
	if (manifest.telegramDownloadsOnly) {
		root.insert(QStringLiteral("telegram_downloads_only"), true);
	}
	if (!manifest.scanStats.isEmpty()) {
		root.insert(QStringLiteral("scan_stats"), WriteScanStats(manifest.scanStats));
	}
	auto file = QSaveFile(ManifestPath(folder));
	if (QFileInfo(file.fileName()).isSymLink()) {
		return QStringLiteral("The export manifest must not be a symbolic link.");
	}
	const auto bytes = QJsonDocument(root).toJson(manifest.privateFiles
		? QJsonDocument::Compact : QJsonDocument::Indented);
	if (bytes.size() > kManifestMaxBytes) {
		return ManifestTooLargeError();
	}
	if (!file.open(QIODevice::WriteOnly)
		|| (manifest.privateFiles && !file.setPermissions(kPrivateFile))
		|| file.write(bytes) != bytes.size()
		|| !file.commit()) {
		return file.errorString();
	}
	return {};
}

QString Checksum(const QString &path, const std::atomic<bool> *cancelled) {
	auto file = QFile(path);
	if (QFileInfo(file).isSymLink() || !file.open(QIODevice::ReadOnly)) {
		return {};
	}
	auto hash = QCryptographicHash(QCryptographicHash::Sha256);
	while (!file.atEnd()) {
		if (cancelled && cancelled->load()) {
			return {};
		}
		const auto bytes = file.read(1024 * 1024);
		if (bytes.isEmpty()) {
			return {};
		}
		hash.addData(bytes);
	}
	return QString::fromLatin1(hash.result().toHex());
}

bool Complete(
		const QString &folder,
		const Entry &entry,
		const std::atomic<bool> *cancelled) {
	const auto file = QFileInfo(QDir(folder).filePath(entry.name));
	return ValidName(entry.name)
		&& entry.status == QStringLiteral("complete")
		&& file.isFile()
		&& !file.isSymLink()
		&& file.size() == entry.size
		&& entry.sha256.size() == 64
		&& Checksum(file.filePath(), cancelled) == entry.sha256;
}

QByteArray CompleteCachePayload(QByteArray bytes, qint64 size) {
	const auto prefix = QByteArrayLiteral("partial:");
	if (bytes.startsWith(prefix)) {
		bytes.remove(0, prefix.size());
	}
	return (size > 0 && bytes.size() == size) ? std::move(bytes) : QByteArray();
}

QString Copy(
		const QString &source,
		const QString &destination,
		qint64 size,
		const std::atomic<bool> &cancelled,
		const QString &expectedSha256,
		bool privateFile) {
	if (expectedSha256.isEmpty()) {
		return QStringLiteral("The reusable file has no checksum.");
	}
	if (QFileInfo::exists(destination)) {
		return QStringLiteral("Destination already exists; it was not overwritten.");
	}
	auto input = QFile(source);
	auto output = QSaveFile(destination);
	if (!input.open(QIODevice::ReadOnly) || input.size() != size) {
		return QStringLiteral("The reusable file is missing or incomplete.");
	}
	if (!output.open(QIODevice::WriteOnly)
		|| (privateFile && !output.setPermissions(kPrivateFile))) {
		return output.errorString();
	}
	auto copied = qint64(0);
	auto hash = QCryptographicHash(QCryptographicHash::Sha256);
	while (copied < size && !cancelled.load()) {
		const auto bytes = input.read(1024 * 1024);
		if (bytes.isEmpty()) {
			return QStringLiteral("Could not read the complete source file.");
		}
		if (output.write(bytes) != bytes.size()) {
			return output.errorString();
		}
		copied += bytes.size();
		hash.addData(bytes);
	}
	if (cancelled.load()) {
		return QStringLiteral("Cancelled");
	}
	if (QString::fromLatin1(hash.result().toHex()) != expectedSha256) {
		return QStringLiteral("The source video changed while copying.");
	}
	if (copied != size || !output.commit()) {
		return QStringLiteral("Could not commit the complete video.");
	}
	return {};
}

QString Publish(
		const QString &partial,
		const QString &destination,
		qint64 size,
		bool privateFile) {
	const auto info = QFileInfo(partial);
	if (!info.isFile() || info.isSymLink() || info.size() != size) {
		return QStringLiteral("The downloaded file is incomplete.");
	}
	if (QFileInfo::exists(destination)) {
		return QStringLiteral("Destination already exists; it was not overwritten.");
	}
	if ((privateFile && !QFile::setPermissions(partial, kPrivateFile))
		|| !QFile::rename(partial, destination)) {
		return QStringLiteral("Could not publish the downloaded file.");
	}
	return {};
}

} // namespace Export::VideoFiles
