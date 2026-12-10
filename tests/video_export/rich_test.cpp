#include "export/export_video_rich.h"

#include <cstdlib>
#include <iostream>

using namespace Export::VideoRich;

namespace {

void Check(bool ok, const char *message) {
	if (!ok) {
		std::cerr << message << '\n';
		std::exit(1);
	}
}

} // namespace

int main() {
	const auto valid = Select({
		{ 42, Kind::Other }, { 101, Kind::Video }, { 102, Kind::Video },
	}, {
		{ 42 }, { 101, true }, { 101, true },
	});
	Check(valid.videos == QList<qsizetype>{ 1, 2 } && !valid.unavailable,
		"keep video documents, including ones without video blocks, once per message and document");

	const auto missing = Select({ { 101, Kind::Video }, { 102 } }, {
		{ 102, true }, { 102, true }, { 103, true }, { 104 },
	});
	Check(missing.videos == QList<qsizetype>{ 0 } && missing.unavailable == 3,
		"missing and empty documents prevent a complete scan without hiding valid videos");

	const auto ambiguous = Select({
		{ 42, Kind::Other }, { 101, Kind::Video }, { 101, Kind::Other },
		{ 102, Kind::Video }, { 102, Kind::Video }, { 0, Kind::Video },
		{ 103, Kind::Video },
	}, {
		{ 42, true }, { 0, true },
	});
	Check(ambiguous.videos == QList<qsizetype>{ 6 } && ambiguous.unavailable == 4,
		"conflicting, duplicate or invalid IDs cannot identify a video");
}
