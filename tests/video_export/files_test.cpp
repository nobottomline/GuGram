#include "export/export_video_files.h"
#include "export/export_json_file.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonArray>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTextStream>
#include <cstdlib>

using namespace Export::VideoFiles;

namespace {

void Require(bool value, const char *message) {
	if (!value) {
		QTextStream(stderr) << message << '\n';
		std::exit(1);
	}
}

void Put(const QString &path, const QByteArray &bytes) {
	auto file = QFile(path);
	Require(file.open(QIODevice::WriteOnly), "open fixture");
	Require(file.write(bytes) == bytes.size(), "write fixture");
}

QByteArray Get(const QString &path) {
	auto file = QFile(path);
	Require(file.open(QIODevice::ReadOnly), "read fixture");
	return file.readAll();
}

void TestScanStats(const QString &folder, Manifest manifest) {
	manifest.scanStats = {
		{
			.historyPages = 3,
			.messagesScanned = 75,
			.empty = 1,
			.service = 2,
			.noMedia = 3,
			.documentVideoAttribute = 4,
			.documentVideoMime = 5,
			.documentOther = 6,
			.photo = 7,
			.webpage = 8,
			.paidMedia = 9,
			.poll = 10,
			.unsupported = 11,
			.other = 9,
			.richMessage = 12,
			.webpageWithEmbed = 7,
			.webpageVideoPreviewWithoutDocument = 6,
			.messageNoForwards = 14,
			.retainedDeletedVideoMessages = 2,
			.requiresBypass = true,
		},
		{ .historyPages = 1, .bypassEnabled = true },
	};
	Require(Write(folder, manifest).isEmpty(), "write scan statistics");
	const auto readStats = [&] {
		const auto bytes = Get(QDir(folder).filePath("video-export.json"));
		return QJsonDocument::fromJson(bytes).object().value("scan_stats").toObject();
	};
	const auto stats = readStats();
	const auto sources = stats.value("sources").toArray();
	Require(stats.size() == 2 && stats.value("history_pages").toInt() == 4
		&& sources.size() == 2, "report total and per-source stats in scan order");
	const auto first = sources[0].toObject();
	const auto second = sources[1].toObject();
	Require(first == QJsonObject{
		{ "history_pages", 3 },
		{ "messages_scanned", 75 },
		{ "empty", 1 },
		{ "service", 2 },
		{ "no_media", 3 },
		{ "document_video_attribute", 4 },
		{ "document_video_mime", 5 },
		{ "document_other", 6 },
		{ "photo", 7 },
		{ "webpage", 8 },
		{ "paid_media", 9 },
		{ "poll", 10 },
		{ "unsupported", 11 },
		{ "other", 9 },
		{ "rich_message", 12 },
		{ "webpage_with_embed", 7 },
		{ "webpage_video_preview_without_document", 6 },
		{ "message_noforwards", 14 },
		{ "retained_deleted_video_messages", 2 },
		{ "requires_bypass", true },
		{ "bypass_enabled", false },
	}, "stats contain only aggregate counters and flags");
	Require(second.value("history_pages").toInt() == 1
		&& second.value("messages_scanned").toInt(-1) == 0
		&& second.value("retained_deleted_video_messages").toInt(-1) == 0
		&& second.value("bypass_enabled").toBool(), "count the final empty history page");
	auto restored = Manifest{ manifest.account, manifest.peer, manifest.title, manifest.state };
	Require(Read(folder, restored).isEmpty() && Write(folder, restored).isEmpty()
		&& readStats() == stats, "scan statistics roundtrip without changing coverage fields");
}

} // namespace

int main(int argc, char **argv) {
	auto app = QCoreApplication(argc, argv);
	auto temporary = QTemporaryDir();
	Require(temporary.isValid(), "temporary folder");
	const auto folder = temporary.path();
	const auto path = [&](const QString &name) { return QDir(folder).filePath(name); };
	using Export::ReadJsonFile;
	using ReadStatus = Export::JsonFileResult::Status;
	const auto json = path("sample.json");
	Require(ReadJsonFile(json).status == ReadStatus::Missing, "distinguish a missing JSON file");
	Put(json, "{}");
	const auto readJson = ReadJsonFile(json, 2);
	Require(readJson.status == ReadStatus::Read && readJson.bytes == "{}", "read JSON at the byte limit");
	Require(ReadJsonFile(json, 1).status == ReadStatus::TooLarge, "reject JSON over the byte limit");
	Require(ReadJsonFile(folder).status == ReadStatus::NotRegular, "reject a directory");
#ifdef Q_OS_UNIX
	const auto jsonLink = path("sample-link.json");
	Require(QFile::link(json, jsonLink) && ReadJsonFile(jsonLink).status == ReadStatus::NotRegular,
		"reject a symlink even if it points to valid JSON");
	Require(ReadJsonFile("/dev/null").status == ReadStatus::NotRegular, "reject a device");
#endif // Q_OS_UNIX
	auto entry = Entry{
		"123", "456", "18446744073709551615", "", 3, "complete",
	};
	entry.name = FileName(entry, "../../unsafe\\name:.mp4");
	Require(!entry.name.contains('/') && !entry.name.contains('\\'), "sanitize remote names");
	Require(!entry.name.contains(':'), "portable remote names");
	const auto longName = FileName(entry, QString(150, QChar(0x4e00)) + ".mkv");
	Require(longName.toUtf8().size() < 210, "leave space for atomic temporary filenames");
	Require(longName.endsWith(".mkv"), "preserve container extension after truncation");
	auto repeated = entry;
	repeated.message = "457";
	Require(FileName(repeated, "../../unsafe\\name:.mp4") != entry.name, "keep duplicate occurrences");
	auto manifest = Manifest{ "account", "123", "Chat", "complete", true };
	manifest.entries.insert(Key(entry), entry);
	Require(Write(folder, manifest).isEmpty(), "write manifest");
	Require(!Complete(folder, entry), "receipt before publish is incomplete");
	const auto partial = path("partial");
	const auto destination = path(entry.name);
	Put(partial, "abc");
	entry.sha256 = Checksum(partial);
	manifest.entries[Key(entry)] = entry;
	Require(Write(folder, manifest).isEmpty(), "persist receipt before publishing");
	Require(Publish(partial, destination, 3).isEmpty(), "publish complete download");
	Require(!QFile::exists(partial) && Complete(folder, entry), "atomic publication and receipt");
	auto read = Manifest{ "account", "123" };
	Require(Read(folder, read).isEmpty(), "resume manifest");
	Require(read.scanStats.isEmpty(), "old manifests may omit scan stats");
	Require(read.entries[Key(entry)].document == entry.document, "64-bit document identity roundtrip");
	Require(!read.entries[Key(entry)].retained, "legacy receipts default to an ordinary occurrence");
	Require(Complete(folder, read.entries[Key(entry)]), "recover crash after publish before UI update");
	auto otherAccount = Manifest{ "other", "123" };
	Require(!Read(folder, otherAccount).isEmpty(), "reject wrong account");
	auto otherChat = Manifest{ "account", "999" };
	Require(!Read(folder, otherChat).isEmpty(), "reject wrong chat");
	Put(destination, "abd");
	Require(!Complete(folder, entry), "detect same-size corruption");
	Put(destination, "ab");
	Require(!Complete(folder, entry), "detect truncated file");
	Put(destination, "abc");
	auto cancelled = std::atomic<bool>(false);
	auto automated = Manifest{ "account", "123" };
	automated.privateFiles = true;
	Require(Read(folder, automated).isEmpty(), "read older manifest before retry");
	Require(!automated.telegramDownloadsOnly && !Complete(folder, automated.entries[Key(entry)]),
		"a manual or legacy hash does not let an automated job reuse a file");
	manifest.privateFiles = manifest.telegramDownloadsOnly = true;
	manifest.entries[Key(entry)].retained = true;
	Require(Write(folder, manifest).isEmpty() && Read(folder, automated).isEmpty(),
		"roundtrip the Telegram-only manifest");
	Require(automated.telegramDownloadsOnly && automated.entries[Key(entry)].retained
		&& Complete(folder, automated.entries[Key(entry)]),
		"retained provenance roundtrips without changing identity or receipt verification");
	Put(destination, "abd");
	Require(!Complete(folder, automated.entries[Key(entry)]), "reject a changed automated download");
	Put(destination, "abc");
	const auto copy = path("copy.mp4");
	Require(Copy(destination, copy, 3, cancelled, entry.sha256).isEmpty(), "copy duplicate to separate file");
	Require(Get(copy) == "abc", "duplicate bytes preserved");
	Require(!Copy(destination, copy, 3, cancelled, entry.sha256).isEmpty(), "never overwrite destination");
	Require(Get(copy) == "abc", "collision leaves destination intact");
	const auto unverified = path("unverified.mp4");
	Put(destination, "abd");
	Require(!Copy(destination, unverified, 3, cancelled, {}).isEmpty(), "never copy a same-size file without a known hash");
	Require(!Copy(destination, unverified, 3, cancelled, entry.sha256).isEmpty(), "reject a saved file edited without changing its size");
	Require(!QFile::exists(unverified), "discard unverified copies before commit");
	Put(destination, "abc");
	cancelled.store(true);
	const auto aborted = path("aborted.mp4");
	Require(!Copy(destination, aborted, 3, cancelled, entry.sha256).isEmpty(), "cancel copy");
	Require(!QFile::exists(aborted), "cancel leaves no final file");
	cancelled.store(false);
	Require(!Copy(destination, aborted, 4, cancelled, entry.sha256).isEmpty(), "reject wrong source size");
	Require(CompleteCachePayload("abc", 3) == "abc"
		&& CompleteCachePayload("partial:abc", 3) == "abc",
		"accept only the complete document bytes, stripping the cache marker");
	Require(CompleteCachePayload({}, 3).isEmpty()
		&& CompleteCachePayload("partial:ab", 3).isEmpty()
		&& CompleteCachePayload("abcx", 3).isEmpty()
		&& CompleteCachePayload("partial:a", 9).isEmpty()
		&& CompleteCachePayload("partial:", 0).isEmpty(),
		"missing, empty or incorrectly sized cache data cannot complete the video");
	Put(partial, "ab");
	Require(!Publish(partial, aborted, 3).isEmpty(), "reject incomplete network file");
	Require(!QFile::exists(aborted), "incomplete file is not published");
	Put(partial, "xyz");
	Require(!Publish(partial, copy, 3).isEmpty(), "publish never replaces user file");
	Require(Get(copy) == "abc", "failed publish preserves user file");
	const auto link = path("symlink");
	Require(QFile::link(destination, link), "create symlink fixture");
	auto linked = entry;
	linked.name = "symlink";
	Require(!Complete(folder, linked), "reject symbolic link completion");
	Require(Checksum(link).isEmpty(), "do not hash symlink targets");
	auto malicious = entry;
	malicious.name = "../outside";
	manifest.entries[Key(entry)] = malicious;
	Require(Write(folder, manifest).isEmpty(), "write traversal fixture");
	read.entries.clear();
	Require(!Read(folder, read).isEmpty(), "reject manifest path traversal");
	malicious.name = "C:outside";
	manifest.entries[Key(entry)] = malicious;
	Require(Write(folder, manifest).isEmpty(), "write drive fixture");
	Require(!Read(folder, read).isEmpty(), "reject Windows drive-relative paths");
	const auto manifestPath = path("video-export.json");
	Put(manifestPath, "invalid json");
	Require(!Read(folder, read).isEmpty(), "reject corrupt manifest");
	{
		auto oversized = QFile(manifestPath);
		Require(oversized.open(QIODevice::ReadWrite)
			&& oversized.resize(kManifestMaxBytes + 1), "create oversize fixture");
	}
	Require(Read(folder, read) == ManifestTooLargeError(), "reject oversize read");
	Put(manifestPath, "prior manifest");
	manifest.title = QString(kManifestMaxBytes, 'a');
	Require(Write(folder, manifest) == ManifestTooLargeError(), "reject oversize write");
	Require(Get(manifestPath) == "prior manifest", "oversize write preserves the prior manifest");
	manifest.title = "Chat";
	manifest.entries.clear();
	TestScanStats(folder, manifest);
	QTextStream(stdout) << "Video export file integrity, crash recovery, duplicates, cancellation and collision checks passed.\n";
}
