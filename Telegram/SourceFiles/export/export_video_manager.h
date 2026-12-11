#pragma once

#include "base/weak_ptr.h"
#include "data/data_msg_id.h"
#include "export/export_video_status.h"

#include <optional>

namespace Main {
class Session;
} // namespace Main

class PeerData;

namespace Export {
class ScanMediaWatch;

namespace AutomationData {
class ChannelScanVersion;
struct Verdict;
} // namespace AutomationData

enum class AutomationStart { Started, Busy, ManualConflict };

enum class AutomationExport {
	Running, Complete, Changed, UnstableSnapshot,
	AccessLost, QuizIncomplete, PartialWebPage, DisplayIncomplete, RetainedPoll, MutablePoll, AmbiguousDocument, ScanFailed, WaitExpired,
	Failed, ManifestTooLarge,
};

class VideoManager final {
public:
	explicit VideoManager(not_null<Main::Session*> session);
	~VideoManager();
	void chooseFolder(not_null<PeerData*> peer);
	void show();
	[[nodiscard]] AutomationStart startAutomation(
		not_null<PeerData*> peer,
		const QString &folder,
		std::shared_ptr<ScanMediaWatch> mediaWatch,
		bool partialHistory);
	[[nodiscard]] bool automationFoundStoryAttachment(const QString &folder) const;
	[[nodiscard]] bool manualExportOwns(const QString &folder) const;
	void stopAutomation(const QString &folder);
	void setAutomationAttention(
		not_null<PeerData*> peer, const QString &folder, const QString &detail);
	[[nodiscard]] AutomationExport automationResult(
		const QString &folder,
		int &maxId,
		AutomationData::ChannelScanVersion &channelVersion,
		QString *waitFailure = nullptr) const;
	[[nodiscard]] std::optional<std::vector<FullMsgId>> recheckDisplayCoverage(
		const QString &folder,
		const AutomationData::Verdict &verdict) const;
	[[nodiscard]] VideoExportState state(not_null<PeerData*> peer) const;
	[[nodiscard]] static QString StateText(VideoExportState state);

private:
	class Impl;
	std::unique_ptr<Impl> _impl;

};

} // namespace Export
