#include "export/export_video_rich.h"

#include <QtCore/QMimeDatabase>
#include <QtCore/QHash>
#include <QtCore/QSet>

#include <algorithm>
#include <array>

namespace Export::VideoRich {
namespace {

constexpr auto kAmbiguousMimes = std::to_array<QStringView>({
	u"application/octet-stream",
	u"application/mp4", u"application/x-mp4", u"audio/mp4", u"audio/x-mp4",
	u"audio/m4a", u"audio/x-m4a", u"audio/x-m4b",
	u"application/quicktime", u"audio/quicktime", u"audio/x-quicktime",
	u"audio/3gp", u"audio/3gpp", u"audio/3gp2", u"audio/3gpp2",
	u"application/webm", u"audio/webm", u"audio/x-webm",
	u"application/matroska", u"application/x-matroska",
	u"audio/matroska", u"audio/x-matroska",
	u"application/ogg", u"application/x-ogg", u"audio/ogg", u"audio/x-ogg",
	u"audio/x-vorbis+ogg", u"audio/x-opus+ogg", u"audio/x-speex+ogg",
	u"application/vnd.ms-asf", u"application/x-ms-asf", u"audio/x-ms-asf",
	u"audio/x-ms-wma",
	u"application/vnd.rn-realmedia", u"application/vnd.rn-realmedia-vbr",
	u"audio/vnd.rn-realaudio", u"audio/x-pn-realaudio", u"application/mxf",
});

constexpr auto kAmbiguousExtensions = std::to_array<QStringView>({
	u"mp4", u"mpg4", u"m4v", u"m4a", u"m4b", u"m4p", u"m4r",
	u"mov", u"qt", u"3gp", u"3gpp", u"3g2", u"3gp2", u"3gpp2",
	u"webm", u"weba", u"mkv", u"mk3d", u"mka", u"mks",
	u"ogg", u"ogv", u"oga", u"ogm", u"ogx", u"opus", u"spx",
	u"asf", u"wmv", u"wma", u"rm", u"rmvb", u"ra", u"mxf",
	u"hevc", u"h264", u"h265", u"ts",
});

bool MayContainVideo(QStringView name) {
	return name.startsWith(u"video/")
		|| std::ranges::find(kAmbiguousMimes, name) != kAmbiguousMimes.end();
}

} // namespace

Kind DocumentKind(
		QStringView mime,
		const QStringList &filenames,
		bool videoAttribute,
		bool automation) {
	if (videoAttribute) {
		return Kind::Video;
	} else if (!automation) {
		return mime.startsWith(u"video/") ? Kind::Video : Kind::Other;
	}
	const auto database = QMimeDatabase();
	const auto name = mime.trimmed().toString().toLower();
	const auto type = database.mimeTypeForName(name);
	if (!type.isValid() || type.isDefault() || MayContainVideo(name) || MayContainVideo(type.name())) {
		return Kind::Ambiguous;
	}
	const auto videoFilename = [&](const QString &filename) {
		// The MIME database can omit elementary streams or map .ts to source code.
		const auto trimmed = QStringView(filename).trimmed();
		if (const auto dot = trimmed.lastIndexOf(u'.'); dot >= 0) {
			const auto suffix = trimmed.sliced(dot + 1);
			if (std::ranges::any_of(kAmbiguousExtensions, [&](QStringView extension) {
				return suffix.compare(extension, Qt::CaseInsensitive) == 0;
			})) {
				return true;
			}
		}
		// Extension matching does not access the file.
		const auto types = database.mimeTypesForFileName(trimmed.toString());
		return std::ranges::any_of(types, [](const QMimeType &type) {
			return MayContainVideo(type.name());
		});
	};
	return std::any_of(filenames.begin(), filenames.end(), videoFilename)
		? Kind::Ambiguous : Kind::Other;
}

Selection Select(
		const QList<Document> &documents,
		const QList<Reference> &references) {
	auto byId = QHash<quint64, qsizetype>();
	auto unavailable = QSet<quint64>();
	auto result = Selection();
	for (auto i = qsizetype(0); i != documents.size(); ++i) {
		const auto &entry = documents[i];
		result.ambiguousDocument |= (entry.kind == Kind::Ambiguous);
		const auto previous = byId.constFind(entry.id);
		if (entry.kind == Kind::Unknown || !entry.id
			|| (previous != byId.cend()
				&& (entry.kind == Kind::Video || documents[*previous].kind == Kind::Video))) {
			unavailable.insert(entry.id);
		}
		byId.insert(entry.id, i);
	}
	for (const auto &reference : references) {
		const auto entry = byId.constFind(reference.id);
		if (entry == byId.cend()
			|| (reference.video && documents[*entry].kind != Kind::Video)) {
			unavailable.insert(reference.id);
		}
	}
	result.unavailable = int(unavailable.size());
	for (auto i = qsizetype(0); i != documents.size(); ++i) {
		const auto &entry = documents[i];
		if (entry.kind == Kind::Video && !unavailable.contains(entry.id)) {
			result.videos.push_back(i);
		}
	}
	return result;
}

} // namespace Export::VideoRich
