#include "export/export_json_file.h"

#include <QtCore/QFile>
#include <utility>

#ifdef Q_OS_WIN
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <cstdint>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif // Q_OS_WIN

namespace Export {

JsonFileResult ReadJsonFile(const QString &path, qint64 limit) {
	using Status = JsonFileResult::Status;
	if (path.contains(QChar(u'\0'))) {
		return { Status::Unreadable };
	}
#ifdef Q_OS_WIN
	using namespace Qt::StringLiterals;
	auto native = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
	if (native.startsWith(uR"(\\.\)"_s)) {
		return { Status::NotRegular };
	}
	if (!native.startsWith(uR"(\\?\)"_s)) {
		native = native.startsWith(uR"(\\)"_s)
			? uR"(\\?\UNC\)"_s + native.mid(2)
			: uR"(\\?\)"_s + native;
	}
	const auto name = reinterpret_cast<LPCWSTR>(native.utf16());
	constexpr auto excluded = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT;
	const auto attributes = GetFileAttributesW(name);
	if (attributes == INVALID_FILE_ATTRIBUTES) {
		const auto error = GetLastError();
		return { (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
			? Status::Missing : Status::Unreadable };
	}
	if (attributes & excluded) {
		return { Status::NotRegular };
	}
	const auto handle = CreateFileW(name, GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return { Status::Unreadable };
	}
	auto info = BY_HANDLE_FILE_INFORMATION{};
	if (GetFileType(handle) != FILE_TYPE_DISK
		|| !GetFileInformationByHandle(handle, &info)
		|| (info.dwFileAttributes & excluded)) {
		CloseHandle(handle);
		return { Status::NotRegular };
	}
	const auto fd = ::_open_osfhandle(
		reinterpret_cast<std::intptr_t>(handle), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
	if (fd < 0) {
		CloseHandle(handle);
		return { Status::Unreadable };
	}
#else
	const auto name = QFile::encodeName(path);
	struct stat info = {};
	if (::lstat(name.constData(), &info) != 0) {
		return { (errno == ENOENT) ? Status::Missing : Status::Unreadable };
	}
	if (!S_ISREG(info.st_mode)) {
		return { Status::NotRegular };
	}
	if (info.st_size > limit) {
		return { Status::TooLarge };
	}
	// A FIFO swapped in after lstat must not block before fstat can reject it.
	const auto fd = ::open(name.constData(),
		O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
	if (fd < 0) {
		return { Status::Unreadable };
	}
	const auto checked = ::fstat(fd, &info) == 0;
	if (!checked || !S_ISREG(info.st_mode)) {
		::close(fd);
		return { checked ? Status::NotRegular : Status::Unreadable };
	}
#endif // Q_OS_WIN
	auto file = QFile();
	if (!file.open(fd, QIODevice::ReadOnly | QIODevice::Unbuffered, QFile::AutoCloseHandle)) {
#ifdef Q_OS_WIN
		::_close(fd);
#else
		::close(fd);
#endif // Q_OS_WIN
		return { Status::Unreadable };
	}
	if (file.size() > limit) {
		return { Status::TooLarge };
	}
	auto bytes = file.read(limit + 1);
	if (file.error() != QFileDevice::NoError) {
		return { Status::Unreadable };
	}
	return (bytes.size() > limit)
		? JsonFileResult{ Status::TooLarge }
		: JsonFileResult{ Status::Read, std::move(bytes) };
}

} // namespace Export
