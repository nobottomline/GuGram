#pragma once

namespace Export {

template <typename ExtendedMedia, typename Scan, typename Unavailable>
void ScanExtendedMedia(const ExtendedMedia &media, Scan scan, Unavailable unavailable) {
	media.match([&](const auto &data) {
		if constexpr (requires { data.vmedia(); }) {
			scan(data.vmedia());
		} else {
			unavailable();
		}
	});
}

} // namespace Export
