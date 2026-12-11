#include "export/export_automation.h"

#include "apiwrap.h"
#include "api/api_updates.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_drafts.h"
#include "data/data_session.h"
#include "data/data_types.h"
#include "data/data_user.h"
#include "export/export_automation_disk.h"
#include "export/export_video_manager.h"
#include "export/export_video_scan.h"
#include "history/history.h"
#include "history/history_item.h"
#include "iv/editor/iv_editor_session.h"
#include "main/main_account.h"
#include "main/main_session.h"
#include "mtproto/details/mtproto_one_shot_request.h"
#include "mtproto/sender.h"
#include "storage/storage_account.h"

#include <QtCore/QDateTime>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtCore/QUuid>

#include <atomic>
#include <chrono>
#include <mutex>
#include <limits>
#include <utility>

namespace Export {
namespace {

using namespace AutomationData;
using AutomationDisk::ManifestIssue;
using AutomationDisk::Store;
using DeleteResult = ApiWrap::ConversationDeleteResult;
using DeleteStep = ApiWrap::ConversationDeleteStep;
using MTP::details::OneShotRequest;
using MTP::details::ReadSuspendAwareTime;

struct ArmedDeletion {
	Verdict verdict;
	QByteArray verdictBytes;
};

struct RpcDeadline {
	qint64 at = 0;
	Fn<void(const MTP::Error&)> fail;
};

constexpr auto kStatusDraftReadbackLimit = qint64(8'000);

constexpr auto kFileDeadline = qint64(600'000);
constexpr auto kFileWorkers = 3;

struct FileWork {
	// The polling worker attributes expensive reads to the job it is reading.
	// Account-wide mutations happen before it sets a job and cannot overlap.
	std::mutex mutex;
	std::optional<Job> job;
	WaitReason reason = WaitReason::JobFile;
	qint64 deadline = 0;
	std::atomic<bool> expired = false;
	QString stalledPeer;
	bool savingOutcome = false;
};

struct FileFailure {
	Job job;
	WaitReason reason;
};

struct Observation {
	QMap<QString, Job> jobs;
	QMap<QString, Verdict> verdicts;
	QSet<QString> covered;
	QMap<QString, ManifestIssue> manifestIssues;
	QVector<AutomationDisk::PendingRequest> requests;
	QVector<std::pair<QString, int>> drafts;
};

struct ExportRun {
	qint64 acceptedAt = 0;
	QString folder;
	State phase = State::Attention;
	bool started = false;
	std::optional<int> rescanMaxId;
	ChannelScanVersion channelVersion;
	bool watchingHistory = false;
	bool historyChanged = false;
	std::shared_ptr<ScanMediaWatch> mediaWatch;
	bool pendingPartial = false;
	bool deleted = false;
	bool deleteFailed = false;
	bool displayCleanupFailed = false;
	bool accessLost = false;
	bool rightsRefreshed = false;
	mtpRequestId rightsRequest = 0;
	bool groupHistoryDeleted = false;
	mtpRequestId deleteRequest = 0;
	qint64 deleteResponseDeadline = 0;
	qint64 nextDelete = 0;
	DeletionRecovery recovery;
	DeletionConfirmation confirmation;
	RequestIntakeGrace requestGrace;
	std::optional<ArmedDeletion> preparedVerdict;
	JobWaits waits;
	RetryBudget rightsRetry;
	RetryBudget headRetry;
	RetryBudget stateRetry;
	RetryBudget outcomeWriteRetry;
	RetryBackoff finalWriteRetry;
	RetryBudget confirmationWriteRetry;
	RetryBudget transitionRetry;
	RetryBudget accountSyncRetry;
	RetryBudget channelSyncRetry;
	std::optional<Job> pendingAttention;
	std::optional<Job> pendingLeave;
	int confirmations = 0;
	std::optional<WaitReason> failedWait;

	bool savingState() const {
		return pendingAttention || pendingLeave;
	}

	void watchHistory() {
		if (!watchingHistory) {
			watchingHistory = true;
			mediaWatch = std::make_shared<ScanMediaWatch>();
		}
	}

	[[nodiscard]] bool rescanChanged() const {
		return historyChanged || (mediaWatch && mediaWatch->changed());
	}

	void interruptDeletion() {
		rescanMaxId.reset();
		rightsRefreshed = false;
		confirmation = {};
		preparedVerdict.reset();
	}
};

bool RecoveringDeletion(const Job &job, const ExportRun *run) {
	return job.state == State::Deleting && job.deleteMaxId
		&& (!run || run->acceptedAt != job.acceptedAt || !run->rescanMaxId);
}

bool AwaitingDeletionOutcome(const ExportRun &run) {
	return run.deleteRequest || run.deleted || run.pendingPartial
		|| run.groupHistoryDeleted || run.deleteFailed || run.displayCleanupFailed;
}

bool DeletionFinished(const ExportRun &run) {
	return run.deleted || run.groupHistoryDeleted;
}

bool DeletionFinished(const Job &job, const ExportRun *run) {
	return job.state == State::Deleting
		&& (job.groupDeletion == GroupDeletion::HistoryDeleted
			|| (run && run->acceptedAt == job.acceptedAt && DeletionFinished(*run)));
}

struct PeerLookup {
	mtpRequestId request = 0;
	RetryCycle retry;
	bool directAnswered = false;
	bool inaccessible = false;
};

using DraftKey = std::pair<PeerId, int>;

struct DraftObservation {
	qint64 retryAt = 0;
	bool stored = false;
	DraftVersion version;
};

struct DraftReread {
	int revision = 0;
	qint64 retryAt = 0;
	RetryBudget retry;
};

struct StatusDraftWrite {
	uint64 serial = 0;
	QString text;
	std::shared_ptr<OneShotRequest> dispatch;
	qint64 responseDeadline = 0;
	mtpRequestId request = 0;
	mtpRequestId read = 0;
};

struct StatusDraftWatch {
	Job job;
	std::optional<StatusDraftRecord> record;
	std::optional<StatusDraftWrite> write;
	qint64 nextCheck = 0;
	std::optional<DraftVersion> observed;
	bool dirty = false;
	qint64 saveRetryAt = 0;
};

struct StatusDraftAttempt {
	QString peer;
	QString text;
	State state = State::Exporting;
	StatusDraftPermission permission;
};

template <typename Field>
QByteArray DraftFieldBytes(const Field &field) {
	if (!field) {
		return {};
	}
	auto buffer = mtpBuffer();
	field->write(buffer);
	return QByteArray(reinterpret_cast<const char*>(buffer.constData()),
		buffer.size() * sizeof(mtpPrime));
}

DraftSnapshot Snapshot(const MTPDdraftMessage &draft) {
	return {
		{
			.text = qs(draft.vmessage()),
			.entities = DraftFieldBytes(draft.ventities()),
			.reply = DraftFieldBytes(draft.vreply_to()),
			.media = DraftFieldBytes(draft.vmedia()),
			.noWebpage = draft.is_no_webpage(),
			.invertMedia = draft.is_invert_media(),
			.effect = draft.veffect() ? std::optional<qint64>(draft.veffect()->v) : std::nullopt,
			.suggestedPost = DraftFieldBytes(draft.vsuggested_post()),
			.richMessage = DraftFieldBytes(draft.vrich_message()),
		},
		draft.vdate().v,
	};
}

std::optional<DraftSnapshot> DialogDraft(
		const MTPmessages_PeerDialogs &result,
		PeerId peer) {
	for (const auto &dialog : result.c_messages_peerDialogs().vdialogs().v) {
		if (dialog.type() != mtpc_dialog || peerFromMTP(dialog.c_dialog().vpeer()) != peer) {
			continue;
		}
		const auto draft = dialog.c_dialog().vdraft();
		if (!draft) {
			return DraftSnapshot();
		} else if (draft->type() == mtpc_draftMessageEmpty) {
			return DraftSnapshot{ {}, draft->c_draftMessageEmpty().vdate().value_or_empty() };
		} else if (draft->type() == mtpc_draftMessage) {
			return Snapshot(draft->c_draftMessage());
		}
	}
	return std::nullopt;
}

template <typename LocalDraft>
bool SameComposerDraft(const LocalDraft &local, const Data::Draft &cloud) {
	return local.textWithTags == cloud.textWithTags && local.reply == cloud.reply
		&& local.suggest == cloud.suggest && local.webpage == cloud.webpage;
}

bool LocalInputUnsynced(not_null<PeerData*> peer) {
	auto &session = peer->session();
	auto &local = session.local();
	const auto id = peer->id;
	const auto history = session.data().historyLoaded(id);
	if (local.hasUnreadDraft(id)
		|| Iv::Editor::IsComposeBoxOpen(&session, id, 0, 0)) {
		return true;
	} else if (!history) {
		return false;
	} else if (history->savingCloudDraft(0, 0) || history->localEditDraft(0, 0)
		|| local.draftFromSource(history, Data::DraftKey::LocalEdit(0, 0))) {
		return true;
	}
	const auto cloud = history->composerCloudDraft();
	const auto draft = history->localDraft(0, 0);
	const auto empty = Data::Draft();
	const auto &synced = cloud ? *cloud : empty;
	if (const auto live = local.draftFromSource(history, Data::DraftKey::Local(0, 0))) {
		return !SameComposerDraft(*live, synced);
	}
	return !SameComposerDraft(draft ? *draft : empty, synced)
		|| ((draft && draft->hasRichMessage()) && !Data::DraftsAreEqual(draft, cloud));
}

QString PeerString(PeerId peer) {
	return QString::number(peer.value);
}

PeerId ParsePeer(const QString &peer) {
	const auto id = PeerId(peer.toULongLong());
	return (peerIsUser(id) || peerIsChat(id) || peerIsChannel(id))
		? id : PeerId();
}

qint64 Now() {
	return QDateTime::currentMSecsSinceEpoch();
}

qint64 MonotonicNow() {
	using namespace std::chrono;
	return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

StatusDraftReadContext StatusReadContext(not_null<Main::Session*> session) {
	const auto [now, suspended] = ReadSuspendAwareTime();
	return { now, suspended, MTP::details::pauseGeneration(), session->mtp().connectionGeneration() };
}

qint64 FloodDelay(const MTP::Error &error) {
	const auto type = error.type();
	return (type.startsWith(u"FLOOD_WAIT_"_q)
		|| type.startsWith(u"FLOOD_PREMIUM_WAIT_"_q))
		? std::max(1LL, type.section('_', -1).toLongLong()) * 1000
		: 0;
}

SavedMessage ParseSaved(const MTPDmessage &data, PeerId self) {
	auto result = SavedMessage{ data.vid().v };
	const auto peer = peerFromMTP(data.vpeer_id());
	if (peer != self) {
		return result;
	}
	const auto sender = data.vfrom_id();
	result.authoredBySelf = IsOwnSavedMessage(
		self.value,
		peer.value,
		sender ? std::make_optional<quint64>(peerFromMTP(*sender).value) : std::nullopt,
		bool(data.vguestchat_via_from()));
	const auto forward = data.vfwd_from();
	result.forwarded = bool(forward);
	if (forward && forward->type() == mtpc_messageFwdHeader) {
		if (const auto source = forward->c_messageFwdHeader().vsaved_from_peer()) {
			result.source = PeerString(peerFromMTP(*source));
		}
	}
	if (const auto reply = data.vreply_to(); reply && reply->type() == mtpc_messageReplyHeader) {
		const auto &header = reply->c_messageReplyHeader();
		const auto peer = header.vreply_to_peer_id();
		if (!header.is_reply_to_scheduled() && !header.is_reply_to_ephemeral()
			&& (!peer || peerFromMTP(*peer) == self)) {
			result.replyTo = header.vreply_to_msg_id().value_or_empty();
			result.text = qs(data.vmessage());
		}
	}
	return result;
}

bool IsInaccessible(const MTP::Error &error) {
	return error.type() == u"CHANNEL_PRIVATE"_q
		|| error.type() == u"USER_NOT_PARTICIPANT"_q;
}

bool IsPeerLookupMiss(const MTP::Error &error) {
	const auto type = error.type();
	return IsInaccessible(error) || type == u"PEER_ID_INVALID"_q
		|| type == u"USER_ID_INVALID"_q || type == u"CHAT_ID_INVALID"_q
		|| type == u"CHANNEL_INVALID"_q;
}

bool ChannelUpdatesReady(const ChannelData *channel) {
	return !channel || (!channel->ptsRequesting() && !channel->ptsWaitingForSkipped());
}

bool Protected(PeerData *peer) {
	const auto chat = peer->asChat();
	const auto channel = peer->asChannel();
	return peer->isSelf() || (chat && chat->amCreator()) || (channel && channel->amCreator());
}

} // namespace

class Automation::Impl final : public base::has_weak_ptr {
public:
	Impl(not_null<Main::Session*> session, VideoManager &manager);
	~Impl();
	void accountUpdateGap();
	void cloudDraftChanged(PeerId peer, const MTPDdraftMessage &draft);
	void cloudDraftCleared(PeerId peer, int date);
	void cloudDraftSkipped(PeerId peer);

private:
	template <typename Do, typename Done>
	void work(Do action, Done done, const Job *job = nullptr, bool savingOutcome = false);
	void checkFileDeadline(qint64 now);
	template <typename Request, typename Done, typename Fail>
	mtpRequestId sendRpc(
		Request request,
		Done done,
		Fail fail,
		qint64 timeout = 60'000);
	bool completeRpc(mtpRequestId id);
	void cancelRpc(mtpRequestId id);
	void expireRpcs(qint64 now);
	void expireDeletionRequests(qint64 now);
	void poll();
	void refreshConfig();
	void activate(std::optional<Config> config, int revision, SavedCursor cursor);
	void stop();
	[[nodiscard]] Store store() const;
	[[nodiscard]] QString fullFolder(const Job &job) const;
	void process(const Observation &observed);
	bool processDeletionBlockers(const Observation &observed);
	[[nodiscard]] bool blocksCommand(const Observation &observed, const QString &key) const;
	void persistDraft(DraftKey draft);
	void updateStatusWatches(const QMap<QString, Job> &jobs);
	void processStatusDrafts();
	void observeDraft(PeerId peer, const DraftSnapshot &draft);
	void observeStatusDraft(PeerId peer, const DraftVersion &version);
	void invalidateStatusRead(PeerId peer, int date);
	void checkStatusDraft(not_null<PeerData*> peer, uint64 serial);
	void applyStatusDraftCheck(not_null<PeerData*> peer, uint64 serial, std::optional<DraftSnapshot> current);
	void sendStatusDraft(not_null<PeerData*> peer);
	void finishStatusCheck(bool stopped);
	void expireStatusWrites();
	void readStatusSave(not_null<PeerData*> peer, uint64 serial);
	[[nodiscard]] StatusDraftWatch *statusWriteCurrent(const QString &key, uint64 serial);
	void cancelStatusWrite(StatusDraftWatch &watch);
	void clearStatusDrafts();
	void invalidateStatusReads(PeerId peer);
	void disarmStatusDraft(StatusDraftWatch &watch);
	void persistStatusDraft(StatusDraftWatch &watch);
	void cancelStatusDraft(QString peer);
	template <typename Do, typename Done>
	void statusWork(Do action, Done done);
	[[nodiscard]] bool statusAttemptCurrent(uint64 serial) const;
	bool processDraft(const Observation &observed);
	bool processSaved(const Observation &observed);
	bool processRequest(const AutomationDisk::PendingRequest &request);
	bool processJob(
		const Job &job,
		const Verdict *verdict,
		bool covered,
		ManifestIssue issue = ManifestIssue::None);
	void transition(Job job, State next, QString detail = {});
	void savePendingState(const ExportRun &run);
	void finishDeletion(const Job &job, const ExportRun &run);
	void historyChanged(PeerId id, bool all = false);
	[[nodiscard]] bool accountHistoryReady() const;
	[[nodiscard]] bool historyReady(not_null<PeerData*> peer) const;
	[[nodiscard]] bool savedReady(const QString &peer) const;
	[[nodiscard]] bool draftsReady(PeerId peer) const;
	[[nodiscard]] bool commandsReady(PeerId peer, ExportRun &run) const;
	[[nodiscard]] bool matchesRescan(not_null<PeerData*> peer, const ExportRun &run) const;
	void synchronizeHistory(not_null<PeerData*> peer, ExportRun &run);
	void restartExport(Job job, ExportRun &run, bool unstable);
	void checkDeletionState(const Job &job, not_null<PeerData*> peer);
	void checkTop(const Job &job, not_null<PeerData*> peer);
	bool prepareDeletion(const Job &job, not_null<PeerData*> peer);
	void sendDeletion(const Job &job, not_null<PeerData*> peer, const ArmedDeletion &authorization);
	void refreshRights(not_null<PeerData*> peer, ExportRun &run, const Job &job);
	bool reconcileDeletion(const Job &job, ExportRun &run, PeerId id);
	[[nodiscard]] bool connected() const;
	void fetchDrafts();
	void rereadDraft();
	void readSaved(QVector<int> ids, Fn<void(QVector<SavedMessage>)> done);
	void persistSaved(const SavedCommand &command);
	void acceptSaved(const SavedCommand &command, const QString &title);
	void resolveSavedContext(const SavedCommand &command, PeerId id);
	void advanceSavedCursor(int id);
	void updateSavedCursor(SavedCursor cursor);
	void fetchSavedObservation();
	void fetchSaved(int offset);
	void receiveSaved(const MTPmessages_Messages &result, int offset);
	void fetchSavedReplies(QVector<int> ids);
	void savedFetchFailed(qint64 delay = 0);
	void draftFetchFailed(qint64 delay = 0);
	void dialogFetchFailed(qint64 delay = 0);
	void advanceDialogLookup(qint64 now, RetryMode mode);
	void lookupDialogs();
	void receiveDialogs(const MTPmessages_Dialogs &result);
	[[nodiscard]] PeerData *resolve(
		PeerId id,
		RetryMode mode = RetryMode::SingleBurst);
	[[nodiscard]] bool resolutionExhausted(PeerId id) const;
	void remember(not_null<PeerData*> peer);
	void attach(const Job &job);

	const not_null<Main::Session*> _session;
	VideoManager &_manager;
	const QString _account;
	std::unique_ptr<MTP::Sender> _api;
	QThreadPool _workers;
	QTimer _timer;
	rpl::lifetime _historyLifetime;
	std::optional<Config> _observingConfig;
	std::optional<Config> _config;
	std::shared_ptr<FileWork> _fileWork;
	QSet<QString> _stalledFiles;
	QMap<QString, FileFailure> _fileFailures;
	std::map<mtpRequestId, RpcDeadline> _rpcDeadlines;
	int _generation = 0;
	int _configRevision = 0;
	int _activeConfigRevision = -1;
	QMap<PeerId, PeerLookup> _resolving;
	mtpRequestId _dialogRequest = 0;
	RetryCycle _dialogRetry;
	int _dialogFolder = -1;
	TimeId _dialogDate = 0;
	MsgId _dialogMsg;
	PeerData *_dialogPeer = nullptr;
	QMap<DraftKey, DraftObservation> _drafts;
	QMap<PeerId, DraftReread> _draftRereads;
	mtpRequestId _draftRereadRequest = 0;
	QThreadPool _statusWorker;
	QMap<QString, StatusDraftWatch> _statusWatches;
	QMap<QString, qint64> _statusNextWrite;
	std::optional<StatusDraftAttempt> _statusAttempt;
	std::unique_ptr<MTP::Sender> _statusApi;
	mtpRequestId _statusRequest = 0;
	uint64 _statusSerial = 0;
	QString _lastStatusPeer;
	qint64 _statusStartAt = MonotonicNow() + kStatusDraftInterval;
	qint64 _statusFloodUntil = 0;
	QMap<QString, qint64> _requestRetry;
	QSet<QString> _readyRequestPeers;
	QMap<QString, ExportRun> _runs;
	JobScheduler _jobScheduler;
	CommandScheduler _commandScheduler;
	SavedCursor _cursor;
	std::optional<int> _savedObservationTopId;
	RetryBackoff _savedObservationRetry;
	QVector<SavedMessage> _savedMessages;
	QVector<SavedCommand> _savedCommands;
	QMap<int, qint64> _savedPeerRetry;
	QMap<int, RetryCycle> _savedContextRetry;
	mtpRequestId _savedContextRequest = 0;
	SavedHistorySync _savedSync;
	quint64 _savedQueryRevision = 0;
	int _savedProgress = 0;
	int _savedHighWater = 0;
	RetryBudget _savedRetry;
	qint64 _nextSaved = 0;
	qint64 _nextSavedPoll = 0;
	qint64 _nextSavedAccept = 0;
	mtpRequestId _savedRequest = 0;
	bool _draftsFetched = false;
	mtpRequestId _draftFetchRequest = 0;
	RetryBudget _draftFetchRetry;
	qint64 _nextDraftFetch = 0;

};

Automation::Impl::Impl(not_null<Main::Session*> session, VideoManager &manager)
: _session(session)
, _manager(manager)
, _account(QString::number(session->uniqueId()))
, _observingConfig(AutomationDisk::ReadConfig()) {
	_workers.setMaxThreadCount(kFileWorkers);
	_statusWorker.setMaxThreadCount(1);
	QObject::connect(&_timer, &QTimer::timeout, [=] { poll(); });
	_timer.start(2000);
	crl::on_main(base::make_weak(this), [=] { poll(); });
}

Automation::Impl::~Impl() {
	_timer.stop();
	stop();
	_workers.waitForDone();
	_statusWorker.waitForDone();
}

template <typename Do, typename Done>
void Automation::Impl::work(Do action, Done done, const Job *job, bool savingOutcome) {
	Expects(!_fileWork);
	const auto work = _fileWork = std::make_shared<FileWork>();
	work->deadline = MonotonicNow() + kFileDeadline;
	if (job) {
		work->job = *job;
	}
	work->savingOutcome = savingOutcome;
	_workers.start([=, weak = base::make_weak(this)]() mutable {
		auto value = [&] {
			if constexpr (std::is_invocable_v<Do, FileWork&>) {
				return action(*work);
			} else {
				return action();
			}
		}();
		crl::on_main(weak, [=, value = std::move(value)]() mutable {
			if (_fileWork == work) {
				checkFileDeadline(MonotonicNow());
			}
			if (_fileWork == work) {
				_fileWork.reset();
			}
			if (!work->stalledPeer.isEmpty()) {
				_stalledFiles.remove(work->stalledPeer);
			}
			if (!work->expired.load() || work->savingOutcome) {
				done(std::move(value));
			}
		});
	});
}

void Automation::Impl::checkFileDeadline(qint64 now) {
	const auto work = _fileWork;
	if (!work) {
		return;
	}
	auto lock = std::unique_lock(work->mutex);
	if (now < work->deadline) {
		return;
	}
	if (!work->expired.exchange(true) && work->job && !work->savingOutcome
		&& _config && _config == _observingConfig) {
		const auto &job = *work->job;
		const auto run = _runs.constFind(job.target.peer);
		const auto finished = DeletionFinished(job, run == _runs.cend() ? nullptr : &*run)
			|| (run != _runs.cend() && run->acceptedAt == job.acceptedAt && run->savingState());
		if (!finished) {
			_fileFailures.insert(job.target.peer, FileFailure{ job, work->reason });
		}
		if (!finished && (run == _runs.cend() || !AwaitingDeletionOutcome(*run))) {
			if (const auto id = ParsePeer(job.target.peer)) {
				const auto folder = fullFolder(job);
				_manager.stopAutomation(folder);
				_manager.setAutomationAttention(
					_session->data().peer(id), folder, WaitDetail(work->reason));
			}
		}
	}
	// A file operation may already be inside the OS. Do not replay it or
	// start other work for its peer, but keep a worker free for other chats.
	if (work->job && _stalledFiles.size() < kFileWorkers - 1) {
		work->stalledPeer = work->job->target.peer;
		_stalledFiles.insert(work->stalledPeer);
		_fileWork.reset();
	}
}

template <typename Request, typename Done, typename Fail>
mtpRequestId Automation::Impl::sendRpc(
		Request request,
		Done done,
		Fail fail,
		qint64 timeout) {
	auto pending = _api->request(std::move(request));
	auto &builder = pending.done([=](
			const typename Request::ResponseType &result,
			const MTP::Response &response) mutable {
		if (completeRpc(response.requestId)) {
			if constexpr (std::is_invocable_v<Done, const typename Request::ResponseType&, const MTP::Response&>) {
				done(result, response);
			} else {
				done(result);
			}
		}
	}).fail([=](const MTP::Error &error, mtpRequestId id) {
		if (completeRpc(id)) {
			fail(error);
		}
	}).handleAllErrors();
	const auto id = builder.send();
	_rpcDeadlines.emplace(id, RpcDeadline{ MonotonicNow() + timeout, std::move(fail) });
	return id;
}

bool Automation::Impl::completeRpc(mtpRequestId id) {
	const auto entry = _rpcDeadlines.extract(id);
	if (entry.empty()) {
		return false;
	}
	if (MonotonicNow() < entry.mapped().at) {
		return true;
	}
	entry.mapped().fail(MTP::Error(MTP_rpc_error(MTP_int(500), MTP_bytes("AUTOMATION_TIMEOUT"))));
	return false;
}

void Automation::Impl::cancelRpc(mtpRequestId id) {
	_rpcDeadlines.erase(id);
	_api->request(id).cancel();
}

void Automation::Impl::expireRpcs(qint64 now) {
	for (auto i = _rpcDeadlines.begin(); i != _rpcDeadlines.end();) {
		if (now < i->second.at) {
			++i;
			continue;
		}
		auto expired = _rpcDeadlines.extract(i++);
		_api->request(expired.key()).cancel();
		expired.mapped().fail(MTP::Error(MTP_rpc_error(MTP_int(500), MTP_bytes("AUTOMATION_TIMEOUT"))));
	}
}

void Automation::Impl::expireDeletionRequests(qint64 now) {
	for (auto &run : _runs) {
		if (run.deleteRequest && now >= run.deleteResponseDeadline) {
			_session->api().request(base::take(run.deleteRequest)).cancel();
			run.interruptDeletion();
			run.recovery.start(now);
		}
	}
}

Store Automation::Impl::store() const {
	return Store(_config->root, _account);
}

QString Automation::Impl::fullFolder(const Job &job) const {
	return _config->root + '/' + job.folder;
}

void Automation::Impl::refreshConfig() {
	const auto config = AutomationDisk::ReadConfig();
	if (_observingConfig == config) {
		return;
	}
	const auto wasEnabled = _observingConfig.has_value();
	_observingConfig = config;
	++_configRevision;
	for (auto &run : _runs) {
		run.confirmation = {};
		run.preparedVerdict.reset();
	}
	_drafts.clear();
	_draftRereads.clear();
	clearStatusDrafts();
	if (_api && _draftRereadRequest) {
		cancelRpc(base::take(_draftRereadRequest));
	}
	if (!wasEnabled && _observingConfig) {
		_session->api().cancelCloudDraftSaves();
	}
}

void Automation::Impl::poll() {
	refreshConfig();
	const auto now = MonotonicNow();
	expireRpcs(now);
	expireDeletionRequests(now);
	expireStatusWrites();
	checkFileDeadline(now);
	if (_fileWork) {
		return;
	}
	const auto account = _account;
	const auto config = _observingConfig;
	const auto revision = _configRevision;
	const auto sameActivation = _config == config && _activeConfigRevision == revision;
	const auto loadSavedCursor = !_cursor.observationTopId || !sameActivation;
	const auto savedObservationTopId = sameActivation ? _savedObservationTopId : std::nullopt;
	auto stateWrites = QMap<QString, qint64>();
	for (auto i = _runs.cbegin(); i != _runs.cend(); ++i) {
		if (i->savingState() || DeletionFinished(*i)) {
			stateWrites.insert(i.key(), i->acceptedAt);
		}
	}
	auto stalled = _stalledFiles;
	for (auto i = _fileFailures.cbegin(); i != _fileFailures.cend(); ++i) {
		stalled.insert(i.key());
	}
	work([=](FileWork &work) {
		struct Snapshot {
			std::optional<Config> config;
			SavedCursor cursor;
			Observation observed;
		};
		auto snapshot = Snapshot();
		if (!config) {
			return snapshot;
		}
		const auto store = Store(config->root, account);
		if (!store.prepare()) {
			return snapshot;
		}
		if (loadSavedCursor) {
			if (auto cursor = store.startSavedObservation(savedObservationTopId)) {
				snapshot.cursor = std::move(*cursor);
			}
		}
		snapshot.config = config;
		store.recoverCommands();
		auto &observed = snapshot.observed;
		observed.jobs = store.jobs();
		observed.requests = store.requests();
		observed.drafts = store.pendingDrafts();
		for (const auto &job : observed.jobs) {
			if (stalled.contains(job.target.peer) || DeletionFinished(job, nullptr)
				|| stateWrites.value(job.target.peer) == job.acceptedAt || (job.state != State::Exported
				&& job.state != State::Rescanning && job.state != State::Deleting)) {
				continue;
			}
			{
				const auto lock = std::lock_guard(work.mutex);
				if (work.expired.load()) {
					return snapshot;
				}
				work.job = job;
				work.reason = WaitReason::CoverageFile;
				work.deadline = MonotonicNow() + kFileDeadline;
			}
			auto issue = ManifestIssue::None;
			const auto manifest = store.manifest(job, &issue);
			if (const auto verdict = store.verdict(job); verdict && ForRun(*verdict, job)) {
				observed.verdicts.insert(job.target.peer, *verdict);
				if (Covers(*verdict, job, manifest)) {
					observed.covered.insert(job.target.peer);
				}
			}
			if (issue != ManifestIssue::None) {
				observed.manifestIssues.insert(job.target.peer, issue);
			}
		}
		return snapshot;
	}, [=](auto snapshot) {
		if (revision != _configRevision) {
			return;
		}
		if (!snapshot.config && config && sameActivation
			&& (!stateWrites.isEmpty() || savedObservationTopId)) {
			return;
		}
		activate(std::move(snapshot.config), revision, std::move(snapshot.cursor));
		if (_config) {
			process(snapshot.observed);
		}
	});
}

void Automation::Impl::activate(
		std::optional<Config> config,
		int revision,
		SavedCursor cursor) {
	if (_config == config && _activeConfigRevision == revision) {
		if (!_cursor.observationTopId && cursor.observationTopId) {
			_cursor = std::move(cursor);
			_savedObservationTopId.reset();
		}
		return;
	}
	stop();
	_config = std::move(config);
	_activeConfigRevision = revision;
	if (_config) {
		_api = std::make_unique<MTP::Sender>(&_session->mtp());
		_cursor = std::move(cursor);
		_session->updates().historyChanges(
		) | rpl::on_next([=](PeerId id) {
			if (!id || id == _session->userPeerId()) {
				_savedSync.invalidate();
			}
			historyChanged(id);
		}, _historyLifetime);
		_session->updates().historyMediaChanges(
		) | rpl::on_next([=](PeerId id) {
			historyChanged(id, !id);
		}, _historyLifetime);
		_session->updates().sharedHistoryMediaChanges(
		) | rpl::on_next([=](Api::SharedHistoryMedia media) {
			for (const auto &run : std::as_const(_runs)) {
				if (run.mediaWatch) {
					run.mediaWatch->update(media);
				}
			}
		}, _historyLifetime);
		_session->updates().historySyncGaps(
		) | rpl::on_next([=](PeerId id) {
			invalidateStatusReads(id);
			if (!id) {
				_savedSync.invalidate();
			}
			historyChanged(id, true);
		}, _historyLifetime);
		_session->account().mtpNewSessionCreated(
		) | rpl::on_next([=] {
			accountUpdateGap();
		}, _historyLifetime);
	}
}

void Automation::Impl::stop() {
	_historyLifetime.destroy();
	++_generation;
	for (const auto &run : _runs) {
		if (run.deleteRequest) {
			_session->api().request(run.deleteRequest).cancel();
		}
		if (run.started) {
			_manager.stopAutomation(run.folder);
		}
	}
	clearStatusDrafts();
	_statusApi.reset();
	_api.reset();
	_rpcDeadlines.clear();
	_fileFailures.clear();
	_runs.clear();
	_jobScheduler = {};
	_commandScheduler = {};
	_resolving.clear();
	_dialogRequest = 0;
	_dialogRetry = {};
	_dialogFolder = -1;
	_dialogDate = 0;
	_dialogMsg = MsgId();
	_dialogPeer = nullptr;
	_draftRereadRequest = 0;
	_requestRetry.clear();
	_readyRequestPeers.clear();
	_savedMessages.clear();
	_savedCommands.clear();
	_savedPeerRetry.clear();
	_savedContextRetry.clear();
	_savedContextRequest = 0;
	_savedObservationTopId.reset();
	_savedObservationRetry = {};
	_savedSync = {};
	_savedQueryRevision = 0;
	_savedProgress = 0;
	_nextSaved = _nextSavedPoll = 0;
	_savedRetry = {};
	_nextSavedAccept = 0;
	_savedRequest = 0;
	_draftsFetched = false;
	_draftFetchRequest = 0;
	_nextDraftFetch = 0;
	_draftFetchRetry = {};
}

void Automation::Impl::accountUpdateGap() {
	invalidateStatusReads(PeerId());
	historyChanged(PeerId(), true);
	_draftsFetched = false;
	_nextDraftFetch = 0;
	_draftFetchRetry = {};
	_savedRetry = {};
	_savedSync.invalidate();
	if (_savedRequest) {
		cancelRpc(base::take(_savedRequest));
	}
	if (_draftFetchRequest) {
		cancelRpc(base::take(_draftFetchRequest));
	}
	if (_draftRereadRequest) {
		cancelRpc(base::take(_draftRereadRequest));
	}
}

void Automation::Impl::fetchDrafts() {
	_draftFetchRequest = sendRpc(MTPmessages_GetAllDrafts(), [=](const MTPUpdates &updates) {
		_draftFetchRequest = 0;
		auto &live = _session->updates();
		if (_config == _observingConfig && live.historyUpdatesReady()) {
			_draftsFetched = live.observeDraftSnapshot(updates) && live.historyUpdatesReady();
		}
		if (_draftsFetched) {
			_draftFetchRetry = {};
		} else {
			draftFetchFailed();
		}
	}, [=](const MTP::Error &error) {
		draftFetchFailed(FloodDelay(error));
	});
}

void Automation::Impl::draftFetchFailed(qint64 delay) {
	_draftFetchRequest = 0;
	const auto now = MonotonicNow();
	_draftFetchRetry.failed(now, std::max(30'000LL, delay));
	if (_draftFetchRetry.exhausted()) {
		// This is discovery, not a single job. Try a fresh cycle later so
		// commands arriving after an outage can still be discovered.
		_nextDraftFetch = now + std::max(600'000LL, delay);
		_draftFetchRetry = {};
	}
}

void Automation::Impl::cloudDraftChanged(PeerId peer, const MTPDdraftMessage &draft) {
	refreshConfig();
	const auto key = PeerString(peer);
	if (_observingConfig && (_statusWatches.contains(key)
		|| IsCommand(qs(draft.vmessage())))) {
		observeDraft(peer, Snapshot(draft));
	}
}

void Automation::Impl::cloudDraftCleared(PeerId peer, int date) {
	invalidateStatusRead(peer, date);
}

void Automation::Impl::observeDraft(PeerId peer, const DraftSnapshot &draft) {
	invalidateStatusRead(peer, draft.date);
	if (draft.date <= 0 || draft.empty()) {
		return;
	}
	const auto version = draft.version();
	const auto key = DraftKey{ peer, draft.date };
	if (IsCommand(version.text) && !_drafts.contains(key)) {
		_drafts.insert(key, DraftObservation{ .version = version });
		persistDraft(key);
	}
	observeStatusDraft(peer, version);
}

void Automation::Impl::persistDraft(DraftKey draft) {
	// Save this observation before Telegram can remove the draft. Acceptance
	// still waits until any previous deletion for the chat is reconciled.
	auto &observation = _drafts[draft];
	const auto disk = Store(_observingConfig->root, _account);
	observation.stored = disk.queueDraft(PeerString(draft.first), observation.version);
	observation.retryAt = observation.stored ? 0 : MonotonicNow() + 10000;
}

template <typename Do, typename Done>
void Automation::Impl::statusWork(Do action, Done done) {
	_statusWorker.start([=, weak = base::make_weak(this)] {
		auto result = action();
		crl::on_main(weak, [=, result = std::move(result)]() mutable {
			done(std::move(result));
		});
	});
}

void Automation::Impl::updateStatusWatches(const QMap<QString, Job> &jobs) {
	for (auto i = _statusWatches.begin(); i != _statusWatches.end();) {
		const auto job = jobs.constFind(i.key());
		if (job == jobs.cend() || !StatusDraftEligible(*job)
			|| job->acceptedAt != i->job.acceptedAt) {
			const auto key = i.key();
			++i;
			cancelStatusDraft(key);
		} else {
			i->job = *job;
			++i;
		}
	}
	for (const auto &job : jobs) {
		if (StatusDraftEligible(job) && !_statusWatches.contains(job.target.peer)) {
			_statusWatches.insert(job.target.peer, StatusDraftWatch{ job });
		}
	}
}

bool Automation::Impl::statusAttemptCurrent(uint64 serial) const {
	return _statusAttempt && _statusSerial == serial;
}

void Automation::Impl::cancelStatusDraft(QString peer) {
	if (_statusAttempt && _statusAttempt->peer == peer) {
		if (_statusRequest) {
			cancelRpc(base::take(_statusRequest));
		}
		_statusAttempt.reset();
	}
	if (const auto i = _statusWatches.find(peer); i != _statusWatches.end()) {
		cancelStatusWrite(*i);
		_statusWatches.erase(i);
	}
}

void Automation::Impl::clearStatusDrafts() {
	if (_statusAttempt) {
		cancelStatusDraft(_statusAttempt->peer);
	}
	for (auto &watch : _statusWatches) {
		cancelStatusWrite(watch);
	}
	_statusWatches.clear();
}

void Automation::Impl::cancelStatusWrite(StatusDraftWatch &watch) {
	if (!watch.write) {
		return;
	}
	auto write = base::take(watch.write);
	write->dispatch->drop();
	if (write->request) {
		_statusApi->request(write->request).cancel();
	}
	if (write->read) {
		cancelRpc(write->read);
	}
}

void Automation::Impl::disarmStatusDraft(StatusDraftWatch &watch) {
	cancelStatusWrite(watch);
	watch.record->stopped = true;
	persistStatusDraft(watch);
}

void Automation::Impl::persistStatusDraft(StatusDraftWatch &watch) {
	watch.dirty = true;
	watch.saveRetryAt = MonotonicNow() + 10'000;
	const auto disk = store();
	const auto job = watch.job;
	const auto record = *watch.record;
	const auto generation = _generation;
	statusWork([=] { return disk.saveStatusDraft(job, record); }, [=](bool ok) {
		if (ok && generation == _generation) {
			const auto i = _statusWatches.find(job.target.peer);
			if (i != _statusWatches.end() && i->job.acceptedAt == job.acceptedAt
				&& i->record == record) {
				i->dirty = false;
			}
		}
	});
}

void Automation::Impl::invalidateStatusReads(PeerId peer) {
	const auto key = peer ? PeerString(peer) : QString();
	if (_statusAttempt && (!peer || _statusAttempt->peer == key)) {
		_statusAttempt->permission.invalidate();
	}
	for (const auto &watch : std::as_const(_statusWatches)) {
		if (watch.write && (!peer || watch.job.target.peer == key)) {
			watch.write->dispatch->drop();
		}
	}
}

void Automation::Impl::invalidateStatusRead(PeerId peer, int date) {
	const auto key = PeerString(peer);
	const auto i = _statusWatches.constFind(key);
	if (i == _statusWatches.cend()) {
		return;
	}
	const auto floor = std::max(
		i->job.acceptedDraft ? i->job.acceptedDraft->date : 0,
		(i->record && i->record->last) ? i->record->last->date : 0);
	if (_statusAttempt && _statusAttempt->peer == key) {
		_statusAttempt->permission.observe(date, floor);
	}
	if (i->write && (!date || date >= floor)) {
		i->write->dispatch->drop();
	}
}

void Automation::Impl::observeStatusDraft(PeerId peer, const DraftVersion &version) {
	const auto key = PeerString(peer);
	const auto i = _statusWatches.find(key);
	if (i == _statusWatches.end() || _activeConfigRevision != _configRevision) {
		return;
	}
	auto &watch = *i;
	const auto floor = std::max(
		watch.job.acceptedDraft ? watch.job.acceptedDraft->date : 0,
		(watch.record && watch.record->last) ? watch.record->last->date : 0);
	if (version.date < floor) {
		return; // An older draft arrived in a delayed update.
	}
	if (!watch.record) {
		watch.observed = version;
		return;
	}
	if (watch.record->stopped || OwnsDraft(watch.job, *watch.record, version)) {
		return;
	} else if (watch.write
		&& watch.write->dispatch->outcome() == OneShotRequest::Outcome::HandedOff
		&& DraftSnapshot{ { .text = watch.write->text }, version.date }.version() == version) {
		return;
	}
	if (_statusAttempt && _statusAttempt->peer == key) {
		if (_statusRequest) {
			cancelRpc(base::take(_statusRequest));
		}
		finishStatusCheck(true);
	} else {
		disarmStatusDraft(watch);
	}
}

void Automation::Impl::processStatusDrafts() {
	const auto now = MonotonicNow();
	for (auto &watch : _statusWatches) {
		if (watch.dirty && watch.saveRetryAt <= now) {
			persistStatusDraft(watch);
		}
	}
	if (_statusAttempt || now < _statusStartAt || now < _statusFloodUntil
		|| MTP::details::paused() || !connected() || !_draftsFetched || !accountHistoryReady()) {
		return;
	}
	auto i = _statusWatches.upperBound(_lastStatusPeer);
	for (auto remaining = _statusWatches.size(); remaining > 0; --remaining, ++i) {
		if (i == _statusWatches.end()) {
			i = _statusWatches.begin();
		}
		const auto id = ParsePeer(i.key());
		if (!id || i->dirty || i->write
			|| !_session->data().peerLoaded(id) || !draftsReady(id)
			|| i->nextCheck > now || _statusNextWrite.value(i.key()) > now
			|| (i->record && i->record->stopped)) {
			continue;
		}
		const auto disk = store();
		const auto job = i->job;
		const auto cached = i->record;
		const auto serial = ++_statusSerial;
		_lastStatusPeer = i.key();
		i->nextCheck = now + 5'000;
		_statusAttempt = StatusDraftAttempt{ .peer = i.key(), .state = job.state };
		statusWork([=] {
			auto record = cached ? *cached : disk.statusDraft(job);
			const auto text = record.stopped ? QString() : disk.statusText(job);
			return std::make_pair(std::move(record), text);
		}, [=](auto result) {
			if (!statusAttemptCurrent(serial)) {
				return;
			}
			auto &watch = _statusWatches[job.target.peer];
			watch.record = std::move(result.first);
			const auto latest = std::exchange(watch.observed, std::nullopt);
			const auto stale = latest && watch.record->last
				&& latest->date < watch.record->last->date;
			if (latest && !stale && !OwnsDraft(job, *watch.record, *latest)) {
				finishStatusCheck(true);
				return;
			}
			_statusAttempt->text = std::move(result.second);
			if (_statusAttempt->text.isEmpty() || watch.job.state != job.state
				|| (watch.record->last && watch.record->last->text == _statusAttempt->text)) {
				_statusAttempt.reset();
				return;
			}
			const auto peer = _session->data().peerLoaded(id);
			if (!peer || !connected() || MTP::details::paused() || !draftsReady(id)) {
				finishStatusCheck(false);
				return;
			}
			checkStatusDraft(peer, serial);
		});
		return;
	}
}

void Automation::Impl::checkStatusDraft(not_null<PeerData*> peer, uint64 serial) {
	const auto id = peer->id;
	_statusAttempt->permission.start(StatusReadContext(_session));
	_statusRequest = sendRpc(MTPmessages_GetPeerDialogs(
		MTP_vector<MTPInputDialogPeer>({ MTP_inputDialogPeer(peer->input()) })
	), [=](const MTPmessages_PeerDialogs &result) {
		_statusRequest = 0;
		const auto current = DialogDraft(result, id);
		// Drain updates that arrived in the same MTProto batch before using the read.
		InvokeQueued(&_timer, [=] { applyStatusDraftCheck(peer, serial, current); });
	}, [=](const MTP::Error &error) {
		_statusRequest = 0;
		if (statusAttemptCurrent(serial)) {
			_statusFloodUntil = MonotonicNow() + FloodDelay(error);
			finishStatusCheck(false);
		}
	}, kStatusDraftReadLimit);
}

void Automation::Impl::applyStatusDraftCheck(
		not_null<PeerData*> peer,
		uint64 serial,
		std::optional<DraftSnapshot> current) {
	refreshConfig();
	if (!statusAttemptCurrent(serial)) {
		return;
	}
	const auto id = peer->id;
	const auto &watch = _statusWatches[_statusAttempt->peer];
	const auto action = CheckStatusDraft(
		watch.job, *watch.record, current, _statusAttempt->text,
		MonotonicNow(), _statusNextWrite.value(_statusAttempt->peer),
		LocalInputUnsynced(peer));
	if (action == StatusDraftAction::Write && draftsReady(id) && accountHistoryReady()
		&& watch.job.state == _statusAttempt->state && !MTP::details::paused()
		&& _activeConfigRevision == _configRevision) {
		sendStatusDraft(peer);
	} else {
		finishStatusCheck(action == StatusDraftAction::Stop);
	}
	if (current && IsCommand(current->content.text)
		&& current->version() != watch.job.acceptedDraft) {
		observeDraft(id, *current);
	}
}

void Automation::Impl::sendStatusDraft(not_null<PeerData*> peer) {
	const auto key = _statusAttempt->peer;
	const auto text = _statusAttempt->text;
	const auto serial = _statusSerial;
	const auto ready = connected();
	const auto context = StatusReadContext(_session);
	const auto remaining = _statusAttempt->permission.remaining(context);
	if (!ready || !remaining) {
		finishStatusCheck(false);
		return;
	}
	if (!_statusApi) {
		_statusApi = std::make_unique<MTP::Sender>(&_session->mtp());
	}
	auto dispatch = std::make_shared<OneShotRequest>(
		MTP::details::SuspendAwareTime{ context.now, context.suspended },
		context.now + std::min<qint64>(remaining, 1'000),
		context.connectionGeneration);
	auto request = _statusApi->request(MTPmessages_SaveDraft(
		MTP_flags(MTPmessages_SaveDraft::Flags(0)),
		MTPInputReplyTo(),
		peer->input(),
		MTP_string(text),
		MTP_vector<MTPMessageEntity>(),
		MTPInputMedia(),
		MTP_long(0),
		MTPSuggestedPost(),
		MTPInputRichMessage()));
	request.sendOnce(dispatch);
	const auto id = request.done([=](const MTPBool &result) {
		if (const auto watch = statusWriteCurrent(key, serial)) {
			auto &write = *watch->write;
			write.request = 0;
			if (result.type() == mtpc_boolTrue && connected() && !MTP::details::paused()
				&& ReadSuspendAwareTime().now < write.responseDeadline) {
				readStatusSave(peer, serial);
			} else {
				disarmStatusDraft(*watch);
			}
		}
	}).fail([=](const MTP::Error &error) {
		_statusFloodUntil = std::max(_statusFloodUntil, MonotonicNow() + FloodDelay(error));
		if (const auto watch = statusWriteCurrent(key, serial)) {
			watch->write->request = 0;
			disarmStatusDraft(*watch);
		}
	}).handleAllErrors().send();
	_statusWatches[key].write = StatusDraftWrite{
		.serial = serial,
		.text = text,
		.dispatch = std::move(dispatch),
		.responseDeadline = context.now + kStatusDraftSaveLimit,
		.request = id,
	};
	_statusNextWrite[key] = MonotonicNow() + kStatusDraftInterval;
	_statusAttempt.reset();
}

void Automation::Impl::finishStatusCheck(bool stopped) {
	const auto i = _statusWatches.find(_statusAttempt->peer);
	_statusAttempt.reset();
	if (stopped && i != _statusWatches.end() && i->record) {
		disarmStatusDraft(*i);
	}
}

StatusDraftWatch *Automation::Impl::statusWriteCurrent(const QString &key, uint64 serial) {
	const auto i = _statusWatches.find(key);
	return (i != _statusWatches.end() && i->write && i->write->serial == serial)
		? &*i : nullptr;
}

void Automation::Impl::expireStatusWrites() {
	const auto time = ReadSuspendAwareTime();
	for (auto &watch : _statusWatches) {
		if (watch.write && watch.write->request) {
			auto &write = *watch.write;
			write.dispatch->expire(time);
			if (write.dispatch->outcome() == OneShotRequest::Outcome::DefinitelyNotSent) {
				cancelStatusWrite(watch);
			} else if (time.now >= write.responseDeadline) {
				disarmStatusDraft(watch);
			}
		}
	}
}

void Automation::Impl::readStatusSave(not_null<PeerData*> peer, uint64 serial) {
	const auto id = peer->id;
	const auto key = PeerString(id);
	const auto connection = _session->mtp().connectionGeneration();
	const auto deadline = ReadSuspendAwareTime().now + kStatusDraftReadbackLimit;
	_statusWatches[key].write->read = sendRpc(MTPmessages_GetPeerDialogs(
		MTP_vector<MTPInputDialogPeer>({ MTP_inputDialogPeer(peer->input()) })
	), [=](const MTPmessages_PeerDialogs &result) {
		const auto watch = statusWriteCurrent(key, serial);
		if (!watch) {
			return;
		}
		watch->write->read = 0;
		const auto current = DialogDraft(result, id);
		const auto verified = ConfirmStatusDraft(
			connection == _session->mtp().connectionGeneration()
				&& ReadSuspendAwareTime().now < deadline,
			DraftContent{ .text = watch->write->text },
			current);
		if (verified) {
			watch->write.reset();
			watch->record->last = verified;
			persistStatusDraft(*watch);
		} else {
			disarmStatusDraft(*watch);
		}
		if (current && IsCommand(current->content.text)) {
			observeDraft(id, *current);
		}
	}, [=](const MTP::Error &error) {
		_statusFloodUntil = std::max(_statusFloodUntil, MonotonicNow() + FloodDelay(error));
		if (const auto watch = statusWriteCurrent(key, serial)) {
			watch->write->read = 0;
			disarmStatusDraft(*watch);
		}
	}, kStatusDraftReadbackLimit);
}

void Automation::Impl::cloudDraftSkipped(PeerId peer) {
	if (_observingConfig) {
		auto &pending = _draftRereads[peer];
		++pending.revision;
		pending.retry = {};
		pending.retryAt = 0;
	}
}

void Automation::Impl::rereadDraft() {
	if (_draftRereadRequest || !_session->updates().historyUpdatesReady()) {
		return;
	}
	for (auto i = _draftRereads.begin(); i != _draftRereads.end(); ++i) {
		const auto id = i.key();
		const auto history = _session->data().historyLoaded(id);
		const auto now = MonotonicNow();
		if (i->retryAt > now || !i->retry.ready(now)
			|| (history && history->savingCloudDraft(0, 0))) {
			continue;
		}
		const auto peer = resolve(id, RetryMode::Repeating);
		if (!peer) {
			i->retryAt = MonotonicNow() + 5000;
			continue;
		}
		const auto revision = i->revision;
		_draftRereadRequest = sendRpc(MTPmessages_GetPeerDialogs(
			MTP_vector<MTPInputDialogPeer>({ MTP_inputDialogPeer(peer->input()) })
		), [=](const MTPmessages_PeerDialogs &result) {
			_draftRereadRequest = 0;
			const auto i = _draftRereads.find(id);
			if (i == _draftRereads.end() || i->revision != revision
				|| (history && history->savingCloudDraft(0, 0))) {
				return;
			}
			_draftRereads.erase(i);
			if (const auto draft = DialogDraft(result, id)) {
				observeDraft(id, *draft);
			}
		}, [=](const MTP::Error &error) {
			_draftRereadRequest = 0;
			const auto i = _draftRereads.find(id);
			if (i != _draftRereads.end() && i->revision == revision) {
				i->retry.failed(MonotonicNow(), std::max(15'000LL, FloodDelay(error)));
			}
		});
		break;
	}
}

bool Automation::Impl::connected() const {
	return _session->mtp().dcstate() == MTP::ConnectedState;
}

void Automation::Impl::process(const Observation &observed) {
	updateStatusWatches(observed.jobs);
	_readyRequestPeers.clear();
	const auto now = MonotonicNow();
	for (const auto &request : observed.requests) {
		if (_requestRetry.value(request.file) <= now) {
			_readyRequestPeers.insert(request.target.peer);
		}
	}
	for (auto i = _fileFailures.begin(); i != _fileFailures.end();) {
		if (!observed.jobs.contains(i.key()) && !_stalledFiles.contains(i.key())) {
			i = _fileFailures.erase(i);
		} else {
			++i;
		}
	}
	for (const auto &[peer, date] : observed.drafts) {
		if (const auto id = ParsePeer(peer)) {
			auto &draft = _drafts[{ id, date }];
			if (!draft.stored) {
				draft.stored = true;
				draft.retryAt = 0;
			}
		}
	}
	if (connected()) {
		const auto now = MonotonicNow();
		if (!_cursor.observationTopId && !_savedObservationTopId && !_savedRequest
			&& _savedObservationRetry.ready(now)) {
			fetchSavedObservation();
		}
		if (!_draftsFetched && !_draftFetchRequest && _nextDraftFetch <= now
			&& _draftFetchRetry.ready(now) && _session->updates().historyUpdatesReady()) {
			fetchDrafts();
		}
		rereadDraft();
	}
	if (connected()) {
		advanceDialogLookup(now, RetryMode::SingleBurst);
	}
	for (auto i = _runs.begin(); i != _runs.end();) {
		const auto job = observed.jobs.constFind(i.key());
		if (i->preparedVerdict) {
			const auto verdict = observed.verdicts.constFind(i.key());
			if (job == observed.jobs.cend() || job->state != State::Deleting
				|| job->confirm != i->preparedVerdict->verdict.confirmation
				|| !observed.covered.contains(i.key()) || verdict == observed.verdicts.cend()
				|| *verdict != i->preparedVerdict->verdict) {
				i->preparedVerdict.reset();
			}
		}
		const auto closed = job != observed.jobs.cend() && job->state == State::Done;
		const auto missing = job == observed.jobs.cend() || job->state == State::Attention;
		if (!i->deleteRequest && (closed || (missing && !i->savingState() && !DeletionFinished(*i)))) {
			if (i->started) {
				_manager.stopAutomation(i->folder);
			}
			if (i->rightsRequest) {
				cancelRpc(i->rightsRequest);
			}
			i = _runs.erase(i);
		} else {
			++i;
		}
	}
	auto scheduled = observed.jobs;
	for (const auto &run : _runs) {
		const auto &pending = run.pendingAttention ? run.pendingAttention : run.pendingLeave;
		if (pending && !scheduled.contains(pending->target.peer)) {
			// A temporarily unreadable job file must not drop its pending state write.
			scheduled.insert(pending->target.peer, *pending);
		}
	}
	_jobScheduler.runPass(scheduled, [&] {
		return processDeletionBlockers(observed);
	}, [&](const Job &job) {
		if (blocksCommand(observed, job.target.peer)) {
			return processJob(job, nullptr, false);
		}
		const auto i = observed.verdicts.constFind(job.target.peer);
		return processJob(job, i == observed.verdicts.end() ? nullptr : &*i,
			observed.covered.contains(job.target.peer),
			observed.manifestIssues.value(job.target.peer));
	}, [&] {
		return _commandScheduler.runPass([&] {
			return processDraft(observed);
		}, [&] {
			return processSaved(observed);
		}, [&] {
			for (const auto &request : observed.requests) {
				if (!blocksCommand(observed, request.target.peer) && processRequest(request)) {
					return true;
				}
			}
			return false;
		});
	});
	processStatusDrafts();
}

bool Automation::Impl::blocksCommand(const Observation &observed, const QString &key) const {
	if (_stalledFiles.contains(key) || WaitingForArchive(observed.jobs, key)) {
		return true;
	}
	const auto i = _runs.constFind(key);
	const auto run = (i == _runs.cend()) ? nullptr : &*i;
	const auto job = observed.jobs.constFind(key);
	return (run && (run->savingState() || AwaitingDeletionOutcome(*run)))
		|| (job != observed.jobs.cend()
			&& (DeletionFinished(*job, run) || RecoveringDeletion(*job, run)));
}

bool Automation::Impl::processDeletionBlockers(const Observation &observed) {
	for (const auto &job : observed.jobs) {
		const auto key = job.target.peer;
		if (_stalledFiles.contains(key)) {
			continue;
		}
		const auto id = ParsePeer(key);
		const auto active = _runs.constFind(key);
		const auto existing = (active != _runs.cend()) ? &*active : nullptr;
		if (DeletionFinished(job, existing)
			|| (existing && existing->acceptedAt == job.acceptedAt && existing->savingState())) {
			_fileFailures.remove(key);
			continue;
		}
		if (active != _runs.cend() && active->deleteRequest) {
			continue;
		}
		if (const auto i = _fileFailures.find(key); i != _fileFailures.end()) {
			const auto failed = i->job.acceptedAt == job.acceptedAt;
			const auto reason = i->reason;
			_fileFailures.erase(i);
			// A coverage read cannot invalidate a request already submitted.
			// Finalize its known outcome, or reconcile its armed step first.
			if (reason == WaitReason::CoverageFile && existing
				&& (AwaitingDeletionOutcome(*existing) || RecoveringDeletion(job, existing))) {
				continue;
			}
			if (failed && job.state != State::Done && job.state != State::Attention) {
				auto &run = _runs[key];
				if (run.acceptedAt != job.acceptedAt) {
					run = ExportRun{ job.acceptedAt, fullFolder(job) };
				}
				run.failedWait = reason;
				transition(job, State::Attention, WaitDetail(reason));
				return true;
			}
		}
		if (job.state == State::Done || job.state == State::Attention) {
			continue;
		}
		auto &run = _runs[key];
		if (run.acceptedAt != job.acceptedAt) {
			continue; // processJob owns replacement and cancellation of the previous run.
		}
		const auto now = MonotonicNow();
		if (run.failedWait) {
			transition(job, State::Attention, WaitDetail(*run.failedWait));
			return true;
		}
		if (blocksCommand(observed, key)) {
			continue;
		}
		const auto peer = id ? _session->data().peerLoaded(id) : nullptr;
		const auto chat = peer ? peer->asChat() : nullptr;
		const auto channel = peer ? peer->asChannel() : nullptr;
		auto scanMaxId = 0;
		auto scanVersion = ChannelScanVersion();
		auto waitFailure = QString();
		const auto result = run.started ? _manager.automationResult(
			run.folder, scanMaxId, scanVersion, &waitFailure) : AutomationExport::Running;
		if (result == AutomationExport::WaitExpired) {
			transition(job, State::Attention, waitFailure);
			return true;
		}
		if (result == AutomationExport::AccessLost || run.accessLost
			|| _session->updates().channelHistoryInaccessible(id)
			|| (channel && channel->isForbidden())
			|| (chat && chat->isForbidden() && job.groupDeletion != GroupDeletion::Left)) {
			transition(job, State::Attention, u"Telegram больше не даёт доступа к истории чата"_q);
			return true;
		}
		const auto deleting = job.state == State::Deleting;
		const auto scanning = job.state == State::Rescanning;
		const auto synchronizing = deleting || scanning
			|| (job.state == State::Exported && observed.covered.contains(key));
		if (accountHistoryReady()) {
			run.accountSyncRetry = {};
		}
		if (ChannelUpdatesReady(channel) && (!channel || !run.channelVersion.pts()
			|| run.channelVersion.matches(channel->pts()))) {
			run.channelSyncRetry = {};
		}
		run.waits.observe(WaitReason::AccountSync, synchronizing && !accountHistoryReady(), now);
		run.waits.observe(WaitReason::ChannelSync, synchronizing && !ChannelUpdatesReady(channel), now);
		run.waits.observe(WaitReason::DraftSync, deleting && !draftsReady(id), now);
		run.waits.observe(WaitReason::SavedSync, deleting && !savedReady(key), now);
		if (const auto timeout = run.waits.expired(now)) {
			transition(job, timeout->state, WaitDetail(timeout->reason));
			return true;
		}
	}
	return false;
}

bool Automation::Impl::processDraft(const Observation &observed) {
	for (auto i = _drafts.begin(); i != _drafts.end(); ++i) {
		const auto [id, date] = i.key();
		if (i->retryAt > MonotonicNow()) {
			continue;
		}
		if (!i->stored) {
			persistDraft(i.key());
			continue;
		}
		const auto key = PeerString(id);
		if (blocksCommand(observed, key)) {
			continue;
		}
		const auto peer = resolve(id, RetryMode::Repeating);
		if (!peer) {
			i->retryAt = MonotonicNow() + 5000;
			continue;
		}
		const auto draft = i.key();
		const auto disk = store();
		const auto title = peer->name();
		const auto generation = _generation;
		i->retryAt = MonotonicNow() + 10000;
		remember(peer);
		const auto watch = _statusWatches.constFind(key);
		if (watch != _statusWatches.cend() && (!watch->job.acceptedDraft || watch->job.acceptedDraft->date != date)) {
			cancelStatusDraft(key);
		}
		work([=] { return disk.acceptDraft(key, title, date); }, [=](auto result) {
			if (generation != _generation) {
				return;
			}
			if (result.handled) {
				_drafts.remove(draft);
			}
			if (result.job) {
				attach(*result.job);
			}
		});
		return true;
	}
	return false;
}

void Automation::Impl::attach(const Job &job) {
	const auto i = _runs.find(job.target.peer);
	if (i != _runs.end() && i->acceptedAt < job.acceptedAt && !i->deleteRequest) {
		if (i->started) {
			_manager.stopAutomation(i->folder);
		}
		if (i->rightsRequest) {
			cancelRpc(i->rightsRequest);
		}
		_runs.erase(i);
	}
}

bool Automation::Impl::processRequest(const AutomationDisk::PendingRequest &request) {
	if (!connected() || _requestRetry.value(request.file) > MonotonicNow()) {
		return false;
	}
	const auto id = ParsePeer(request.target.peer);
	const auto peer = id ? resolve(id, RetryMode::Repeating) : nullptr;
	if (!peer) {
		_requestRetry.insert(request.file, MonotonicNow() + 10'000);
		return false;
	}
	remember(peer);
	const auto disk = store();
	const auto file = request.file;
	const auto title = peer->name();
	const auto token = u"agent/"_q + QFileInfo(file).fileName();
	_requestRetry.insert(file, MonotonicNow() + 10000);
	cancelStatusDraft(request.target.peer);
	work([=] {
		const auto accepted = disk.acceptRequest(request.target, title, token);
		const auto acknowledged = accepted.handled && disk.acknowledge(file, false);
		if (acknowledged) {
			(void)disk.forget(token);
		}
		return std::make_pair(accepted.job, acknowledged);
	}, [=](auto result) {
		if (result.first) {
			attach(*result.first);
		}
		if (result.second) {
			_requestRetry.remove(file);
		}
	});
	return true;
}

void Automation::Impl::historyChanged(PeerId id, bool all) {
	for (auto i = _runs.begin(); i != _runs.end(); ++i) {
		if (!i->watchingHistory) {
			continue;
		}
		const auto target = ParsePeer(i.key());
		if (all || id == target) {
			i->historyChanged = true;
			continue;
		}
		// An uncached non-channel deletion carries no peer ID.
		if (!id && !peerIsChannel(target)) {
			i->historyChanged = true;
			continue;
		}
		if (peerIsChannel(target) && (!id || peerIsChat(id))) {
			const auto loaded = _session->data().peerLoaded(target);
			const auto channel = loaded ? loaded->asChannel() : nullptr;
			const auto migrated = channel ? channel->getMigrateFromChat() : nullptr;
			if ((migrated && (!id || migrated->id == id))
				|| (!migrated && (!channel || !channel->wasFullUpdated()))) {
				i->historyChanged = true;
			}
		}
	}
}

bool Automation::Impl::accountHistoryReady() const {
	return connected() && _session->updates().historyUpdatesReady()
		&& _session->updates().pts() > 0;
}

bool Automation::Impl::historyReady(not_null<PeerData*> peer) const {
	const auto channel = peer->asChannel();
	return accountHistoryReady() && ChannelUpdatesReady(channel)
		&& (!channel || (!channel->isForbidden()
			&& !_session->updates().channelHistoryInaccessible(peer->id)));
}

bool Automation::Impl::savedReady(const QString &peer) const {
	const auto matches = [&](const auto &command) { return command.peer == peer; };
	return _cursor.observationTopId && _savedSync.ready() && !_savedRequest
		&& std::none_of(_cursor.pending.begin(), _cursor.pending.end(), matches)
		&& std::none_of(_savedCommands.begin(), _savedCommands.end(), matches);
}

bool Automation::Impl::draftsReady(PeerId id) const {
	const auto draft = _drafts.lowerBound({ id, 0 });
	return _draftsFetched && !_draftRereads.contains(id)
		&& (draft == _drafts.cend() || draft.key().first != id);
}

bool Automation::Impl::commandsReady(PeerId id, ExportRun &run) const {
	const auto peer = PeerString(id);
	// A ready request can replace this run before a new delete is sent.
	return _activeConfigRevision == _configRevision && draftsReady(id)
		&& savedReady(peer) && !run.requestGrace.blocks(_readyRequestPeers.contains(peer), MonotonicNow());
}

bool Automation::Impl::matchesRescan(not_null<PeerData*> peer, const ExportRun &run) const {
	const auto channel = peer->asChannel();
	return !run.accessLost && !run.rescanChanged() && historyReady(peer)
		&& (!channel || run.channelVersion.matches(channel->pts()));
}

void Automation::Impl::synchronizeHistory(not_null<PeerData*> peer, ExportRun &run) {
	auto &updates = _session->updates();
	const auto now = MonotonicNow();
	if (!updates.historyUpdatesReady() && run.accountSyncRetry.ready(now)) {
		run.accountSyncRetry.failed(now, 15'000);
		updates.getDifference();
	}
	if (const auto channel = peer->asChannel()) {
		const auto needsDifference = channel->ptsWaitingForSkipped()
			|| (run.channelVersion.pts() > 0 && !run.channelVersion.matches(channel->pts()));
		if (!channel->ptsInited() && run.channelVersion.pts() > 0) {
			channel->ptsInit(run.channelVersion.pts());
		}
		if (needsDifference && !channel->ptsRequesting() && run.channelSyncRetry.ready(now)) {
			run.channelSyncRetry.failed(now, 15'000);
			updates.synchronizeChannelHistory(channel);
		}
	}
}

void Automation::Impl::restartExport(Job job, ExportRun &run, bool unstable) {
	if (run.rightsRequest) {
		cancelRpc(base::take(run.rightsRequest));
	}
	if (run.started) {
		_manager.stopAutomation(run.folder);
	}
	run.watchingHistory = false;
	run.historyChanged = false;
	run.mediaWatch.reset();
	run.started = false;
	run.rightsRefreshed = false;
	run.rescanMaxId.reset();
	run.channelVersion = {};
	run.confirmation = {};
	run.preparedVerdict.reset();
	const auto next = unstable ? RestartUnstableRescan(job) : State::Exported;
	transition(job, next, (next == State::Attention)
		? u"не удалось получить стабильный снимок истории"_q : QString());
}

bool Automation::Impl::processJob(
		const Job &job,
		const Verdict *verdict,
		bool covered,
		ManifestIssue issue) {
	if (job.state == State::Done || _stalledFiles.contains(job.target.peer)) {
		return false;
	}
	const auto existing = _runs.constFind(job.target.peer);
	if (existing != _runs.cend() && existing->acceptedAt == job.acceptedAt && existing->savingState()) {
		if (!existing->finalWriteRetry.ready(MonotonicNow())) {
			return false;
		}
		savePendingState(*existing);
		return true;
	}
	if (job.state == State::Attention) {
		if (const auto id = ParsePeer(job.target.peer)) {
			_manager.setAutomationAttention(_session->data().peer(id), fullFolder(job), job.detail);
		}
		return false;
	}
	auto &run = _runs[job.target.peer];
	if (run.acceptedAt != job.acceptedAt) {
		if (run.deleteRequest) {
			return false;
		}
		if (run.rightsRequest) {
			cancelRpc(run.rightsRequest);
		}
		if (run.started) {
			_manager.stopAutomation(run.folder);
		}
		run = ExportRun{ job.acceptedAt, fullFolder(job) };
	}
	const auto now = MonotonicNow();
	if (DeletionFinished(job, &run)) {
		run.deleted = true;
		if (!run.finalWriteRetry.ready(now)) {
			return false;
		}
		finishDeletion(job, run);
		return true;
	}
	if (!run.transitionRetry.ready(now) || !run.outcomeWriteRetry.ready(now) || run.failedWait) {
		return false;
	}
	if (run.deleteRequest) {
		return false;
	}
	const auto id = ParsePeer(job.target.peer);
	if (job.state == State::Rescanning || job.state == State::Deleting) {
		run.watchHistory();
	}
	if (run.pendingPartial) {
		const auto disk = store();
		const auto bound = *run.rescanMaxId;
		work([=] { return disk.confirmPartialDeletion(job, bound); }, [=](bool ok) {
			auto &run = _runs[job.target.peer];
			if (ok) {
				run.pendingPartial = false;
				run.outcomeWriteRetry = {};
				auto confirmed = job;
				confirmed.partialHistory = true;
				confirmed.rescanRestarts = 0;
				restartExport(confirmed, run, false);
			} else {
				run.outcomeWriteRetry.failed(MonotonicNow(), 10'000);
				if (run.outcomeWriteRetry.exhausted()) {
					run.failedWait = WaitReason::JobFile;
				}
			}
		}, &job);
		return true;
	}
	if (RecoveringDeletion(job, &run)) {
		return reconcileDeletion(job, run, id);
	}
	if (run.nextDelete > now) {
		return false;
	}
	run.waits.clear(WaitReason::DeletionFlood);
	if (run.displayCleanupFailed) {
		transition(job, State::Attention, u"Telegram подтвердил удаление, но отображаемые видео не прошли повторную проверку"_q);
		return true;
	}
	if (run.deleteFailed) {
		transition(job, State::Attention, u"Telegram не подтвердил удаление чата"_q);
		return true;
	}
	if (run.started && _manager.automationFoundStoryAttachment(run.folder)) {
		transition(job, State::Attention, u"Сообщение содержит вложенную историю"_q);
		return true;
	}
	if (_manager.manualExportOwns(run.folder) || issue == ManifestIssue::NotAutomated) {
		transition(job, State::Attention, u"Папка занята ручным или старым экспортом"_q);
		return true;
	}
	if (issue != ManifestIssue::None) {
		transition(job, State::Attention, (issue == ManifestIssue::TooLarge)
			? u"Манифест экспорта превышает 64 МиБ"_q
			: u"Манифест автоматического экспорта отсутствует, повреждён или неполон"_q);
		return true;
	}
	const auto confirmation = run.confirmation.action(job, verdict, covered, Now(), MonotonicNow());
	if (confirmation == ConfirmationAction::Attention
		|| (job.state != State::Deleting && verdict && verdict->status == VerdictStatus::Attention)) {
		transition(job, State::Attention, verdict->detail.isEmpty()
			? u"Сервис загрузки не смог проверить видео"_q : verdict->detail);
		return true;
	}
	if (job.state == State::Exported && !covered) {
		return false;
	}
	const auto needsNewScan = (job.state == State::Rescanning && !covered)
		|| (job.state == State::Deleting
			&& (!run.rescanMaxId || (verdict && !covered)));
	if (needsNewScan) {
		restartExport(job, run, false);
		return true;
	}
	const auto peer = id ? resolve(id) : nullptr;
	run.waits.observe(WaitReason::PeerLookup, !peer, MonotonicNow());
	if (!peer) {
		if (!id || resolutionExhausted(id)) {
			transition(job, State::Attention, WaitDetail(WaitReason::PeerLookup));
			return true;
		}
		return false;
	}
	if (job.state != State::Exporting && Protected(peer)) {
		transition(job, State::Attention, peer->isSelf()
			? u"Избранное нельзя удалять"_q : u"Владелец не может удалить этот чат"_q);
		return true;
	}
	if (job.state == State::Exported) {
		if (!historyReady(peer)) {
			synchronizeHistory(peer, run);
			return false;
		}
		run.watchHistory();
		transition(job, State::Rescanning);
		return true;
	}
	if (run.watchingHistory && !historyReady(peer)) {
		run.historyChanged = true;
		synchronizeHistory(peer, run);
		return false;
	}
	if (run.watchingHistory && run.rescanChanged()) {
		synchronizeHistory(peer, run);
		restartExport(job, run, true);
		return true;
	}
	if (job.state == State::Deleting) {
		if (!matchesRescan(peer, run)) {
			synchronizeHistory(peer, run);
			restartExport(job, run, true);
			return true;
		}
		const auto now = MonotonicNow();
		if (run.rightsRequest || !commandsReady(id, run)
			|| !run.rightsRetry.ready(now) || !run.headRetry.ready(now)
			|| !run.stateRetry.ready(now) || !run.confirmationWriteRetry.ready(now)) {
			return false;
		}
		if (confirmation == ConfirmationAction::Request) {
			if (run.confirmations >= 5) {
				transition(job, State::Attention, WaitDetail(WaitReason::Confirmation));
				return true;
			}
			const auto disk = store();
			const auto revision = _activeConfigRevision;
			const auto nonce = QUuid::createUuid().toString(QUuid::WithoutBraces);
			work([=]() -> std::optional<qint64> {
				const auto published = MonotonicNow();
				return disk.requestDeletionConfirmation(job, nonce)
					? std::optional(published) : std::nullopt;
			}, [=](std::optional<qint64> published) {
				if (revision != _configRevision) {
					return;
				}
				auto &run = _runs[job.target.peer];
				if (published) {
					++run.confirmations;
					run.confirmation.published(nonce, *published);
					run.confirmationWriteRetry = {};
				} else {
					run.confirmationWriteRetry.failed(MonotonicNow(), 10'000);
					if (run.confirmationWriteRetry.exhausted()) {
						run.failedWait = WaitReason::JobFile;
					}
				}
			}, &job);
			return true;
		} else if (confirmation == ConfirmationAction::Wait) {
			return false;
		}
		if (!run.rightsRefreshed) {
			refreshRights(peer, run, job);
			if (!run.rightsRefreshed) {
				return false;
			}
		}
		return prepareDeletion(job, peer);
	}

	if (run.phase != job.state) {
		run.phase = job.state;
		run.started = false;
	}
	if (!run.started) {
		const auto start = _manager.startAutomation(
			peer,
			run.folder,
			(job.state == State::Rescanning) ? run.mediaWatch : nullptr,
			job.partialHistory);
		if (start == AutomationStart::ManualConflict) {
			transition(job, State::Attention, u"Папка занята ручным экспортом"_q);
			return true;
		}
		run.started = (start == AutomationStart::Started);
		run.waits.observe(WaitReason::ExportStart, !run.started, MonotonicNow());
		return false;
	}
	auto maxId = 0;
	auto waitFailure = QString();
	switch (_manager.automationResult(run.folder, maxId, run.channelVersion, &waitFailure)) {
	case AutomationExport::Running: return false;
	case AutomationExport::ManifestTooLarge:
		transition(job, State::Attention, u"Манифест экспорта превышает 64 МиБ"_q);
		break;
	case AutomationExport::AccessLost:
		transition(job, State::Attention, u"Telegram больше не даёт доступа к истории чата"_q);
		break;
	case AutomationExport::QuizIncomplete:
		transition(job, State::Attention, u"Telegram не раскрыл все вложения решения викторины"_q);
		break;
	case AutomationExport::PartialWebPage:
		transition(job, State::Attention, u"Сообщение содержит неполную веб-страницу"_q);
		break;
	case AutomationExport::DisplayIncomplete:
		transition(job, State::Attention, u"Не удалось подтвердить все отображаемые видео"_q);
		break;
	case AutomationExport::RetainedPoll:
		transition(job, State::Attention, u"В сохранённом удалённом сообщении есть опрос"_q);
		break;
	case AutomationExport::MutablePoll:
		transition(job, State::Attention, u"В чате есть опрос с изменяемыми вложениями"_q);
		break;
	case AutomationExport::AmbiguousDocument:
		transition(job, State::Attention, u"По типу одного из файлов нельзя исключить видео"_q);
		break;
	case AutomationExport::ScanFailed:
		transition(job, State::Attention, u"Telegram не ответил на запрос истории или вложений после повторных попыток"_q);
		break;
	case AutomationExport::WaitExpired:
		transition(job, State::Attention, waitFailure);
		break;
	case AutomationExport::Failed:
		transition(job, State::Attention, job.state == State::Rescanning
			? u"Не удалось перепроверить историю чата"_q
			: u"Часть видео недоступна или не скачалась"_q);
		break;
	case AutomationExport::UnstableSnapshot:
		synchronizeHistory(peer, run);
		restartExport(job, run, true);
		break;
	case AutomationExport::Changed:
		transition(job, State::Exporting);
		break;
	case AutomationExport::Complete:
		if (job.state == State::Exporting) {
			transition(job, State::Exported);
		} else if (!matchesRescan(peer, run)) {
			synchronizeHistory(peer, run);
			restartExport(job, run, true);
		} else if (maxId == 0 && !peer->isUser()) {
			transition(job, State::Attention, u"История на сервере пуста. Из группы или канала нужно выйти вручную"_q);
		} else {
			run.rescanMaxId = maxId;
			transition(job, State::Deleting);
		}
		break;
	}
	return true;
}

void Automation::Impl::transition(Job job, State next, QString detail) {
	if (job.statusClosed || ClosesStatusDrafts(job.state) || ClosesStatusDrafts(next)) {
		job.statusClosed = true;
		cancelStatusDraft(job.target.peer);
	} else if (const auto watch = _statusWatches.find(job.target.peer);
		watch != _statusWatches.end() && watch->job.acceptedAt == job.acceptedAt) {
		watch->job.state = next;
	}
	job.state = next;
	if (next == State::Exporting) {
		job.partialHistory = false;
		job.rescanRestarts = 0;
	}
	job.deleteMaxId.reset();
	job.confirm.clear();
	job.updatedAt = std::max(Now(), job.updatedAt);
	job.detail = std::move(detail);
	if (next == State::Attention) {
		auto &run = _runs[job.target.peer];
		if (run.acceptedAt != job.acceptedAt) {
			run = ExportRun{ job.acceptedAt, fullFolder(job) };
		}
		run.pendingAttention = job;
		run.interruptDeletion();
		run.mediaWatch.reset();
		if (const auto id = ParsePeer(job.target.peer)) {
			_manager.setAutomationAttention(_session->data().peer(id), run.folder, job.detail);
		}
		if (run.rightsRequest) {
			cancelRpc(base::take(run.rightsRequest));
		}
		if (run.started) {
			_manager.stopAutomation(run.folder);
		}
		savePendingState(run);
		return;
	}
	const auto disk = store();
	work([=] { return disk.update(job); }, [=](bool ok) {
		if (ok && next == State::Done) {
			_runs.remove(job.target.peer);
			return;
		}
		auto &run = _runs[job.target.peer];
		if (ok) {
			if (next == State::Exporting || next == State::Exported) {
				const auto confirmations = run.confirmations;
				run = ExportRun{ job.acceptedAt, fullFolder(job) };
				run.confirmations = confirmations;
			} else {
				run.transitionRetry = {};
			}
			return;
		}
		run.transitionRetry.failed(MonotonicNow(), 10'000);
		if (run.transitionRetry.exhausted()) {
			run.transitionRetry = {};
			run.failedWait = WaitReason::JobFile;
		}
	}, &job);
}

void Automation::Impl::savePendingState(const ExportRun &run) {
	const auto attention = run.pendingAttention.has_value();
	const auto job = attention ? *run.pendingAttention : *run.pendingLeave;
	const auto disk = store();
	const auto generation = _generation;
	// Only persist the known outcome. A failed write cannot restart Telegram work.
	work([=] {
		return attention ? disk.update(job)
			: disk.confirmGroupDeletion(job, *job.deleteMaxId, GroupDeletion::Left);
	}, [=](bool ok) {
		const auto i = _runs.find(job.target.peer);
		if (generation != _generation || i == _runs.end() || i->acceptedAt != job.acceptedAt) {
			return;
		}
		if (!ok) {
			i->finalWriteRetry.failed(MonotonicNow(), 10'000);
		} else if (attention) {
			_runs.erase(i);
		} else {
			i->pendingLeave.reset();
			i->finalWriteRetry = {};
		}
	}, &job, true);
}

void Automation::Impl::finishDeletion(const Job &job, const ExportRun &run) {
	const auto disk = store();
	const auto generation = _generation;
	const auto bound = run.groupHistoryDeleted
		? (run.rescanMaxId ? run.rescanMaxId : job.deleteMaxId) : std::nullopt;
	work([=] { return disk.finishDeletion(job, bound); }, [=](bool ok) {
		const auto i = _runs.find(job.target.peer);
		if (generation != _generation || i == _runs.end() || i->acceptedAt != job.acceptedAt) {
			return;
		}
		if (ok) {
			_runs.erase(i);
		} else {
			i->finalWriteRetry.failed(MonotonicNow(), 10'000);
		}
	}, &job, true);
}

void Automation::Impl::checkDeletionState(const Job &job, not_null<PeerData*> peer) {
	auto &run = _runs[job.target.peer];
	run.rightsRequest = sendRpc(MTPupdates_GetState(), [=](const MTPupdates_State &state) {
		auto &run = _runs[job.target.peer];
		run.rightsRequest = 0;
		const auto &version = state.c_updates_state();
		auto &updates = _session->updates();
		if (version.vpts().v > updates.pts() || version.vseq().v > updates.seq()) {
			run.stateRetry = {};
			run.waits.clear(WaitReason::AccountState);
			run.historyChanged = true;
			updates.getDifference();
		} else if (version.vpts().v == updates.pts() && version.vseq().v == updates.seq()) {
			run.stateRetry = {};
			run.waits.clear(WaitReason::AccountState);
			if (!_fileWork && matchesRescan(peer, run) && commandsReady(peer->id, run)) {
				if (const auto authorization = base::take(run.preparedVerdict)) {
					sendDeletion(job, peer, *authorization);
				}
			}
		} else {
			run.stateRetry.failed(MonotonicNow(), 15'000);
			run.waits.observe(WaitReason::AccountState, true, MonotonicNow());
			if (run.stateRetry.exhausted()) {
				run.failedWait = WaitReason::AccountState;
			}
		}
	}, [=](const MTP::Error &error) {
		auto &run = _runs[job.target.peer];
		run.rightsRequest = 0;
		run.stateRetry.failed(MonotonicNow(), std::max(15'000LL, FloodDelay(error)));
		run.waits.observe(WaitReason::AccountState, true, MonotonicNow());
		if (run.stateRetry.exhausted()) {
			run.failedWait = WaitReason::AccountState;
		}
	});
}

void Automation::Impl::checkTop(const Job &job, not_null<PeerData*> peer) {
	auto &run = _runs[job.target.peer];
	run.rightsRequest = sendRpc(MTPmessages_GetHistory(
		peer->input(),
		MTP_int(0),
		MTP_int(0),
		MTP_int(0),
		MTP_int(1),
		MTP_int(0),
		MTP_int(0),
		MTP_long(0)
	), [=](const MTPmessages_Messages &result) {
		auto &run = _runs[job.target.peer];
		run.rightsRequest = 0;
		result.match([&](const MTPDmessages_messagesNotModified &) {
			run.headRetry.failed(MonotonicNow(), 15'000);
			run.waits.observe(WaitReason::HistoryHead, true, MonotonicNow());
			if (run.headRetry.exhausted()) {
				run.failedWait = WaitReason::HistoryHead;
			}
		}, [&](const auto &page) {
			run.headRetry = {};
			run.waits.clear(WaitReason::HistoryHead);
			const auto &messages = page.vmessages().v;
			const auto top = messages.isEmpty() ? 0 : int(IdFromMessage(messages.front()).bare);
			run.historyChanged |= top != *run.rescanMaxId;
			if constexpr (requires { page.vpts(); }) {
				if (!run.channelVersion.matches(page.vpts().v)) {
					run.historyChanged = true;
					if (const auto channel = peer->asChannel()) {
						_session->updates().synchronizeChannelHistory(channel);
					}
				}
			} else if (peer->isChannel()) {
				run.historyChanged = true;
			}
			if (run.preparedVerdict && matchesRescan(peer, run) && commandsReady(peer->id, run)) {
				checkDeletionState(job, peer);
			}
		});
	}, [=](const MTP::Error &error) {
		auto &run = _runs[job.target.peer];
		run.rightsRequest = 0;
		if (Api::IsHistoryAccessError(error)) {
			run.accessLost = true;
		} else {
			run.headRetry.failed(MonotonicNow(), std::max(15'000LL, FloodDelay(error)));
			run.waits.observe(WaitReason::HistoryHead, true, MonotonicNow());
			if (run.headRetry.exhausted()) {
				run.failedWait = WaitReason::HistoryHead;
			}
		}
	});
}

bool Automation::Impl::prepareDeletion(const Job &job, not_null<PeerData*> peer) {
	refreshConfig();
	if (_activeConfigRevision != _configRevision) {
		return false;
	}
	const auto disk = store();
	const auto config = _config;
	const auto revision = _activeConfigRevision;
	const auto maxId = *_runs[job.target.peer].rescanMaxId;
	_runs[job.target.peer].preparedVerdict.reset();
	work([=] {
		if (AutomationDisk::ReadConfig() != config || !disk.armDeletion(job, maxId)) {
			return std::optional<ArmedDeletion>();
		}
		const auto manifest = disk.manifest(job);
		auto bytes = disk.verdictBytes(job);
		auto verdict = ParseVerdict(QJsonDocument::fromJson(bytes).object());
		return verdict && Covers(*verdict, job, manifest)
			? std::optional(ArmedDeletion{ std::move(*verdict), std::move(bytes) })
			: std::nullopt;
	}, [=](std::optional<ArmedDeletion> authorization) {
		refreshConfig();
		if (revision != _configRevision) {
			return;
		}
		auto &run = _runs[job.target.peer];
		if (!authorization) {
			restartExport(job, run, true);
		} else if (matchesRescan(peer, run) && commandsReady(peer->id, run)
			&& run.confirmation.action(job, &authorization->verdict, true, Now(), MonotonicNow())
				== ConfirmationAction::Ready) {
			run.preparedVerdict = std::move(authorization);
			checkTop(job, peer);
		}
	}, &job);
	return true;
}

void Automation::Impl::sendDeletion(
		const Job &job,
		not_null<PeerData*> peer,
		const ArmedDeletion &authorization) {
	auto &run = _runs[job.target.peer];
	if (_fileFailures.contains(job.target.peer) || _stalledFiles.contains(job.target.peer)
		|| run.failedWait || run.savingState()) {
		return;
	}
	if (Protected(peer)) {
		transition(job, State::Attention, u"Этот чат нельзя удалить"_q);
		return;
	}
	const auto group = peerIsChat(peer->id);
	const auto maxId = *run.rescanMaxId;
	const auto emptyHistory = (maxId == 0);
	const auto leaveGroup = group && job.groupDeletion == GroupDeletion::None;
	const auto step = leaveGroup ? DeleteStep::GroupLeave
		: emptyHistory ? DeleteStep::EmptyHistory : DeleteStep::History;
	const auto retained = _manager.recheckDisplayCoverage(run.folder, authorization.verdict);
	if (!retained) {
		transition(job, State::Attention, u"Не все отображаемые видео подтверждены перед удалением"_q);
		return;
	}
	auto requestMaxId = maxId;
	if (emptyHistory) {
		auto ids = QVector<qint64>();
		for (const auto &id : *retained) {
			if (id.peer == peer->id) {
				ids.push_back(id.msg.bare);
			}
		}
		const auto bound = EmptyHistoryDeleteBound(peer->isUser(), ids);
		if (!bound) {
			transition(job, State::Attention, u"Нет проверенной границы для удаления пустого чата"_q);
			return;
		}
		requestMaxId = *bound;
	}
	// No worker hop or manifest read after the final Telegram checks.
	const auto disk = store();
	const auto unchanged = disk.verdictUnchanged(job, authorization.verdictBytes);
	refreshConfig();
	if (!unchanged || _activeConfigRevision != _configRevision
		|| !disk.deletionStillArmed(job, maxId)
		|| !run.confirmation.consume(job, authorization.verdict, Now(), MonotonicNow())) {
		return;
	}
	run.deleteResponseDeadline = MonotonicNow() + 60'000;
	run.deleteRequest = _session->api().deleteConversationStep(
		peer, step, requestMaxId, [=] {
			const auto &run = _runs[job.target.peer];
			return _manager.recheckDisplayCoverage(run.folder, authorization.verdict).has_value();
		}, [=](DeleteResult result, const MTP::Error *error) {
			auto &run = _runs[job.target.peer];
			run.deleteRequest = 0;
			const auto now = MonotonicNow();
			if (result == DeleteResult::CoverageChanged) {
				run.displayCleanupFailed = true;
				return;
			}
			if (now >= run.deleteResponseDeadline) {
				run.interruptDeletion();
				run.recovery.start(now);
				return;
			}
			if (result == DeleteResult::Done) {
				// The RPC confirmed the server operation, not the local
				// attachments. Shared previews can change while it is in flight.
				const auto retained = _manager.recheckDisplayCoverage(run.folder, authorization.verdict);
				if (!retained || (emptyHistory && run.rescanChanged())) {
					run.displayCleanupFailed = true;
					return;
				}
				_session->api().applyConversationDeletion(peer, step, requestMaxId);
				if (!retained->empty()) {
					// Unloading history notifies listeners synchronously.
					// Recheck before destroying the retained messages too.
					const auto stillCovered = _manager.recheckDisplayCoverage(
						run.folder, authorization.verdict);
					if (!stillCovered || *stillCovered != *retained) {
						run.displayCleanupFailed = true;
						return;
					}
					auto &data = _session->data();
					auto items = std::vector<not_null<HistoryItem*>>();
					items.reserve(retained->size());
					for (const auto &id : *retained) {
						const auto item = data.message(id);
						if (!item || !item->isDeletedByOther()) {
							run.displayCleanupFailed = true;
							return;
						}
						items.push_back(item);
					}
					data.destroyMessagesWithCacheCleanup(items);
				}
				if (group) {
					run.groupHistoryDeleted = true;
				} else {
					run.deleted = true;
				}
			} else if (result == DeleteResult::GroupLeft) {
				run.pendingLeave = job;
				run.pendingLeave->deleteMaxId = maxId;
			} else if (result == DeleteResult::MoreHistory) {
				run.pendingPartial = true;
				run.historyChanged = true;
			} else if (result == DeleteResult::Failed) {
				if (error && FloodDelay(*error)) {
					run.nextDelete = now + FloodDelay(*error);
					run.waits.observe(WaitReason::DeletionFlood, true, now);
				} else if (error && MTP::IsTemporaryError(*error)) {
					run.interruptDeletion();
				} else {
					run.deleteFailed = true;
				}
			}
		});
}

bool Automation::Impl::reconcileDeletion(const Job &job, ExportRun &run, PeerId id) {
	const auto now = MonotonicNow();
	run.recovery.start(now);
	if (run.rightsRequest && run.recovery.probeExpired(now)) {
		cancelRpc(base::take(run.rightsRequest));
		run.recovery.retry(now);
	}
	// Empty history already predated the RPC. A probe cannot prove that
	// Telegram accepted deletion, or that the in-memory items were cleared.
	if (job.deleteMaxId == 0 || run.deleteFailed || run.recovery.exhausted(now) || !id) {
		transition(job, State::Attention, WaitDetail(WaitReason::DeletionOutcome));
		return true;
	}
	if (run.rightsRefreshed) {
		transition(job, State::Exported);
		return true;
	}
	if (!connected() || run.rightsRequest || !run.recovery.ready(now)) {
		return false;
	}
	if (const auto peer = resolve(id)) {
		run.recovery.sent(now);
		refreshRights(peer, run, job);
	} else if (resolutionExhausted(id)) {
		if (peerIsChannel(id) && _resolving.value(id).inaccessible) {
			transition(job, State::Done);
		} else {
			transition(job, State::Attention, WaitDetail(WaitReason::DeletionOutcome));
		}
		return true;
	}
	return false;
}

void Automation::Impl::refreshRights(not_null<PeerData*> peer, ExportRun &run, const Job &job) {
	const auto key = job.target.peer;
	const auto accepted = run.acceptedAt;
	const auto recovering = RecoveringDeletion(job, &run);
	const auto failed = [=](const MTP::Error &error) {
		const auto i = _runs.find(key);
		if (i == _runs.end() || i->acceptedAt != accepted) {
			return;
		}
		i->rightsRequest = 0;
		if (!connected() || MTP::IsTemporaryError(error)) {
			if (recovering) {
				i->recovery.retry(MonotonicNow(), FloodDelay(error));
			} else {
				i->rightsRetry.failed(MonotonicNow(), std::max(15'000LL, FloodDelay(error)));
				i->waits.observe(WaitReason::Rights, true, MonotonicNow());
				if (i->rightsRetry.exhausted()) {
					i->failedWait = WaitReason::Rights;
				}
			}
		} else if (recovering && peerIsChannel(peer->id) && IsInaccessible(error)) {
			i->deleted = true;
		} else if (!recovering && Api::IsHistoryAccessError(error)) {
			i->accessLost = true;
		} else if (recovering) {
			i->deleteFailed = true;
		} else {
			i->failedWait = WaitReason::Rights;
		}
	};
	const auto received = [=](const MTPmessages_Chats &result) {
		const auto i = _runs.find(key);
		if (i == _runs.end() || i->acceptedAt != accepted) {
			return;
		}
		i->rightsRequest = 0;
		auto present = false;
		auto channelForbidden = false;
		result.match([&](const auto &data) {
			_session->data().processChats(data.vchats());
			for (const auto &chat : data.vchats().v) {
				chat.match([&](const MTPDchat &chat) {
					present |= peer->id == PeerId(ChatId(chat.vid().v));
				}, [&](const MTPDchatForbidden &chat) {
					present |= (recovering || job.groupDeletion == GroupDeletion::Left)
						&& peer->id == PeerId(ChatId(chat.vid().v));
				}, [&](const MTPDchannel &channel) {
					present |= peer->id == PeerId(ChannelId(channel.vid().v));
				}, [&](const MTPDchannelForbidden &channel) {
					channelForbidden |= peer->id == PeerId(ChannelId(channel.vid().v));
				}, [](const auto &) {});
			}
		});
		const auto chat = peer->asChat();
		const auto channel = peer->asChannel();
		const auto member = present && (chat ? chat->amIn() : channel->amIn());
		i->deleted = recovering && channel && (channelForbidden || (present && !member));
		i->rightsRefreshed = recovering ? member : present;
		i->deleteFailed = recovering && !present && chat;
		if (!recovering && !present) {
			i->failedWait = WaitReason::Rights;
		} else if (!recovering) {
			i->rightsRetry = {};
			i->waits.clear(WaitReason::Rights);
		}
		if (recovering && channel && !present && !channelForbidden) {
			i->recovery.retry(MonotonicNow());
		}
		if (recovering && chat && present && !member) {
			i->pendingLeave = job;
		}
	};
	const auto chat = peer->asChat();
	if (chat && (!recovering || job.groupDeletion == GroupDeletion::None)) {
		run.rightsRequest = sendRpc(MTPmessages_GetChats(
			MTP_vector<MTPlong>({ chat->inputChat() })
		), received, failed);
	} else if (const auto channel = peer->asChannel()) {
		run.rightsRequest = sendRpc(MTPchannels_GetChannels(
			MTP_vector<MTPInputChannel>({ channel->inputChannel() })
		), received, failed);
	} else if (recovering) {
		const auto offset = BoundedHistoryOffset(*job.deleteMaxId);
		run.rightsRequest = sendRpc(MTPmessages_GetHistory(
			peer->input(),
			MTP_int(offset),
			MTP_int(0),
			MTP_int(0),
			MTP_int(1),
			MTP_int(offset),
			MTP_int(0),
			MTP_long(0)
		), [=](const MTPmessages_Messages &result) {
			const auto i = _runs.find(key);
			if (i == _runs.end() || i->acceptedAt != accepted) {
				return;
			}
			i->rightsRequest = 0;
			result.match([&](const MTPDmessages_messagesNotModified &) {
				i->recovery.retry(MonotonicNow());
			}, [&](const auto &page) {
				const auto empty = page.vmessages().v.isEmpty();
				if (empty && chat) {
					i->groupHistoryDeleted = true;
				} else {
					i->deleted = empty;
					i->rightsRefreshed = !empty;
				}
			});
		}, failed);
	} else {
		run.rightsRefreshed = true;
	}
}

bool Automation::Impl::processSaved(const Observation &observed) {
	if (!_cursor.observationTopId || !connected() || _savedRequest) {
		return false;
	}
	if (!_savedCommands.isEmpty() && _nextSavedAccept <= MonotonicNow()) {
		persistSaved(_savedCommands.front());
		return true;
	}
	if (_savedCommands.isEmpty() && _savedProgress > _cursor.id && _nextSavedAccept <= MonotonicNow()) {
		advanceSavedCursor(_savedProgress);
		return true;
	}
	for (const auto &command : _cursor.pending) {
		const auto id = ParsePeer(command.peer);
		if (!id || _savedPeerRetry.value(command.id) > MonotonicNow()
			|| blocksCommand(observed, command.peer)) {
			continue;
		}
		if (const auto peer = resolve(id, RetryMode::Repeating)) {
			remember(peer);
			acceptSaved(command, peer->name());
			return true;
		}
		const auto lookup = _resolving.constFind(id);
		if (lookup != _resolving.cend()
			&& (lookup->directAnswered || lookup->retry.hasFailedBurst())
			&& command.replyTo > 0 && !peerIsChat(id)) {
			resolveSavedContext(command, id);
		}
	}
	const auto now = MonotonicNow();
	if (_savedCommands.isEmpty() && _savedProgress <= _cursor.id
		&& _nextSaved <= now && _savedRetry.ready(now)
		&& (!_savedSync.ready() || _nextSavedPoll <= now)
		&& _session->updates().historyUpdatesReady()) {
		_savedMessages.clear();
		_savedQueryRevision = _savedSync.revision();
		_savedHighWater = _cursor.id;
		fetchSaved(0);
	}
	return false;
}

void Automation::Impl::resolveSavedContext(const SavedCommand &command, PeerId id) {
	if (_savedContextRequest || !_savedContextRetry[command.id].ready(MonotonicNow())) {
		return;
	}
	const auto retry = [=](qint64 delay) {
		// Direct lookup may have already resolved and accepted the same reply.
		if (const auto i = _savedContextRetry.find(command.id); i != _savedContextRetry.end()) {
			i->failed(MonotonicNow(), std::max(60'000LL, delay));
		}
	};
	const auto finished = [=] {
		_savedContextRequest = 0;
		const auto peer = _session->data().peerLoaded(id);
		if (peer && peer->input().type() != mtpc_inputPeerEmpty) {
			_savedContextRetry.remove(command.id);
		} else {
			retry(0);
		}
	};
	const auto failed = [=](const MTP::Error &error) {
		_savedContextRequest = 0;
		retry(FloodDelay(error));
	};
	if (peerIsUser(id)) {
		_savedContextRequest = sendRpc(MTPusers_GetUsers(MTP_vector<MTPInputUser>({
			MTP_inputUserFromMessage(
				MTP_inputPeerSelf(), MTP_int(command.replyTo), MTP_long(peerToUser(id).bare)),
		})), [=](const MTPVector<MTPUser> &users) {
			_session->data().processUsers(users);
			finished();
		}, failed);
	} else if (peerIsChannel(id)) {
		_savedContextRequest = sendRpc(MTPchannels_GetChannels(MTP_vector<MTPInputChannel>({
			MTP_inputChannelFromMessage(
				MTP_inputPeerSelf(), MTP_int(command.replyTo), MTP_long(peerToChannel(id).bare)),
		})), [=](const MTPmessages_Chats &chats) {
			chats.match([&](const auto &data) {
				_session->data().processChats(data.vchats());
			});
			finished();
		}, failed);
	}
}

void Automation::Impl::readSaved(QVector<int> ids, Fn<void(QVector<SavedMessage>)> done) {
	auto inputs = QVector<MTPInputMessage>();
	for (const auto id : ids) {
		inputs.push_back(MTP_inputMessageID(MTP_int(id)));
	}
	_savedRequest = sendRpc(MTPmessages_GetMessages(
		MTP_vector<MTPInputMessage>(inputs)
	), [=, done = std::move(done)](const MTPmessages_Messages &result) {
		_savedRequest = 0;
		result.match([&](const MTPDmessages_messagesNotModified &) {
			savedFetchFailed();
		}, [&](const auto &page) {
			_session->data().processUsers(page.vusers());
			_session->data().processChats(page.vchats());
			auto messages = QVector<SavedMessage>();
			for (const auto &message : page.vmessages().v) {
				const auto id = int(IdFromMessage(message).bare);
				if (ids.contains(id) && message.type() != mtpc_messageEmpty) {
					messages.push_back(message.type() == mtpc_message
						? ParseSaved(message.c_message(), _session->userPeerId())
						: SavedMessage{ id });
				}
			}
			done(std::move(messages));
		});
	}, [=](const MTP::Error &error) {
		savedFetchFailed(FloodDelay(error));
	});
}

void Automation::Impl::persistSaved(const SavedCommand &command) {
	const auto disk = store();
	work([=] {
		return disk.queueSaved(command) ? std::optional(disk.savedCursor()) : std::nullopt;
	}, [=](std::optional<SavedCursor> cursor) {
		if (cursor) {
			updateSavedCursor(std::move(*cursor));
		} else {
			_nextSavedAccept = MonotonicNow() + 10000;
		}
	});
}

void Automation::Impl::acceptSaved(const SavedCommand &command, const QString &title) {
	const auto disk = store();
	cancelStatusDraft(command.peer);
	work([=] {
		const auto accepted = disk.acceptSaved(command, title);
		return std::make_pair(accepted, disk.savedCursor());
	}, [=](auto result) {
		if (result.first.job) {
			attach(*result.first.job);
		}
		if (result.first.handled) {
			_savedPeerRetry.remove(command.id);
			_savedContextRetry.remove(command.id);
		} else {
			_savedPeerRetry[command.id] = MonotonicNow() + 10000;
		}
		updateSavedCursor(std::move(result.second));
	});
}

void Automation::Impl::advanceSavedCursor(int id) {
	const auto disk = store();
	work([=] {
		return disk.advanceSavedCursor(id) ? std::optional(disk.savedCursor()) : std::nullopt;
	}, [=](std::optional<SavedCursor> cursor) {
		if (cursor) {
			updateSavedCursor(std::move(*cursor));
		} else {
			_nextSavedAccept = MonotonicNow() + 10000;
		}
	});
}

void Automation::Impl::updateSavedCursor(SavedCursor cursor) {
	_cursor = std::move(cursor);
	while (!_savedCommands.isEmpty() && _savedCommands.front().id <= _cursor.id) {
		_savedCommands.removeFirst();
	}
}

void Automation::Impl::fetchSavedObservation() {
	_savedRequest = sendRpc(MTPmessages_GetHistory(
		MTP_inputPeerSelf(),
		MTP_int(0),
		MTP_int(0),
		MTP_int(0),
		MTP_int(1),
		MTP_int(0),
		MTP_int(0),
		MTP_long(0)
	), [=](const MTPmessages_Messages &result) {
		_savedRequest = 0;
		result.match([&](const MTPDmessages_messagesNotModified &) {
			_savedObservationRetry.failed(MonotonicNow(), 15'000);
		}, [&](const auto &page) {
			const auto &messages = page.vmessages().v;
			const auto top = messages.isEmpty() ? 0 : int(IdFromMessage(messages.front()).bare);
			if (top < 0 || (!top && !messages.isEmpty())) {
				_savedObservationRetry.failed(MonotonicNow(), 15'000);
			} else {
				_savedObservationTopId = top;
			}
		});
	}, [=](const MTP::Error &error) {
		_savedRequest = 0;
		_savedObservationRetry.failed(MonotonicNow(), std::max(15'000LL, FloodDelay(error)));
	});
}

void Automation::Impl::fetchSaved(int offset) {
	_savedRequest = sendRpc(MTPmessages_GetHistory(
		MTP_inputPeerSelf(),
		MTP_int(offset),
		MTP_int(0),
		MTP_int(0),
		MTP_int(100),
		MTP_int(0),
		MTP_int(_cursor.id),
		MTP_long(0)
	), [=](const MTPmessages_Messages &result) {
		_savedRequest = 0;
		receiveSaved(result, offset);
	}, [=](const MTP::Error &error) {
		savedFetchFailed(FloodDelay(error));
	});
}

void Automation::Impl::savedFetchFailed(qint64 delay) {
	_savedRequest = 0;
	_savedSync.invalidate();
	const auto now = MonotonicNow();
	_savedRetry.failed(now, std::max(15'000LL, delay));
	if (_savedRetry.exhausted()) {
		_nextSaved = now + std::max(600'000LL, delay);
		_savedRetry = {};
	}
}

void Automation::Impl::receiveSaved(const MTPmessages_Messages &result, int offset) {
	if (result.type() == mtpc_messages_messagesNotModified) {
		// The history request used hash zero, so this is not a complete page.
		savedFetchFailed();
		return;
	}
	auto minimum = std::numeric_limits<int>::max();
	auto reached = false;
	result.match([](const MTPDmessages_messagesNotModified &) {
	}, [&](const auto &page) {
		_session->data().processUsers(page.vusers());
		_session->data().processChats(page.vchats());
		for (const auto &message : page.vmessages().v) {
			message.match([&](const MTPDmessage &data) {
				const auto id = data.vid().v;
				minimum = std::min(minimum, id);
				_savedHighWater = std::max(_savedHighWater, id);
				if (!_cursor.precedes(id)) {
					reached = true;
					return;
				}
				auto candidate = ParseSaved(data, _session->userPeerId());
				if (candidate.authoredBySelf && !candidate.forwarded && candidate.replyTo > 0
					&& candidate.replyTo < id && IsCommand(candidate.text)) {
					_savedMessages.push_back(std::move(candidate));
				}
			}, [&](const auto &data) {
				minimum = std::min(minimum, data.vid().v);
				_savedHighWater = std::max(_savedHighWater, data.vid().v);
			});
		}
	});
	if (!reached && minimum > _cursor.id && minimum < std::numeric_limits<int>::max()) {
		if (!offset || minimum < offset) {
			fetchSaved(minimum);
		} else {
			savedFetchFailed();
		}
		return;
	}
	auto replies = QSet<int>();
	for (const auto &candidate : _savedMessages) {
		replies.insert(candidate.replyTo);
	}
	fetchSavedReplies(replies.values());
}

void Automation::Impl::fetchSavedReplies(QVector<int> ids) {
	if (ids.isEmpty()) {
		if (!_session->updates().historyUpdatesReady() || !_savedSync.finish(_savedQueryRevision)) {
			_savedMessages.clear();
			savedFetchFailed();
			return;
		}
		_savedRetry = {};
		_savedCommands = MatchSaved(base::take(_savedMessages), _cursor.id);
		_savedProgress = _savedHighWater;
		_nextSavedPoll = MonotonicNow() + 15000;
		return;
	}
	auto batch = ids.mid(0, 100);
	ids.remove(0, batch.size());
	readSaved(std::move(batch), [=, ids = std::move(ids)](QVector<SavedMessage> messages) mutable {
		for (auto &message : messages) {
			if (message.forwarded) {
				_savedMessages.push_back(std::move(message));
			}
		}
		fetchSavedReplies(std::move(ids));
	});
}

void Automation::Impl::advanceDialogLookup(qint64 now, RetryMode mode) {
	if (_dialogFolder >= 0 && _dialogFolder < 2
		&& !_dialogRequest
		&& _dialogRetry.ready(now, mode)) {
		lookupDialogs();
	}
}

void Automation::Impl::lookupDialogs() {
	using Flag = MTPmessages_GetDialogs::Flag;
	_dialogRequest = sendRpc(MTPmessages_GetDialogs(
		MTP_flags(Flag::f_folder_id),
		MTP_int(_dialogFolder),
		MTP_int(_dialogDate),
		MTP_int(_dialogMsg),
		_dialogPeer ? _dialogPeer->input() : MTP_inputPeerEmpty(),
		MTP_int(100),
		MTP_long(0)
	), [=](const MTPmessages_Dialogs &result) {
		_dialogRequest = 0;
		receiveDialogs(result);
	}, [=](const MTP::Error &error) {
		_dialogRequest = 0;
		dialogFetchFailed(FloodDelay(error));
	});
}

void Automation::Impl::dialogFetchFailed(qint64 delay) {
	_dialogRetry.failed(MonotonicNow(), std::max(15'000LL, delay));
}

void Automation::Impl::receiveDialogs(const MTPmessages_Dialogs &result) {
	const auto load = [&](const auto &data) {
		_session->data().processUsers(data.vusers());
		_session->data().processChats(data.vchats());
	};
	auto paging = false;
	auto complete = false;
	result.match([&](const MTPDmessages_dialogsSlice &data) {
		load(data);
		const auto &dialogs = data.vdialogs().v;
		complete = dialogs.isEmpty();
		const auto &messages = data.vmessages().v;
		for (auto i = dialogs.crbegin(); i != dialogs.crend(); ++i) {
			if (i->type() != mtpc_dialog) {
				continue;
			}
			const auto &dialog = i->c_dialog();
			const auto peer = peerFromMTP(dialog.vpeer());
			const auto id = MsgId(dialog.vtop_message().v);
			for (const auto &message : messages) {
				if (PeerFromMessage(message) != peer || IdFromMessage(message) != id) {
					continue;
				}
				const auto date = DateFromMessage(message);
				const auto loaded = _session->data().peerLoaded(peer);
				if (date && loaded
					&& (date != _dialogDate || id != _dialogMsg || loaded != _dialogPeer)) {
					_dialogDate = date;
					_dialogMsg = id;
					_dialogPeer = loaded;
					paging = true;
					return;
				}
			}
		}
	}, [&](const MTPDmessages_dialogs &data) {
		load(data);
		complete = true;
	}, [](const MTPDmessages_dialogsNotModified &) {});
	if (paging || complete) {
		_dialogRetry = {};
	}
	if (!paging && complete) {
		++_dialogFolder;
		_dialogDate = 0;
		_dialogMsg = MsgId();
		_dialogPeer = nullptr;
	} else if (!paging) {
		dialogFetchFailed();
	}
}

PeerData *Automation::Impl::resolve(PeerId id, RetryMode mode) {
	const auto loaded = [=]() -> PeerData* {
		const auto peer = _session->data().peerLoaded(id);
		return (peer && peer->input().type() != mtpc_inputPeerEmpty) ? peer : nullptr;
	};
	if (const auto peer = loaded()) {
		if (const auto i = _resolving.find(id); i != _resolving.end()) {
			if (i->request) {
				cancelRpc(i->request);
			}
			_resolving.erase(i);
		}
		return peer;
	}
	if (!connected()) {
		return nullptr;
	}
	auto &lookup = _resolving[id];
	const auto now = MonotonicNow();
	if (mode == RetryMode::Repeating && _dialogRetry.hasFailedBurst()
		&& (lookup.directAnswered || lookup.retry.hasFailedBurst())) {
		advanceDialogLookup(now, mode);
	}
	if (lookup.request || lookup.directAnswered || !lookup.retry.ready(now, mode)) {
		return nullptr;
	}
	const auto hash = _session->local().readPref<QString>(
		(u"gugram-peer-"_q + PeerString(id)).toStdString()).toULongLong();
	const auto tryDialogs = [=] {
		if (!loaded() && (_dialogFolder == -1 || _dialogFolder == 2)) {
			_dialogFolder = 0;
			_dialogRetry = {};
		}
	};
	const auto answered = [=](bool inaccessible) {
		auto &lookup = _resolving[id];
		lookup.request = 0;
		lookup.directAnswered = true;
		lookup.inaccessible = inaccessible;
		tryDialogs();
	};
	const auto fallback = [=](const MTP::Error &error) {
		if (IsPeerLookupMiss(error)) {
			answered(hash && peerIsChannel(id) && IsInaccessible(error));
		} else {
			auto &lookup = _resolving[id];
			lookup.request = 0;
			if (lookup.retry.failed(MonotonicNow(), std::max(15'000LL, FloodDelay(error)))) {
				tryDialogs();
			}
		}
	};
	const auto received = [=](const MTPmessages_Chats &chats) {
		chats.match([&](const auto &data) {
			_session->data().processChats(data.vchats());
		});
		answered(false);
	};
	if (peerIsUser(id)) {
		lookup.request = sendRpc(MTPusers_GetUsers(MTP_vector<MTPInputUser>({
			MTP_inputUser(MTP_long(peerToUser(id).bare), MTP_long(hash)),
		})), [=](const MTPVector<MTPUser> &users) {
			_session->data().processUsers(users);
			answered(false);
		}, fallback);
	} else if (peerIsChat(id)) {
		lookup.request = sendRpc(MTPmessages_GetChats(MTP_vector<MTPlong>({
			MTP_long(peerToChat(id).bare),
		})), received, fallback);
	} else if (peerIsChannel(id)) {
		lookup.request = sendRpc(MTPchannels_GetChannels(MTP_vector<MTPInputChannel>({
			MTP_inputChannel(MTP_long(peerToChannel(id).bare), MTP_long(hash)),
		})), received, fallback);
	}
	return nullptr;
}

bool Automation::Impl::resolutionExhausted(PeerId id) const {
	const auto lookup = _resolving.value(id);
	return PeerLookupExhausted(connected(),
		lookup.directAnswered || lookup.retry.hasFailedBurst(),
		_dialogFolder == 2 || _dialogRetry.hasFailedBurst());
}

void Automation::Impl::remember(not_null<PeerData*> peer) {
	const auto user = peer->asUser();
	const auto channel = peer->asChannel();
	const auto hash = user ? user->accessHash() : channel ? channel->accessHash() : 0;
	if (hash) {
		_session->local().writePref<QString>(
			(u"gugram-peer-"_q + PeerString(peer->id)).toStdString(),
			QString::number(hash));
	}
}

Automation::Automation(not_null<Main::Session*> session, VideoManager &manager)
: _impl(std::make_unique<Impl>(session, manager)) {
}

Automation::~Automation() = default;

void Automation::accountUpdateGap() {
	_impl->accountUpdateGap();
}

bool Automation::IsStatusDraft(const MTPDdraftMessage &draft) {
	return IsStatusDraftText(qs(draft.vmessage())) && AutomationData::IsStatusDraft(Snapshot(draft));
}

void Automation::cloudDraftCleared(PeerId peer, int date) {
	_impl->cloudDraftCleared(peer, date);
}

void Automation::cloudDraftChanged(PeerId peer, const MTPDdraftMessage &draft) {
	_impl->cloudDraftChanged(peer, draft);
}

void Automation::cloudDraftSkipped(PeerId peer) {
	_impl->cloudDraftSkipped(peer);
}

} // namespace Export
