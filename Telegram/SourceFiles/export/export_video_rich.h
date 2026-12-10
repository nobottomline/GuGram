#pragma once

#include <QtCore/QList>
#include <QtCore/QStringList>

namespace Export::VideoRich {

enum class Kind { Other, Video, Unknown, Ambiguous };

[[nodiscard]] Kind DocumentKind(
	QStringView mime,
	const QStringList &filenames,
	bool videoAttribute,
	bool automation);

struct Document {
	quint64 id = 0;
	Kind kind = Kind::Unknown;
};

struct Reference {
	quint64 id = 0;
	bool video = false;
};

struct Selection {
	QList<qsizetype> videos;
	int unavailable = 0;
	bool ambiguousDocument = false;
};

[[nodiscard]] Selection Select(
	const QList<Document> &documents,
	const QList<Reference> &references);

} // namespace Export::VideoRich
