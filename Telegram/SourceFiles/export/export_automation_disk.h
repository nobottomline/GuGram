#pragma once

#include "export/export_automation_data.h"

namespace Export::AutomationDisk {

using namespace AutomationData;

struct PendingRequest {
	QString file;
	Target target;
};

struct CommandAcceptance {
	bool handled = false;
	std::optional<Job> job;
};

enum class ManifestIssue { None, TooLarge, NotAutomated, Incomplete };

class Store {
public:
	Store(QString root, QString account);
	[[nodiscard]] bool prepare() const;
	[[nodiscard]] QMap<QString, Job> jobs() const;
	[[nodiscard]] QVector<PendingRequest> requests() const;
	[[nodiscard]] CommandAcceptance acceptRequest(
		const Target &target,
		const QString &title,
		const QString &token) const;
	void recoverCommands() const;
	[[nodiscard]] bool queueDraft(const QString &peer, const DraftVersion &draft) const;
	[[nodiscard]] QVector<std::pair<QString, int>> pendingDrafts() const;
	[[nodiscard]] CommandAcceptance acceptDraft(
		const QString &peer,
		const QString &title,
		int date) const;
	[[nodiscard]] bool queueSaved(const SavedCommand &command) const;
	[[nodiscard]] CommandAcceptance acceptSaved(
		const SavedCommand &command,
		const QString &title) const;
	[[nodiscard]] bool update(const Job &job) const;
	[[nodiscard]] bool requestDeletionConfirmation(const Job &job, const QString &nonce) const;
	[[nodiscard]] bool armDeletion(const Job &job, int maxId) const;
	[[nodiscard]] bool deletionStillArmed(const Job &job, int maxId) const;
	[[nodiscard]] bool confirmGroupDeletion(
		const Job &job,
		int maxId,
		AutomationData::GroupDeletion phase) const;
	[[nodiscard]] bool confirmPartialDeletion(const Job &job, int maxId) const;
	[[nodiscard]] bool finishDeletion(Job job, std::optional<int> confirmedGroupBound) const;
	[[nodiscard]] bool acknowledge(const QString &file, bool reject) const;
	[[nodiscard]] std::optional<Verdict> verdict(const Job &job) const;
	[[nodiscard]] QString statusText(const Job &job) const;
	[[nodiscard]] StatusDraftRecord statusDraft(const Job &job) const;
	[[nodiscard]] bool saveStatusDraft(const Job &job, const StatusDraftRecord &state) const;
	[[nodiscard]] QByteArray verdictBytes(const Job &job, qint64 limit = kJsonFileMaxBytes) const;
	[[nodiscard]] bool verdictUnchanged(const Job &job, const QByteArray &authorized) const;
	[[nodiscard]] VideoFiles::Manifest manifest(
		const Job &job,
		ManifestIssue *issue = nullptr) const;
	[[nodiscard]] std::optional<SavedCursor> startSavedObservation(std::optional<int> topId = std::nullopt) const;
	[[nodiscard]] SavedCursor savedCursor() const;
	[[nodiscard]] bool advanceSavedCursor(int id) const;
	[[nodiscard]] QString folder(const Job &job) const;
	[[nodiscard]] bool forget(const QString &token) const;

private:
	[[nodiscard]] CommandAcceptance accept(
		const Target &target,
		const QString &title,
		const QString &origin,
		const QString &token,
		std::optional<DraftVersion> draft = std::nullopt) const;
	[[nodiscard]] bool recoverCommand(const QString &peer) const;
	[[nodiscard]] bool quarantineCommand(const QString &peer, const QString &file) const;
	[[nodiscard]] std::optional<Job> currentJob(const QString &peer) const;
	[[nodiscard]] QString pendingFile(const QString &peer) const;
	[[nodiscard]] bool prepareDrafts() const;
	[[nodiscard]] QString draftFile(const QString &peer, int date) const;
	[[nodiscard]] QString attentionFile(const QString &peer) const;
	[[nodiscard]] QString statusFile(const Job &job) const;
	[[nodiscard]] std::optional<Job> createJob(
		const Target &target,
		const QString &title,
		const QString &origin,
		const std::optional<Job> &old) const;
	[[nodiscard]] bool validateDestination(Job &job) const;
	[[nodiscard]] bool writeSavedCursor(const SavedCursor &cursor) const;
	[[nodiscard]] QString receiptFile(const QString &token) const;
	[[nodiscard]] QString path(const QString &relative) const;
	[[nodiscard]] QString record(const QString &name) const;
	[[nodiscard]] QString jobFile(const Job &job) const;

	QString _root;
	QString _account;

};

[[nodiscard]] std::optional<Config> ReadConfig();
[[nodiscard]] bool InAutomationRoot(const QString &root, const QString &folder);

} // namespace Export::AutomationDisk
