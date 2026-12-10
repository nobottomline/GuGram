#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>

namespace Export {

inline constexpr auto kJsonFileMaxBytes = 64 * 1024 * 1024;

struct JsonFileResult {
	enum class Status { Read, Missing, NotRegular, TooLarge, Unreadable };

	Status status;
	QByteArray bytes = {};
};

[[nodiscard]] JsonFileResult ReadJsonFile(
	const QString &path,
	qint64 limit = kJsonFileMaxBytes);

} // namespace Export
