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
	void cloudDraftChanged(PeerId peer, int date, QString text);
	void cloudDraftSkipped(PeerId peer);

private:
	class Impl;
	std::unique_ptr<Impl> _impl;

};

} // namespace Export
