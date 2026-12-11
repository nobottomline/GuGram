#pragma once

#include "export/export_json_file.h"

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QJsonObject>
#include <QtCore/QMap>
#include <QtCore/QList>
#include <atomic>

namespace Export::VideoFiles {

inline constexpr auto kManifestMaxBytes = kJsonFileMaxBytes;

struct Entry {
	QString peer;
	QString message;
	QString document;
	QString name;
	qint64 size = 0;
	QString status;
	QString error;
	QString sha256;
	bool retained = false;
};

struct ScanSourceStats {
	qint64 historyPages = 0;
	qint64 messagesScanned = 0;
	qint64 empty = 0;
	qint64 service = 0;
	qint64 noMedia = 0;
	qint64 documentVideoAttribute = 0;
	qint64 documentVideoMime = 0;
	qint64 documentOther = 0;
	qint64 photo = 0;
	qint64 webpage = 0;
	qint64 paidMedia = 0;
	qint64 poll = 0;
	qint64 unsupported = 0;
	qint64 other = 0;
	qint64 richMessage = 0;
	qint64 webpageWithEmbed = 0;
	qint64 webpageVideoPreviewWithoutDocument = 0;
	qint64 messageNoForwards = 0;
	qint64 retainedDeletedVideoMessages = 0;
	bool requiresBypass = false;
	bool bypassEnabled = false;
};

struct Manifest {
	QString account;
	QString peer;
	QString title;
	QString state;
	bool scanComplete = false;
	int unavailable = 0;
	QMap<QString, Entry> entries;
	bool privateFiles = false;
	bool telegramDownloadsOnly = false;
	QList<ScanSourceStats> scanStats;
};

QString Key(const Entry &entry);
QString FileName(const Entry &entry, const QString &original);
QString SafeName(QString name);
QString ChatFolder(
	const QString &parent,
	const QString &account,
	const QString &peer,
	const QString &title);
QString ManifestTooLargeError();
QString Read(const QString &folder, Manifest &manifest);
QString Write(const QString &folder, const Manifest &manifest);
bool Complete(
	const QString &folder,
	const Entry &entry,
	const std::atomic<bool> *cancelled = nullptr);
QString Checksum(const QString &path, const std::atomic<bool> *cancelled = nullptr);
[[nodiscard]] QByteArray CompleteCachePayload(QByteArray bytes, qint64 size);
QString Copy(
	const QString &source,
	const QString &destination,
	qint64 size,
	const std::atomic<bool> &cancelled,
	const QString &expectedSha256,
	bool privateFile = false);
QString Publish(
	const QString &partial,
	const QString &destination,
	qint64 size,
	bool privateFile = false);

} // namespace Export::VideoFiles
