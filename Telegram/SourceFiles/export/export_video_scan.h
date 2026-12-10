#pragma once

#include "api/api_shared_history_media.h"

#include <unordered_set>

namespace Export {

class ScanMediaWatch {
public:
	void observe(Api::SharedHistoryMedia media) {
		if (!media.id || !_scanning || _changed) {
			return;
		}
		auto &set = ids(media.kind);
		_changed = set.pending.contains(media.id);
		set.scanned.insert(media.id);
	}

	void update(Api::SharedHistoryMedia media) {
		if (!media.id || _changed) {
			return;
		}
		auto &set = ids(media.kind);
		_changed = set.scanned.contains(media.id);
		if (_scanning && !_changed) {
			// The update can arrive before its message's history page.
			set.pending.insert(media.id);
		}
	}

	void finish() {
		_scanning = false;
		_pages.pending = std::unordered_set<std::uint64_t>();
		_polls.pending = std::unordered_set<std::uint64_t>();
	}

	[[nodiscard]] bool changed() const {
		return _changed;
	}

private:
	struct Ids {
		std::unordered_set<std::uint64_t> scanned;
		std::unordered_set<std::uint64_t> pending;
	};

	Ids &ids(Api::SharedHistoryMedia::Kind kind) {
		return (kind == Api::SharedHistoryMedia::Kind::WebPage) ? _pages : _polls;
	}

	Ids _pages;
	Ids _polls;
	bool _scanning = true;
	bool _changed = false;
};

} // namespace Export
