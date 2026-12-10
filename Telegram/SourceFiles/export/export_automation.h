#pragma once

#include "data/data_peer_id.h"

namespace Main {
class Session;
} // namespace Main

namespace Export {

class VideoManager;

class Automation final {
public:
	Automation(not_null<Main::Session*> session, VideoManager &manager);
	~Automation();

	void accountUpdateGap();
	[[nodiscard]] static bool IsStatusDraft(const MTPDdraftMessage &draft);
	void cloudDraftCleared(PeerId peer, int date);
	void cloudDraftChanged(PeerId peer, const MTPDdraftMessage &draft);
	void cloudDraftSkipped(PeerId peer);

private:
	class Impl;
	std::unique_ptr<Impl> _impl;

};

} // namespace Export
