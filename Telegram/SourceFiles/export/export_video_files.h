#pragma once

#include "export/export_json_file.h"

#include <QtCore/QString>
#include <QtCore/QJsonObject>
#include <QtCore/QMap>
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
QString Copy(
	const QString &source,
	const QString &destination,
	qint64 size,
	const std::atomic<bool> &cancelled,
	const QString &expectedSha256 = {},
	bool privateFile = false);
QString Publish(
	const QString &partial,
	const QString &destination,
	qint64 size,
	bool privateFile = false);

} // namespace Export::VideoFiles
