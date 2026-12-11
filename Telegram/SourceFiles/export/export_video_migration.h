#pragma once

#include <cstdint>
#include <optional>

namespace Export {

[[nodiscard]] std::optional<std::uint64_t> ReadVideoMigration(
		const auto &full,
		std::uint64_t channelId) {
	if (full.vid().v != channelId) {
		return std::nullopt;
	}
	if constexpr (requires { full.vmigrated_from_chat_id(); }) {
		return full.vmigrated_from_chat_id().value_or_empty();
	}
	return 0;
}

} // namespace Export
