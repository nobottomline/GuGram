#pragma once

#include <cstdint>

namespace Api {

struct SharedHistoryMedia {
	enum class Kind { WebPage, Poll };

	Kind kind = Kind::WebPage;
	std::uint64_t id = 0;
};

} // namespace Api
