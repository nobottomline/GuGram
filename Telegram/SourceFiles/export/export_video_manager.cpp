#include "export/export_video_manager.h"

#include "api/api_updates.h"
#include "export/export_automation_disk.h"
#include "export/export_video_extended_media.h"
#include "export/export_video_display.h"
#include "export/export_video_files.h"
#include "export/export_video_migration.h"
#include "export/export_video_rich.h"
#include "export/export_video_scan.h"
#include "main/main_session.h"
#include "main/main_session_settings.h"
#include "data/data_session.h"
#include "data/data_peer.h"
#include "data/data_chat.h"
#include "data/data_channel.h"
#include "data/data_user.h"
#include "data/data_web_page.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "data/data_document.h"
#include "data/data_game.h"
#include "data/data_poll.h"
#include "data/data_star_gift.h"
#include "data/data_stories.h"
#include "data/data_story.h"
#include "data/data_file_origin.h"
#include "data/data_media_types.h"
#include "iv/iv_data.h"
#include "iv/iv_rich_page.h"
#include "storage/file_download_mtproto.h"
#include "storage/storage_account.h"
#include "storage/cache/storage_cache_database.h"
#include "media/streaming/media_streaming_reader.h"
#include "mtproto/sender.h"
#include "core/file_utilities.h"
#include "lang/lang_keys.h"
#include "styles/style_layers.h"
#include "styles/style_boxes.h"
#include "ui/style/style_core_palette.h"
#include "base/power_save_blocker.h"

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QLockFile>
#include <QtCore/QQueue>
#include <QtCore/QSaveFile>
#include <QtCore/QStorageInfo>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtCore/QUuid>
#include <QtCore/QSet>
#include <QtGui/QDesktopServices>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QLabel>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QProgressBar>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QVBoxLayout>

#include <utility>
#include <chrono>
#include <future>

namespace Export {
namespace {

constexpr auto kParallelDownloads = 3;
constexpr auto kParallelScans = 2;
constexpr auto kPageSize = 100;
constexpr auto kMaxAttempts = 3;
constexpr auto kCacheReadTimeout = std::chrono::seconds(15);
constexpr auto kDownloadTimeout = QStringView(u"Telegram stopped sending video data.");
constexpr auto kRetainedUnavailable = QStringView(u"The locally kept video has no complete copy in the media cache.");

QByteArray ReadCache(
		Storage::Cache::Database &cache,
		Storage::Cache::Key key,
		const std::atomic<bool> &cancelled) {
	if (!key || cancelled.load()) {
		return {};
	}
	const auto result = std::make_shared<std::promise<QByteArray>>();
	auto future = result->get_future();
	cache.get(key, [=](QByteArray &&bytes) { result->set_value(std::move(bytes)); });
	const auto deadline = std::chrono::steady_clock::now() + kCacheReadTimeout;
	while (!cancelled.load() && std::chrono::steady_clock::now() < deadline) {
		if (future.wait_for(std::chrono::milliseconds(250)) == std::future_status::ready) {
			return future.get();
		}
	}
	return {};
}

QString CopyCachedVideo(
		Storage::Cache::Database &cache,
		Storage::Cache::Key key,
		Storage::Cache::Database &streamingCache,
		Storage::Cache::Key streamingKey,
		const QString &partial,
		qint64 size,
		const std::atomic<bool> &cancelled,
		bool privateFile) {
	const auto bytes = VideoFiles::CompleteCachePayload(ReadCache(cache, key, cancelled), size);
	if (cancelled.load()) {
		return u"Cancelled"_q;
	}
	auto output = QSaveFile(partial);
	if (!output.open(QIODevice::WriteOnly)
		|| (privateFile && !output.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))) {
		return u"Could not write the video to disk."_q;
	}
	auto writeFailed = false;
	const auto write = [&](const QByteArray &part) {
		if (cancelled.load()) {
			return false;
		}
		writeFailed = (output.write(part) != part.size());
		return !writeFailed;
	};
	const auto copied = !bytes.isEmpty()
		? write(bytes)
		: Media::Streaming::ReadCompleteCachedFile(
			streamingKey,
			size,
			[&](Storage::Cache::Key key) { return ReadCache(streamingCache, key, cancelled); },
			write);
	if (cancelled.load()) {
		return u"Cancelled"_q;
	} else if (writeFailed || (copied && !output.commit())) {
		return u"Could not write the video to disk."_q;
	}
	return copied ? QString() : kRetainedUnavailable.toString();
}

qint64 ScanFloodDelay(const MTP::Error &error) {
	return MTP::IsFloodError(error)
		? std::max(1, error.type().section('_', -1).toInt()) * qint64(1000)
		: 0;
}

bool SourceRequiresBypass(not_null<PeerData*> source) {
	if (const auto user = source->asUser()) {
		return !user->allowsForwarding();
	} else if (const auto chat = source->asChat()) {
		return !chat->allowsForwarding();
	} else if (const auto channel = source->asChannel()) {
		return !channel->allowsForwarding();
	}
	return true;
}

template <typename Block>
void CollectRichReferences(const Block &block, QList<VideoRich::Reference> &references) {
	block.match([&](const auto &data) {
		if constexpr (requires { data.vvideo_id(); }) {
			references.push_back({ data.vvideo_id().v, true });
		} else if constexpr (requires { data.vdocument_id(); }) {
			references.push_back({ data.vdocument_id().v });
		} else if constexpr (MTPDpageBlockUnsupported::Is<decltype(data)>()) {
			references.push_back({ 0, true });
		} else if constexpr (requires { data.vcover(); }) {
			CollectRichReferences(data.vcover(), references);
		} else if constexpr (requires { data.vblocks(); }) {
			for (const auto &child : data.vblocks().v) {
				CollectRichReferences(child, references);
			}
		} else if constexpr (requires { data.vitems(); }) {
			for (const auto &child : data.vitems().v) {
				CollectRichReferences(child, references);
			}
		}
	});
}

template <typename Document>
VideoRich::Kind DescribeDocumentKind(const Document &data, bool automation) {
	auto filenames = QStringList();
	auto videoAttribute = false;
	for (const auto &attribute : data.vattributes().v) {
		if (attribute.type() == mtpc_documentAttributeVideo) {
			videoAttribute = true;
			break;
		} else if (automation && attribute.type() == mtpc_documentAttributeFilename) {
			filenames.push_back(qs(attribute.c_documentAttributeFilename().vfile_name()));
		}
	}
	return VideoRich::DocumentKind(qs(data.vmime_type()), filenames, videoAttribute, automation);
}

VideoRich::Document DescribeDocument(const MTPDocument &document, bool automation) {
	return document.match([&](const MTPDdocument &data) {
		return VideoRich::Document{ data.vid().v, DescribeDocumentKind(data, automation) };
	}, [](const MTPDdocumentEmpty &data) {
		return VideoRich::Document{ data.vid().v };
	});
}

void CountDocumentMedia(
		VideoFiles::ScanSourceStats &stats,
		const MTPDmessageMediaDocument &media) {
	auto attribute = false;
	auto mime = false;
	const auto inspect = [&](const MTPDocument &value) {
		if (value.type() == mtpc_document) {
			const auto &document = value.c_document();
			attribute |= ranges::any_of(document.vattributes().v, [](const auto &entry) {
				return entry.type() == mtpc_documentAttributeVideo;
			});
			mime |= qs(document.vmime_type()).trimmed().startsWith(u"video/", Qt::CaseInsensitive);
		}
	};
	if (const auto document = media.vdocument()) {
		inspect(*document);
	}
	if (const auto alternatives = media.valt_documents()) {
		for (const auto &document : alternatives->v) {
			inspect(document);
		}
	}
	++(attribute ? stats.documentVideoAttribute
		: mime ? stats.documentVideoMime : stats.documentOther);
}

void CountHistoryMessage(VideoFiles::ScanSourceStats &stats, const MTPMessage &message) {
	++stats.messagesScanned;
	message.match([&](const MTPDmessage &data) {
		stats.messageNoForwards += data.is_noforwards();
		stats.richMessage += bool(data.vrich_message());
		const auto media = data.vmedia();
		if (!media || media->type() == mtpc_messageMediaEmpty) {
			++stats.noMedia;
			return;
		}
		switch (media->type()) {
		case mtpc_messageMediaDocument:
			CountDocumentMedia(stats, media->c_messageMediaDocument());
			break;
		case mtpc_messageMediaPhoto: ++stats.photo; break;
		case mtpc_messageMediaWebPage: {
			++stats.webpage;
			const auto &page = media->c_messageMediaWebPage().vwebpage();
			if (page.type() == mtpc_webPage) {
				const auto &full = page.c_webPage();
				stats.webpageWithEmbed += bool(full.vembed_url());
				stats.webpageVideoPreviewWithoutDocument += (ParseWebPageType(full) == WebPageType::Video)
					&& bool(full.vphoto()) && !full.vdocument();
			}
		} break;
		case mtpc_messageMediaPaidMedia: ++stats.paidMedia; break;
		case mtpc_messageMediaPoll: ++stats.poll; break;
		case mtpc_messageMediaUnsupported: ++stats.unsupported; break;
		default: ++stats.other; break;
		}
	}, [&](const MTPDmessageService &) {
		++stats.service;
	}, [&](const MTPDmessageEmpty &) {
		++stats.empty;
	});
}

VideoRich::Selection SelectPageVideos(
		const QVector<MTPDocument> &documents,
		const QVector<MTPPageBlock> &blocks,
		bool automation) {
	auto entries = QList<VideoRich::Document>();
	entries.reserve(documents.size());
	for (const auto &entry : documents) {
		entries.push_back(DescribeDocument(entry, automation));
	}
	auto references = QList<VideoRich::Reference>();
	for (const auto &block : blocks) {
		CollectRichReferences(block, references);
	}
	return VideoRich::Select(entries, references);
}

bool CompleteQuizSolution(const MTPDpollResults &results) {
	const auto media = results.vsolution_media();
	if (media && media->type() == mtpc_messageMediaEmpty) {
		return false;
	}
	const auto correct = results.vresults();
	return AutomationData::QuizSolutionComplete(
		results.is_min(),
		bool(media),
		bool(results.vsolution()),
		correct && ranges::any_of(correct->v, [](const auto &answer) {
			return answer.data().is_correct();
		}));
}

// Walk only media carried by this message, including nested TL attachments.
// References to another post and external embeds are not downloadable documents.
struct MessageVideoMedia {
	bool automation = false;
	Fn<void(const MTPDocument &, bool, bool)> document;
	Fn<void()> unavailable;
	Fn<bool()> storyAttached;
	Fn<bool()> partialWebPage;
	Fn<void(AutomationExport)> block;
	Fn<void(quint64, bool, bool)> unresolvedQuiz;
	ScanMediaWatch *mediaWatch = nullptr;

	template <typename Type>
	void scan(const tl::conditional<Type> &value, bool restricted) {
		if (value) {
			scan(*value, restricted);
		}
	}
	template <typename Type>
	void scan(const MTPVector<Type> &list, bool restricted) {
		for (const auto &item : list.v) {
			scan(item, restricted);
		}
	}
	void scan(const MTPDocument &value, bool restricted, bool expected = false) {
		document(value, restricted, expected);
	}
	void scan(const MTPPhoto &value, bool) {
		// Motion photos in service actions are the attachment itself, not
		// document thumbnails. This exporter only has document receipts.
		if (value.type() == mtpc_photoEmpty) {
			unavailable();
		} else if (const auto sizes = value.c_photo().vvideo_sizes();
			sizes && ranges::any_of(sizes->v, [](const auto &size) {
				return size.type() == mtpc_videoSize;
			})) {
			unavailable();
		}
	}
	void scan(const MTPRequestedPeer &value, bool restricted) {
		value.match([&](const auto &data) {
			scan(data.vphoto(), restricted);
		});
	}
	bool scanRich(const MTPRichMessage &message, bool restricted) {
		const auto &data = message.data();
		const auto &documents = data.vdocuments().v;
		const auto selection = SelectPageVideos(documents, data.vblocks().v, automation);
		if (selection.ambiguousDocument) {
			block(AutomationExport::AmbiguousDocument);
			return false;
		}
		for (auto i = 0; i != selection.unavailable; ++i) {
			unavailable();
		}
		for (const auto index : selection.videos) {
			scan(documents[index], restricted, true);
		}
		return !selection.videos.empty();
	}
	bool blockMutablePoll(const MTPDpoll &poll) {
		if (mediaWatch) {
			mediaWatch->observe({ Api::SharedHistoryMedia::Kind::Poll, poll.vid().v });
		}
		if (!automation || !AutomationData::MutablePollAttachments(
				poll.is_open_answers(),
				poll.is_closed(),
				ranges::any_of(poll.vanswers().v, [](const auto &answer) {
					return answer.type() == mtpc_pollAnswer && bool(answer.c_pollAnswer().vmedia());
				}))) {
			return false;
		}
		block(AutomationExport::MutablePoll);
		return true;
	}
	void scan(const MTPMessageMedia &value, bool restricted, bool canReloadQuiz = false) {
		value.match([&](const MTPDmessageMediaPhoto &data) {
			if (const auto video = data.vvideo()) {
				scan(*video, restricted || bool(data.vttl_seconds()), true);
			} else if (data.is_live_photo()) {
				unavailable();
			} else {
				scan(data.vphoto(), restricted);
			}
		}, [&](const MTPDmessageMediaDocument &data) {
			const auto expected = data.is_video() || data.is_round();
			const auto protectedMedia = restricted || bool(data.vttl_seconds());
			if (const auto value = data.vdocument()) {
				if (expected || !data.is_voice() || value->type() != mtpc_documentEmpty) {
					scan(*value, protectedMedia, expected);
				}
			} else if (!data.is_voice()) {
				unavailable();
			}
			if (const auto alternatives = data.valt_documents()) {
				for (const auto &document : alternatives->v) {
					scan(document, protectedMedia, expected);
				}
			}
		}, [&](const MTPDmessageMediaPoll &data) {
			const auto &poll = data.vpoll().data();
			if (blockMutablePoll(poll)) {
				return;
			}
			const auto &results = data.vresults().data();
			scan(data.vattached_media(), restricted);
			scan(poll.vanswers(), restricted);
			if (!poll.is_quiz() || CompleteQuizSolution(results)) {
				scan(results.vsolution_media(), restricted);
			} else {
				if (!canReloadQuiz) {
					scan(results.vsolution_media(), restricted);
				}
				unresolvedQuiz(poll.vid().v, restricted, canReloadQuiz);
			}
		}, [&](const MTPDmessageMediaInvoice &data) {
			scan(data.vextended_media(), restricted);
			scanInvoicePhoto(data);
		}, [&](const MTPDmessageMediaPaidMedia &data) {
			scan(data.vextended_media(), restricted);
		}, [&](const MTPDmessageMediaWebPage &data) {
			scan(data.vwebpage(), restricted);
		}, [&](const MTPDmessageMediaGame &data) {
			scan(data.vgame().data().vdocument(), restricted);
		}, [&](const MTPDmessageMediaStory &data) {
			story(data.vstory(), restricted);
		}, [&](const MTPDmessageMediaUnsupported &) {
			unavailable();
		}, [](const auto &) {
		});
	}
	void scanInvoicePhoto(const MTPDmessageMediaInvoice &data) {
		if (const auto photo = data.vphoto()) {
			photo->match([&](const auto &web) {
				const auto kind = DescribeDocumentKind(web, automation);
				if (kind == VideoRich::Kind::Ambiguous) {
					block(AutomationExport::AmbiguousDocument);
				} else if (kind == VideoRich::Kind::Video) {
					unavailable();
				}
			});
		}
	}
	void scan(const MTPMessageExtendedMedia &value, bool restricted) {
		ScanExtendedMedia(value, [&](const MTPMessageMedia &media) {
			scan(media, restricted);
		}, unavailable);
	}
	void scan(const MTPPollAnswer &value, bool restricted) {
		value.match([&](const MTPDpollAnswer &data) {
			scan(data.vmedia(), restricted);
		}, [](const auto &) {
			// Input-only answer constructors have no downloadable document.
		});
	}
	void scan(const MTPMessageReplyHeader &value, bool restricted) {
		value.match([&](const MTPDmessageReplyHeader &data) {
			scan(data.vreply_media(), restricted);
		}, [](const MTPDmessageReplyStoryHeader &) {
		});
	}
	void story(const tl::conditional<MTPStoryItem> &value, bool restricted) {
		if (storyAttached()) {
			return;
		} else if (!value || value->type() != mtpc_storyItem) {
			unavailable();
		} else {
			const auto &data = value->c_storyItem();
			const auto protectedMedia = restricted || data.is_noforwards();
			scan(data.vmedia(), protectedMedia);
			scan(data.vmusic(), protectedMedia);
		}
	}
	void scan(const MTPWebPage &value, bool restricted) {
		if (mediaWatch) {
			value.match([&](const auto &data) {
				if constexpr (requires { data.vid(); }) {
					mediaWatch->observe({ Api::SharedHistoryMedia::Kind::WebPage, data.vid().v });
				}
			});
		}
		value.match([&](const MTPDwebPage &data) {
			scan(data.vdocument(), restricted);
			scan(data.vattributes(), restricted);
			if (const auto page = data.vcached_page()) {
				scan(*page, restricted);
			}
		}, [&](const MTPDwebPagePending &) {
			unavailable();
		}, [&](const MTPDwebPageNotModified &) {
			unavailable();
		}, [](const MTPDwebPageEmpty &) {
		});
	}
	void scan(const MTPPage &page, bool restricted) {
		const auto &content = page.data();
		if (content.is_part() && partialWebPage()) {
			return;
		}
		const auto &documents = content.vdocuments().v;
		const auto selection = SelectPageVideos(documents, content.vblocks().v, automation);
		if (selection.ambiguousDocument) {
			block(AutomationExport::AmbiguousDocument);
			return;
		}
		for (auto i = 0; i != selection.unavailable; ++i) {
			unavailable();
		}
		for (const auto index : selection.videos) {
			scan(documents[index], restricted);
		}
	}
	void scan(const MTPWebPageAttribute &value, bool restricted) {
		value.match([&](const MTPDwebPageAttributeStory &data) {
			story(data.vstory(), restricted);
		}, [&](const auto &data) {
			if constexpr (requires { data.vdocuments(); }) {
				scan(data.vdocuments(), restricted);
				scan(data.vsettings(), restricted);
			} else if constexpr (requires { data.vgift(); }) {
				scan(data.vgift(), restricted);
			} else if constexpr (requires { data.vstickers(); }) {
				scan(data.vstickers(), restricted);
			} else if constexpr (requires { data.vicons(); }) {
				scan(data.vicons(), restricted);
			}
		});
	}
	void scan(const MTPThemeSettings &value, bool restricted) {
		scan(value.data().vwallpaper(), restricted);
	}
	void scan(const MTPWallPaper &value, bool restricted) {
		if (value.type() == mtpc_wallPaper) {
			scan(value.c_wallPaper().vdocument(), restricted);
		}
	}
	void scan(const MTPStarGift &value, bool restricted) {
		value.match([&](const MTPDstarGift &data) {
			scan(data.vsticker(), restricted);
		}, [&](const MTPDstarGiftUnique &data) {
			for (const auto &attribute : data.vattributes().v) {
				attribute.match([&](const auto &data) {
					if constexpr (requires { data.vdocument(); }) {
						scan(data.vdocument(), restricted);
					}
				});
			}
		});
	}
	void scan(const MTPMessageAction &value, bool restricted) {
		value.match([&](const MTPDmessageActionBotAllowed &data) {
			if (const auto app = data.vapp(); app && app->type() == mtpc_botApp) {
				scan(app->c_botApp().vdocument(), restricted);
				scan(app->c_botApp().vphoto(), restricted);
			}
		}, [&](const MTPDmessageActionRequestedPeerSentMe &data) {
			scan(data.vpeers(), restricted);
		}, [&](const MTPDmessageActionSetChatTheme &data) {
			if (data.vtheme().type() == mtpc_chatThemeUniqueGift) {
				const auto &theme = data.vtheme().c_chatThemeUniqueGift();
				scan(theme.vgift(), restricted);
				scan(theme.vtheme_settings(), restricted);
			}
		}, [&](const auto &data) {
			if constexpr (requires { data.vphoto(); }) {
				scan(data.vphoto(), restricted);
			} else if constexpr (requires { data.vwallpaper(); }) {
				scan(data.vwallpaper(), restricted);
			} else if constexpr (requires { data.vgift(); }) {
				scan(data.vgift(), restricted);
			} else if constexpr (requires { data.vanswer(); }) {
				scan(data.vanswer(), restricted);
			}
		});
	}
};

// The wire scan sees server history. This second walk sees the same model
// the history view reads, including local content and shared previews.
struct DisplayedVideoMedia {
	bool automation = false;
	Fn<void(not_null<DocumentData*>, bool, bool)> video;
	Fn<void()> incomplete;
	Fn<void(AutomationExport)> block;
	Fn<bool()> storyAttached;
	ScanMediaWatch *mediaWatch = nullptr;

	void scan(not_null<HistoryItem*> item, bool restricted) const {
		if (item->hasUnrepresentedAttachments() || item->isEditingMedia()) {
			incomplete();
		}
		if (const auto media = item->media()) {
			if (automation && item->isDeletedByOther() && media->poll()) {
				block(AutomationExport::RetainedPoll);
			} else {
				scan(*media, restricted);
			}
		}
		if (const auto reply = item->Get<HistoryMessageReply>()) {
			// A resolved reply points to another message. That message is
			// checked in its own right if it belongs to this job.
			if (const auto &media = reply->fields().externalMedia) {
				scan(*media, restricted);
			}
		}
		const auto shown = item->translatedRichPage();
		const auto full = item->fullRichPage();
		if (shown && (shown != full)) {
			scan(*shown, restricted, true);
		}
		if (full) {
			scan(*full, restricted, true);
		}
	}

	void scan(const Data::Media &media, bool restricted) const {
		restricted |= (media.ttlSeconds() != 0);
		if (const auto page = media.webpage()) {
			scan(*page, restricted);
			return;
		}
		if (const auto document = media.document()) {
			scan(document, restricted);
			if (media.hasQualitiesList()) {
				const auto video = document->video();
				if (!video || video->qualities.empty()) {
					incomplete();
				} else {
					for (const auto &quality : video->qualities) {
						scan(quality, restricted, true);
					}
				}
			}
		}
		scan(media.photo());
		if (const auto invoice = media.invoice()) {
			for (const auto &slot : invoice->extendedMedia) {
				const auto photo = slot ? slot->photo() : nullptr;
				if (!slot || (photo && (photo->extendedMediaPreview() || photo->isNull()))) {
					incomplete();
				} else {
					scan(*slot, restricted);
				}
			}
		}
		if (const auto game = media.game()) {
			scan(game->document, restricted);
		}
		if (const auto paper = media.paper()) {
			scan(paper->document(), restricted);
		}
		if (const auto gift = media.gift()) {
			scan(gift->document, restricted);
			scan(gift->unique.get(), restricted);
		}
		if (const auto poll = media.poll()) {
			if (mediaWatch) {
				mediaWatch->observe({ Api::SharedHistoryMedia::Kind::Poll, poll->id });
			}
			if (automation && AutomationData::MutablePollAttachments(
					poll->openAnswers(), poll->closed(),
					ranges::any_of(poll->answers, [](const auto &answer) {
						return bool(answer.media);
					}))) {
				block(AutomationExport::MutablePoll);
			}
			scan(poll->attachedMedia, restricted);
			scan(poll->solutionMedia, restricted);
			for (const auto &answer : poll->answers) {
				scan(answer.media, restricted);
			}
		}
		if (const auto story = media.storyId()) {
			scanStory(media.parent()->history()->owner(), story, restricted);
		}
	}

	void scan(const PollMedia &media, bool restricted) const {
		scan(media.document, restricted);
		scan(media.photo);
		if (const auto page = media.webpage) {
			scan(*page, restricted);
		}
	}

	void scan(const Data::UniqueGift *gift, bool restricted) const {
		if (gift) {
			scan(gift->model.document, restricted);
			scan(gift->pattern.document, restricted);
		}
	}

	void scan(const WebPageData &page, bool restricted) const {
		if (mediaWatch) {
			mediaWatch->observe({ Api::SharedHistoryMedia::Kind::WebPage, page.id });
		}
		if (page.pendingTill || page.failed) {
			incomplete();
		}
		scan(page.document, restricted);
		scan(page.photo);
		for (const auto &item : page.collage.items) {
			if (const auto document = std::get_if<DocumentData*>(&item)) {
				scan(*document, restricted, true);
			} else {
				scan(std::get<PhotoData*>(item));
			}
		}
		if (page.iv) {
			const auto &rich = page.iv->richPage();
			if (!rich || page.iv->partial()) {
				incomplete();
			} else {
				scan(*rich, restricted, false);
			}
		}
		if (page.stickerSet) {
			for (const auto &document : page.stickerSet->items) {
				scan(document, restricted);
			}
		}
		scan(page.uniqueGift.get(), restricted);
		if (page.auction && page.auction->auctionGift) {
			const auto &gift = *page.auction->auctionGift;
			scan(gift.document, restricted);
			scan(gift.unique.get(), restricted);
		}
		if (page.storyId) {
			scanStory(page.owner(), page.storyId, restricted);
		}
	}

	void scanStory(Data::Session &owner, FullStoryId id, bool restricted) const {
		if (storyAttached()) {
			return;
		}
		const auto story = owner.stories().lookup(id);
		if (story) {
			scan((*story)->document(), restricted || (*story)->forbidsForward());
			scan((*story)->photo());
		} else {
			incomplete();
		}
	}

	void scan(const Iv::RichPage &page, bool restricted, bool rich) const {
		WalkDisplayedRichBlocks(page.blocks, [&](const auto &block, bool expected) {
			scan(block.photo);
			if (!block.document && (expected || block.documentId)) {
				incomplete();
			} else {
				scan(block.document, restricted, expected, rich);
			}
		}, incomplete);
	}

	void scan(PhotoData *photo) const {
		if (photo && (photo->hasVideo() || photo->extendedMediaVideoDuration())) {
			// The video here has no document identity.
			incomplete();
		}
	}

	void scan(
			DocumentData *document,
			bool restricted,
			bool expected = false,
			bool rich = false) const {
		if (!document) {
			if (expected) {
				incomplete();
			}
			return;
		}
		const auto kind = VideoRich::DocumentKind(
			document->mimeString(),
			{ document->filename() },
			document->hasVideoAttribute() || document->isVideoFile()
				|| document->isVideoMessage() || document->isGifv(),
			automation);
		if (kind == VideoRich::Kind::Video) {
			if (!document->id || document->size <= 0 || !document->hasRemoteLocation()) {
				incomplete();
			} else {
				video(document, restricted, rich);
			}
		} else if (expected || kind == VideoRich::Kind::Ambiguous) {
			incomplete();
		}
	}
};

QString Bytes(qint64 value) {
	return QString::number(value / (1024. * 1024.), 'f', 1) + u" MB"_q;
}

bool DownloadableVideo(const MTPDdocument &document) {
	return document.vsize().v > 0 && document.vdc_id().v > 0 && document.vaccess_hash().v;
}

VideoFiles::Entry VideoOccurrence(FullMsgId origin, DocumentId document, qint64 size) {
	return {
		QString::number(origin.peer.value),
		QString::number(origin.msg.bare),
		QString::number(document),
		QString(),
		size,
		u"pending"_q,
	};
}

using State = VideoExportState;

QString VideoStateText(State state) {
	switch (state) {
	case State::None: return QString();
	case State::Preparing: return tr::lng_video_export_preparing(tr::now);
	case State::Scanning: return tr::lng_video_export_scanning(tr::now);
	case State::Downloading: return tr::lng_video_export_downloading(tr::now);
	case State::Paused: return tr::lng_video_export_paused(tr::now);
	case State::Cancelled: return tr::lng_video_export_cancelled(tr::now);
	case State::Complete: return tr::lng_video_export_complete(tr::now);
	case State::Failed: return tr::lng_video_export_failed(tr::now);
	}
	Unexpected("Video export state");
}

QString StateKey(State state) {
	switch (state) {
	case State::None: return u"none"_q;
	case State::Preparing: return u"preparing"_q;
	case State::Scanning: return u"scanning"_q;
	case State::Downloading: return u"downloading"_q;
	case State::Paused: return u"paused"_q;
	case State::Cancelled: return u"cancelled"_q;
	case State::Complete: return u"complete"_q;
	case State::Failed: return u"incomplete"_q;
	}
	Unexpected("Video export state");
}

QString ValidateExisting(
		const QString &folder,
		VideoFiles::Manifest &manifest,
		const std::atomic<bool> &cancelled) {
	for (auto &entry : manifest.entries) {
		const auto path = QDir(folder).filePath(entry.name);
		if (VideoFiles::Complete(folder, entry, &cancelled)) {
			if (manifest.privateFiles && !QFile::setPermissions(
					path, QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
				return u"Could not restrict access to the export file."_q;
			}
		} else {
			if (entry.status == u"complete"_q && QFileInfo::exists(path) && !cancelled.load()) {
				const auto quarantine = path + '.'
					+ QUuid::createUuid().toString(QUuid::WithoutBraces) + u".corrupt"_q;
				if (!QFile::rename(path, quarantine)) {
					return u"Could not preserve an incomplete export file."_q;
				}
			}
			entry.status = u"pending"_q;
		}
	}
	return cancelled.load() ? u"Cancelled"_q : QString();
}

} // namespace

class VideoManager::Impl final : public base::has_weak_ptr {
public:
	explicit Impl(not_null<Main::Session*> session);
	~Impl();
	void chooseFolder(not_null<PeerData*> peer);
	void show();
	[[nodiscard]] AutomationStart startAutomation(
		not_null<PeerData*> peer,
		const QString &folder,
		std::shared_ptr<ScanMediaWatch> mediaWatch,
		bool partialHistory);
	[[nodiscard]] bool automationFoundStoryAttachment(const QString &folder) const;
	[[nodiscard]] std::optional<std::vector<FullMsgId>> recheckDisplayCoverage(
		const QString &folder,
		const AutomationData::Verdict &verdict) const;
	[[nodiscard]] bool manualExportOwns(const QString &folder) const;
	void stopAutomation(const QString &folder);
	void setAutomationAttention(
		not_null<PeerData*> peer, const QString &folder, const QString &detail);
	[[nodiscard]] AutomationExport automationResult(
		const QString &folder,
		int &maxId,
		AutomationData::ChannelScanVersion &channelVersion,
		QString *waitFailure) const;
	[[nodiscard]] State state(not_null<PeerData*> peer) const;

private:
	struct Video {
		VideoFiles::Entry entry;
		not_null<DocumentData*> document;
		Data::FileOrigin origin;
		FullMsgId messageId;
		int attempts = 0;
		bool requiresBypass = false;
	};
	struct RichPreview {
		MsgId id;
		bool requiresBypass = false;
	};
	struct QuizSolution {
		MsgId id;
		quint64 pollId = 0;
		bool requiresBypass = false;
	};
	struct Occurrence {
		qint64 size = 0;
		int index = -1;
	};
	struct Job {
		explicit Job(not_null<PeerData*> value) : peer(value) {
		}
		void blockMediaScan(AutomationExport reason) {
			if (!mediaBlocker) {
				mediaBlocker = reason;
			}
			state = State::Failed;
		}
		[[nodiscard]] bool sourceRequiresBypass(not_null<PeerData*> source) const {
			return SourceRequiresBypass(source) || (source != peer && migratedNoForwards);
		}

		not_null<PeerData*> peer;
		QString parent;
		QString folder;
		VideoFiles::Manifest manifest;
		std::vector<Video> videos;
		QHash<QString, Occurrence> discovered;
		std::vector<not_null<PeerData*>> sources;
		std::vector<FullMsgId> retainedItems;
		QQueue<RichPreview> richPreviews;
		QQueue<QuizSolution> quizSolutions;
		int source = 0;
		int offset = 0;
		int snapshot = 0;
		int maxId = 0;
		AutomationData::ChannelScanVersion channelVersion;
		int scanned = 0;
		AutomationData::ScanRequestRetry scanRetry;
		AutomationData::DownloadProgress downloadProgress;
		AutomationData::JobWaits waits;
		QString waitFailure;
		AutomationData::WaitReason downloadBlocker = AutomationData::WaitReason::DownloadSlot;
		mtpRequestId request = 0;
		qint64 waitUntil = 0;
		State state = State::Preparing;
		QString error;
		std::optional<QString> attention;
		std::optional<AutomationExport> mediaBlocker;
		std::unique_ptr<QLockFile> lock;
		std::unique_ptr<mtpFileLoader> loader;
		std::shared_ptr<std::atomic<bool>> cancelled;
		int current = -1;
		int generation = 0;
		bool automation = false;
		bool hasStoryAttachment = false;
		bool rescan = false;
		std::shared_ptr<ScanMediaWatch> mediaWatch;
		bool partialHistory = false;
		bool changed = false;
		bool unstableSnapshot = false;
		bool accessLost = false;
		bool quizIncomplete = false;
		bool partialWebPage = false;
		bool scanRequestFailed = false;
		bool sourcesReady = false;
		bool migratedNoForwards = false;
		bool ioPending = false;
		bool needsSave = false;
		qint64 speedBytes = 0;
		qint64 speedTime = 0;
		double speed = 0.;
		rpl::lifetime loading;
	};

	void add(not_null<PeerData*> peer, const QString &parent);
	Job &create(not_null<PeerData*> peer, const QString &parent, const QString &folder);
	void prepare(Job &job);
	void scan(Job &job);
	void loadRichPreview(Job &job);
	void loadQuizSolution(Job &job);
	void quizSolutionUnavailable(Job &job);
	template <typename Request, typename Done>
	void sendScanRequest(Job &job, Request request, Done done,
		Fn<void(const MTP::Error &)> manualFailure = {});
	[[nodiscard]] bool finishScanRequest(Job &job, const MTP::Error *error = nullptr);
	[[nodiscard]] bool retryScan(Job &job, qint64 floodDelay = 0);
	void scanFailed(Job &job, const MTP::Error *error);
	void scanProgressed(Job &job);
	void validateDiscovered(Job &job);
	void scanDisplayed(Job &job);
	void receive(Job &job, const MTPmessages_Messages &result);
	bool richMedia(
		Job &job,
		FullMsgId origin,
		const MTPRichMessage &message,
		bool requiresBypass);
	MessageVideoMedia mediaVisitor(Job &job, FullMsgId origin);
	void scanMessageMedia(
		Job &job,
		FullMsgId origin,
		const MTPMessage &message,
		bool requiresBypass);
	void scanDocument(
		Job &job,
		FullMsgId origin,
		const MTPDocument &document,
		bool requiresBypass,
		bool expectedVideo,
		bool rich);
	void addVideo(
		Job &job,
		FullMsgId origin,
		not_null<DocumentData*> document,
		bool requiresBypass,
		bool rich,
		bool retained = false);
	void pump();
	void beginIO(Job &job);
	void endIO(Job &job);
	void download(Job &job, int index);
	void tryRetainedCopy(Job &job, int generation, const QString &partial);
	void finish(
		Job &job,
		int generation,
		QString error,
		QString partial = {},
		Fn<QString()> stage = {});
	void save(Job &job);
	void stop(Job &job, State state);
	void resume(Job &job);
	void refresh();
	void refreshStates();
	void applyStates(const VideoExportStates &states, bool overwrite);
	Job *selected();

	const not_null<Main::Session*> _session;
	MTP::Sender _api;
	QThreadPool _workers;
	QElapsedTimer _clock;
	QTimer _timer;
	std::unique_ptr<base::PowerSaveBlocker> _keepAwake;
	std::unique_ptr<QDialog> _panel;
	QTableWidget *_table = nullptr;
	QLabel *_summary = nullptr;
	QPushButton *_pause = nullptr;
	QPushButton *_cancel = nullptr;
	QPushButton *_retry = nullptr;
	std::vector<std::unique_ptr<Job>> _jobs;
	QMap<DocumentId, QString> _completed;
	QHash<DocumentId, Job*> _activeDocuments;
	VideoExportStates _states;
	std::shared_ptr<std::atomic<bool>> _restoreCancelled = std::make_shared<std::atomic<bool>>(false);
	bool _restoreAnnounced = false;
	int _roundRobin = 0;

};

VideoManager::Impl::Impl(not_null<Main::Session*> session)
: _session(session)
, _api(&session->mtp()) {
	_states = RestoreVideoExportStates(
		QString::number(session->uniqueId()),
		session->local().readPref<QString>("video-export-statuses"));
	_workers.setMaxThreadCount(kParallelDownloads);
	const auto parent = session->local().readPref<QString>("video-export-parent");
	if (!parent.isEmpty()) {
		const auto account = QString::number(session->uniqueId());
		const auto cancelled = _restoreCancelled;
		_workers.start([=, weak = base::make_weak(this)] {
			const auto states = ImportVideoExportStates(parent, account, *cancelled);
			crl::on_main(weak, [=] { applyStates(states, false); });
		});
	}
	_clock.start();
	QObject::connect(&_timer, &QTimer::timeout, [=] {
		pump();
		refresh();
	});
	_timer.start(250);
}

VideoManager::Impl::~Impl() {
	_timer.stop();
	_restoreCancelled->store(true);
	_panel = nullptr;
	for (const auto &job : _jobs) {
		job->cancelled->store(true);
		if (job->request) {
			_api.request(base::take(job->request)).cancel();
		}
		job->loading.destroy();
		job->loader = nullptr;
	}
	_workers.waitForDone();
}

void VideoManager::Impl::chooseFolder(not_null<PeerData*> peer) {
	show();
	FileDialog::GetFolder(
		_panel.get(),
		tr::lng_video_export_choose_folder(tr::now),
		_session->local().readPref<QString>("video-export-parent"),
		crl::guard(this, [=](QString &&folder) {
			if (!folder.isEmpty()) {
				_session->local().writePref<QString>("video-export-parent", folder);
				add(peer, folder);
			}
		}));
}

void VideoManager::Impl::show() {
	_timer.start(250);
	if (!_panel) {
		_panel = std::make_unique<QDialog>();
		_panel->setWindowTitle(tr::lng_video_export_title(tr::now)
			+ u" — "_q + _session->user()->name()
			+ u" ["_q + QString::number(_session->uniqueId()) + ']');
		_panel->setWindowModality(Qt::NonModal);
		_panel->resize(2 * st::boxWideWidth, st::boxWideWidth);
		_panel->setFont(st::normalFont->f);
		auto palette = _panel->palette();
		palette.setColor(QPalette::Window, st::boxBg->c);
		palette.setColor(QPalette::Base, st::boxBg->c);
		palette.setColor(QPalette::WindowText, st::boxTextFg->c);
		palette.setColor(QPalette::Text, st::boxTextFg->c);
		_panel->setPalette(palette);
		auto layout = new QVBoxLayout(_panel.get());
		const auto padding = st::boxPadding;
		layout->setContentsMargins(padding.left(), padding.top(), padding.right(), padding.bottom());
		layout->setSpacing(st::boxOptionListSkip);
		auto hint = new QLabel(tr::lng_video_export_hint(tr::now), _panel.get());
		hint->setWordWrap(true);
		layout->addWidget(hint);
		auto legend = new QLabel(
			u"↓ "_q + VideoStateText(State::Downloading)
			+ u" · ✓ "_q + VideoStateText(State::Complete)
			+ u" · ! "_q + VideoStateText(State::Failed)
			+ u" · Ⅱ "_q + VideoStateText(State::Paused)
			+ u" · × "_q + VideoStateText(State::Cancelled), _panel.get());
		legend->setWordWrap(true);
		layout->addWidget(legend);
		auto bypass = new QCheckBox(tr::lng_video_export_bypass(tr::now), _panel.get());
		bypass->setChecked(_session->settings().bypassCopyProtection());
		QObject::connect(bypass, &QCheckBox::toggled, [=](bool enabled) {
			_session->settings().setBypassCopyProtection(enabled);
			_session->saveSettings();
		});
		layout->addWidget(bypass);
		_summary = new QLabel(_panel.get());
		layout->addWidget(_summary);
		_table = new QTableWidget(0, 5, _panel.get());
		_table->setHorizontalHeaderLabels({
			tr::lng_video_export_chat(tr::now),
			tr::lng_video_export_status(tr::now),
			tr::lng_video_export_progress(tr::now),
			tr::lng_video_export_details(tr::now),
			tr::lng_video_export_chat_id(tr::now),
		});
		_table->setSelectionBehavior(QAbstractItemView::SelectRows);
		_table->setSelectionMode(QAbstractItemView::SingleSelection);
		_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
		_table->verticalHeader()->hide();
		_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
		_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
		_table->setColumnWidth(0, st::boxWideWidth / 2);
		_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
		_table->setColumnWidth(2, st::boxWideWidth / 3);
		_table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
		layout->addWidget(_table);
		auto buttons = new QHBoxLayout();
		_pause = new QPushButton(tr::lng_video_export_pause(tr::now), _panel.get());
		_cancel = new QPushButton(tr::lng_video_export_cancel(tr::now), _panel.get());
		_retry = new QPushButton(tr::lng_video_export_retry(tr::now), _panel.get());
		auto folder = new QPushButton(tr::lng_video_export_open_folder(tr::now), _panel.get());
		auto hide = new QPushButton(tr::lng_video_export_hide(tr::now), _panel.get());
		for (const auto button : { _pause, _cancel, _retry, folder, hide }) {
			buttons->addWidget(button);
		}
		layout->addLayout(buttons);
		QObject::connect(_pause, &QPushButton::clicked, [=] {
			if (const auto job = selected()) {
				if (job->state == State::Paused) {
					resume(*job);
				} else {
					stop(*job, State::Paused);
				}
			}
		});
		QObject::connect(_cancel, &QPushButton::clicked, [=] {
			if (const auto job = selected()) {
				stop(*job, State::Cancelled);
			}
		});
		QObject::connect(_retry, &QPushButton::clicked, [=] {
			if (const auto job = selected()) {
				prepare(*job);
			}
		});
		QObject::connect(folder, &QPushButton::clicked, [=] {
			if (const auto job = selected()) {
				QDesktopServices::openUrl(QUrl::fromLocalFile(job->folder));
			}
		});
		QObject::connect(hide, &QPushButton::clicked, [=] { _panel->hide(); });
		QObject::connect(_table, &QTableWidget::itemSelectionChanged, [=] { refresh(); });
	}
	_panel->show();
	_panel->raise();
	_panel->activateWindow();
	refresh();
}

void VideoManager::Impl::add(not_null<PeerData*> peer, const QString &parent) {
	const auto normalizedParent = QDir::cleanPath(QDir(parent).absolutePath());
	for (const auto &job : _jobs) {
		if (job->peer == peer && job->parent == normalizedParent) {
			_table->selectRow(int(&job - _jobs.data()));
			if (!job->automation && !job->ioPending
				&& (job->state == State::Complete || job->state == State::Failed || job->state == State::Cancelled)) {
				prepare(*job);
			}
			return;
		}
	}
	const auto folder = QDir(normalizedParent).filePath(
		u"account_"_q + QString::number(_session->uniqueId()) + '/'
		+ VideoFiles::SafeName(peer->name()) + '_' + QString::number(peer->id.value));
	prepare(create(peer, normalizedParent, folder));
	refresh();
	_table->selectRow(int(_jobs.size()) - 1);
}

VideoManager::Impl::Job &VideoManager::Impl::create(
		not_null<PeerData*> peer,
		const QString &parent,
		const QString &folder) {
	auto owned = std::make_unique<Job>(peer);
	const auto job = owned.get();
	job->parent = parent;
	job->folder = folder;
	job->cancelled = std::make_shared<std::atomic<bool>>(false);
	job->sources.push_back(peer);
	if (const auto migrated = peer->migrateFrom()) {
		job->sources.push_back(migrated);
	}
	_jobs.push_back(std::move(owned));
	return *job;
}

AutomationStart VideoManager::Impl::startAutomation(
		not_null<PeerData*> peer,
		const QString &folder,
		std::shared_ptr<ScanMediaWatch> mediaWatch,
		bool partialHistory) {
	if (manualExportOwns(folder)) {
		return AutomationStart::ManualConflict;
	}
	const auto parent = QFileInfo(QFileInfo(folder).path()).path();
	auto selected = static_cast<Job*>(nullptr);
	auto busy = false;
	for (const auto &job : _jobs) {
		if (job->folder != folder) {
			continue;
		}
		if (job->peer != peer || job->ioPending || job->loader || job->request
			|| job->needsSave) {
			busy = true;
			continue;
		}
		if (job->automation) {
			selected = job.get();
		}
	}
	if (busy) {
		return AutomationStart::Busy;
	}
	auto &job = selected ? *selected : create(peer, parent, folder);
	job.automation = true;
	job.folder = folder;
	job.rescan = bool(mediaWatch);
	job.mediaWatch = std::move(mediaWatch);
	job.accessLost = false;
	job.partialHistory = partialHistory;
	job.attention.reset();
	job.changed = job.unstableSnapshot = false;
	prepare(job);
	refresh();
	return AutomationStart::Started;
}

std::optional<std::vector<FullMsgId>> VideoManager::Impl::recheckDisplayCoverage(
		const QString &folder,
		const AutomationData::Verdict &verdict) const {
	for (const auto &job : _jobs) {
		if (!job->automation || !job->rescan || job->folder != folder
			|| job->state != State::Complete || job->changed) {
			continue;
		}
		auto items = std::vector<FullMsgId>();
		auto videos = AutomationData::DisplayedVideos();
		auto incomplete = false;
		const auto fail = [&] { incomplete = true; };
		for (const auto source : job->sources) {
			const auto requiresBypass = job->sourceRequiresBypass(source);
			_session->data().enumerateMessages(source->id, [&](not_null<HistoryItem*> item) {
				const auto origin = item->fullId();
				if (item->isDeletedByOther()) {
					items.push_back(origin);
				}
				DisplayedVideoMedia{
					.automation = true,
					.video = [&](not_null<DocumentData*> document, bool restricted, bool) {
						if (restricted && !_session->settings().bypassCopyProtection()) {
							fail();
							return;
						}
						const auto entry = VideoOccurrence(origin, document->id, document->size);
						const auto key = VideoFiles::Key(entry);
						incomplete |= (videos.value(key, entry.size) != entry.size);
						videos.insert(key, entry.size);
					},
					.incomplete = fail,
					.block = [&](AutomationExport) { fail(); },
					.storyAttached = [&] { fail(); return true; },
				}.scan(item, requiresBypass || item->hasForwardProtection());
			});
		}
		std::sort(items.begin(), items.end());
		if (!incomplete && items == job->retainedItems
			&& AutomationData::DisplayedVideosCovered(videos, job->manifest, verdict)) {
			return items;
		}
		break;
	}
	return std::nullopt;
}

bool VideoManager::Impl::automationFoundStoryAttachment(const QString &folder) const {
	return ranges::any_of(_jobs, [&](const auto &job) {
		return job->automation && job->folder == folder && job->hasStoryAttachment;
	});
}

bool VideoManager::Impl::manualExportOwns(const QString &folder) const {
	return ranges::any_of(_jobs, [&](const auto &job) {
		return !job->automation && job->folder == folder
			&& (job->state == State::Preparing || job->state == State::Scanning
				|| job->state == State::Downloading || job->state == State::Paused
				|| job->ioPending || job->needsSave
				|| (job->lock && job->lock->isLocked()));
	});
}

void VideoManager::Impl::stopAutomation(const QString &folder) {
	for (const auto &job : _jobs) {
		if (job->automation && job->folder == folder) {
			job->mediaWatch.reset();
			if (job->state == State::Preparing || job->state == State::Scanning
				|| job->state == State::Downloading || job->state == State::Paused) {
				stop(*job, State::Cancelled);
				_timer.start(250);
			}
			return;
		}
	}
}

void VideoManager::Impl::setAutomationAttention(
		not_null<PeerData*> peer,
		const QString &folder,
		const QString &detail) {
	for (const auto &job : _jobs) {
		if (job->automation && job->folder == folder) {
			if (job->attention != detail) {
				job->attention = detail;
				refresh();
			}
			return;
		}
	}
	auto &job = create(peer, QFileInfo(QFileInfo(folder).path()).path(), folder);
	job.automation = true;
	job.state = State::Complete;
	job.attention = detail;
	job.manifest.title = peer->name();
	refresh();
}

AutomationExport VideoManager::Impl::automationResult(
		const QString &folder,
		int &maxId,
		AutomationData::ChannelScanVersion &channelVersion,
		QString *waitFailure) const {
	for (const auto &job : _jobs) {
		if (!job->automation || job->folder != folder) {
			continue;
		}
		if (!job->waitFailure.isEmpty()) {
			if (waitFailure) {
				*waitFailure = job->waitFailure;
			}
			return AutomationExport::WaitExpired;
		} else if (job->accessLost) {
			return AutomationExport::AccessLost;
		} else if (job->ioPending || job->needsSave) {
			return AutomationExport::Running;
		} else if (job->mediaBlocker) {
			return *job->mediaBlocker;
		} else if (job->unstableSnapshot) {
			channelVersion = job->channelVersion;
			return AutomationExport::UnstableSnapshot;
		} else if (job->state == State::Complete) {
			if (!job->rescan && !AutomationData::Exported(job->manifest)) {
				return AutomationExport::Failed;
			}
			maxId = job->maxId;
			channelVersion = job->channelVersion;
			return job->changed ? AutomationExport::Changed : AutomationExport::Complete;
		} else if (job->state == State::Failed || job->state == State::Cancelled) {
			if (job->partialWebPage) {
				return AutomationExport::PartialWebPage;
			} else if (job->scanRequestFailed) {
				return AutomationExport::ScanFailed;
			} else if (job->quizIncomplete) {
				return AutomationExport::QuizIncomplete;
			}
			return job->error == VideoFiles::ManifestTooLargeError()
				? AutomationExport::ManifestTooLarge
				: AutomationExport::Failed;
		}
	}
	return AutomationExport::Running;
}

void VideoManager::Impl::prepare(Job &value) {
	_timer.start(250);
	const auto job = &value;
	if (job->ioPending || job->loader || job->request) {
		return;
	}
	job->lock = nullptr;
	job->sources.resize(1, job->peer);
	if (!job->automation) {
		if (const auto migrated = job->peer->migrateFrom()) {
			job->sources.push_back(migrated);
		}
	}
	job->videos.clear();
	job->discovered.clear();
	job->retainedItems.clear();
	job->richPreviews.clear();
	job->quizSolutions.clear();
	job->quizIncomplete = false;
	job->mediaBlocker.reset();
	job->source = job->offset = job->snapshot = job->maxId = job->scanned = 0;
	job->partialWebPage = job->scanRequestFailed = false;
	job->scanRetry = {};
	job->waits = {};
	job->waitFailure.clear();
	job->channelVersion = {};
	job->sourcesReady = !job->automation;
	job->migratedNoForwards = false;
	job->current = -1;
	job->waitUntil = 0;
	job->needsSave = false;
	job->state = State::Preparing;
	job->error.clear();
	job->cancelled = std::make_shared<std::atomic<bool>>(false);
	job->manifest = VideoFiles::Manifest{
		QString::number(_session->uniqueId()),
		QString::number(job->peer->id.value),
		job->peer->name(),
	};
	job->manifest.privateFiles = job->automation;
	job->hasStoryAttachment = false;
	beginIO(*job);
	const auto parent = job->parent;
	const auto initial = job->manifest;
	const auto cancelled = job->cancelled;
	const auto fixedFolder = job->automation ? job->folder : QString();
	const auto rescan = job->rescan;
	_workers.start([=, weak = base::make_weak(this)] {
		const auto config = initial.privateFiles ? std::nullopt : AutomationDisk::ReadConfig();
		const auto reservedParent = config && AutomationDisk::InAutomationRoot(config->root, parent);
		const auto folder = !fixedFolder.isEmpty() ? fixedFolder : reservedParent ? parent
			: VideoFiles::ChatFolder(parent, initial.account, initial.peer, initial.title);
		crl::on_main(weak, [=] {
			job->folder = folder;
			refresh();
		});
		auto manifest = initial;
		auto error = QString();
		auto lock = std::make_shared<std::unique_ptr<QLockFile>>();
		if (reservedParent || (config && AutomationDisk::InAutomationRoot(config->root, folder))) {
			error = u"Choose a folder outside the automation directory."_q;
		} else if (!fixedFolder.isEmpty() && QFileInfo(folder).isSymLink()) {
			error = u"Invalid export directory."_q;
		} else if (rescan && !QFileInfo::exists(QDir(folder).filePath(u"video-export.json"_q))) {
			error = u"Missing export manifest."_q;
		} else if (!QDir().mkpath(folder)) {
			error = u"Could not create the destination folder."_q;
		} else {
			*lock = std::make_unique<QLockFile>(QDir(folder).filePath(u".video-export.lock"_q));
			if (!(*lock)->tryLock()) {
				error = u"Another export is using this folder."_q;
			} else if (initial.privateFiles && !QFile::setPermissions(folder,
					QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner)) {
				error = u"Could not restrict the destination folder permissions."_q;
			} else {
				error = VideoFiles::Read(folder, manifest);
				manifest.scanComplete = false;
				manifest.unavailable = 0;
				manifest.scanStats.clear();
				manifest.telegramDownloadsOnly = initial.privateFiles;
				if (error.isEmpty() && !initial.privateFiles) {
					error = ValidateExisting(folder, manifest, *cancelled);
				}
				if (cancelled->load()) {
					error = u"Cancelled"_q;
				} else if (error.isEmpty() && !initial.privateFiles) {
					error = VideoFiles::Write(folder, manifest);
				}
			}
		}
		crl::on_main(weak, [=, manifest = std::move(manifest)]() mutable {
			endIO(*job);
			job->folder = folder;
			job->manifest = std::move(manifest);
			job->lock = std::move(*lock);
			job->error = error;
			if (job->state == State::Preparing) {
				job->state = error.isEmpty() ? State::Scanning : State::Failed;
			}
			if (!job->waitFailure.isEmpty() || (!error.isEmpty() && error != u"Cancelled"_q)) {
				job->lock = nullptr;
			}
			pump();
			refresh();
		});
	});
}

template <typename Request, typename Done>
void VideoManager::Impl::sendScanRequest(
		Job &job,
		Request request,
		Done done,
		Fn<void(const MTP::Error &)> manualFailure) {
	auto sender = _api.request(std::move(request));
	(void)sender.done([=, &job](const typename Request::ResponseType &result) {
		if (finishScanRequest(job)) {
			done(result);
		}
	}).fail([=, &job](const MTP::Error &error) {
		if (!finishScanRequest(job, &error)) {
			return;
		}
		if (!job.automation && manualFailure) {
			manualFailure(error);
		} else {
			scanFailed(job, &error);
		}
	});
	if (job.automation) {
		job.scanRetry.sent(_clock.elapsed());
		job.request = sender.handleAllErrors().send();
	} else {
		job.request = sender.handleFloodErrors().send();
	}
}

bool VideoManager::Impl::finishScanRequest(Job &job, const MTP::Error *error) {
	job.request = 0;
	const auto expired = job.scanRetry.expired(_clock.elapsed());
	job.scanRetry.received();
	if (expired) {
		scanFailed(job, error);
	}
	return !expired;
}

void VideoManager::Impl::scan(Job &job) {
	if (!job.richPreviews.empty()) {
		loadRichPreview(job);
		return;
	}
	if (!job.quizSolutions.empty()) {
		loadQuizSolution(job);
		return;
	}
	if (!job.sourcesReady) {
		const auto channel = job.peer->asChannel();
		if (channel && !channel->getMigrateFromChat() && !channel->wasFullUpdated()) {
			sendScanRequest(job, MTPchannels_GetFullChannel(
				channel->inputChannel()
			), [=, &job](const MTPmessages_ChatFull &result) {
				const auto &data = result.c_messages_chatFull();
				const auto channelId = peerToChannel(channel->id).bare;
				const auto migrated = data.vfull_chat().match([&](const MTPDchannelFull &full) {
					return ReadVideoMigration(full, channelId);
				}, [&](const MTPDcommunityFull &full) {
					return ReadVideoMigration(full, channelId);
				}, [](const MTPDchatFull &) -> std::optional<std::uint64_t> {
					return std::nullopt;
				});
				if (!migrated) {
					job.state = State::Failed;
					job.error = u"Could not confirm the channel's history sources."_q;
					return;
				}
				// Applying full info here can clear locally kept messages before the scan.
				if (*migrated) {
					job.sources.push_back(_session->data().chat(*migrated));
					for (const auto &entry : data.vchats().v) {
						if (entry.type() == mtpc_chat) {
							const auto &chat = entry.c_chat();
							job.migratedNoForwards |= chat.vid().v == *migrated && chat.is_noforwards();
						}
					}
				} else if (const auto known = channel->getMigrateFromChat()) {
					job.sources.push_back(known);
				}
				job.sourcesReady = true;
				scanProgressed(job);
			});
			return;
		}
		if (const auto migrated = channel ? channel->getMigrateFromChat() : nullptr) {
			job.sources.push_back(migrated);
		}
		job.sourcesReady = true;
		scanProgressed(job);
	}
	const auto source = job.sources[job.source];
	const auto chat = source->asChat();
	sendScanRequest(job, MTPmessages_GetHistory(
		chat ? MTP_inputPeerChat(chat->inputChat()) : source->input(),
		MTP_int(job.offset),
		MTP_int(0), // offset_date
		MTP_int(0), // add_offset
		MTP_int(kPageSize),
		MTP_int(job.snapshot), // max_id, exclusive
		MTP_int(0), // min_id
		MTP_long(0)
	), [=, &job](const MTPmessages_Messages &result) {
		scanProgressed(job);
		receive(job, result);
	});
}

void VideoManager::Impl::loadRichPreview(Job &job) {
	const auto preview = job.richPreviews.head();
	const auto source = job.sources[job.source];
	const auto chat = source->asChat();
	sendScanRequest(job, MTPmessages_GetRichMessage(
		chat ? MTP_inputPeerChat(chat->inputChat()) : source->input(),
		MTP_int(preview.id.bare)
	), [=, &job](const MTPmessages_Messages &result) {
		scanProgressed(job);
		job.richPreviews.dequeue();
		auto full = static_cast<const MTPDmessage*>(nullptr);
		auto matches = 0;
		result.match([](const MTPDmessages_messagesNotModified &) {
		}, [&](const auto &data) {
			for (const auto &entry : data.vmessages().v) {
				entry.match([&](const auto &message) {
					if (message.vid().v != preview.id.bare) {
						return;
					}
					++matches;
					if constexpr (MTPDmessage::Is<decltype(message)>()) {
						if (peerFromMTP(message.vpeer_id()) == source->id) {
							full = &message;
						}
					}
				});
			}
		});
		const auto rich = (matches == 1 && full)
			? static_cast<const MTPRichMessage*>(full->vrich_message())
			: nullptr;
		if (!rich || rich->data().is_part()) {
			++job.manifest.unavailable;
			return;
		}
		richMedia(
			job,
			FullMsgId(source->id, preview.id),
			*rich,
			preview.requiresBypass || full->is_noforwards() || job.sourceRequiresBypass(source));
	}, [=, &job](const MTP::Error &error) {
		if (Api::IsHistoryAccessError(error)) {
			scanFailed(job, &error);
		} else if (!retryScan(job, ScanFloodDelay(error))) {
			scanProgressed(job);
			job.richPreviews.dequeue();
			++job.manifest.unavailable;
		}
	});
}

void VideoManager::Impl::loadQuizSolution(Job &job) {
	const auto quiz = job.quizSolutions.head();
	const auto source = job.sources[job.source];
	sendScanRequest(job, MTPmessages_GetPollResults(
		source->input(),
		MTP_int(quiz.id.bare),
		MTP_long(0) // Request the full result, not a delta from our poll hash.
	), [=, &job](const MTPUpdates &result) {
		auto candidate = static_cast<const MTPDupdateMessagePoll*>(nullptr);
		auto matches = 0;
		const auto find = [&](const MTPUpdate &update) {
			if (update.type() != mtpc_updateMessagePoll) {
				return;
			}
			const auto &data = update.c_updateMessagePoll();
			const auto peer = data.vpeer();
			const auto msg = data.vmsg_id();
			if (data.vpoll_id().v == quiz.pollId
				&& (!peer || peerFromMTP(*peer) == source->id)
				&& (!msg || msg->v == quiz.id.bare)) {
				candidate = &data;
				++matches;
			}
		};
		result.match([&](const auto &data) {
			if constexpr (requires { data.vupdates(); }) {
				for (const auto &update : data.vupdates().v) {
					find(update);
				}
			} else if constexpr (MTPDupdateShort::Is<decltype(data)>()) {
				find(data.vupdate());
			}
		});
		if (matches != 1 || !CompleteQuizSolution(candidate->vresults().data())) {
			if (!retryScan(job)) {
				quizSolutionUnavailable(job);
			}
			return;
		}
		scanProgressed(job);
		job.quizSolutions.dequeue();
		auto visitor = mediaVisitor(job, FullMsgId(source->id, quiz.id));
		if (const auto poll = candidate->vpoll()) {
			if (visitor.blockMutablePoll(poll->data())) {
				return;
			}
			visitor.scan(poll->data().vanswers(), quiz.requiresBypass);
		}
		visitor.scan(candidate->vresults().data().vsolution_media(), quiz.requiresBypass);
	}, [=, &job](const MTP::Error &error) {
		if (Api::IsHistoryAccessError(error)) {
			scanFailed(job, &error);
		} else if (!retryScan(job, ScanFloodDelay(error))) {
			quizSolutionUnavailable(job);
		}
	});
}

void VideoManager::Impl::quizSolutionUnavailable(Job &job) {
	scanProgressed(job);
	job.quizSolutions.dequeue();
	job.quizIncomplete = true;
	++job.manifest.unavailable;
}

bool VideoManager::Impl::retryScan(Job &job, qint64 floodDelay) {
	const auto now = _clock.elapsed();
	if (job.automation) {
		job.waits.observe(AutomationData::WaitReason::ScanRequest, true, now);
	}
	if (floodDelay && !job.automation) {
		job.waitUntil = now + floodDelay;
		return true;
	}
	if (const auto next = job.scanRetry.retryAt(now, floodDelay)) {
		job.waitUntil = *next;
		return true;
	}
	return false;
}

void VideoManager::Impl::scanProgressed(Job &job) {
	job.scanRetry.progressed();
	job.waits.clear(AutomationData::WaitReason::ScanRequest);
}

void VideoManager::Impl::scanFailed(Job &job, const MTP::Error *error) {
	job.accessLost = job.automation && error && Api::IsHistoryAccessError(*error);
	if (job.accessLost || !retryScan(job, error ? ScanFloodDelay(*error) : 0)) {
		job.state = State::Failed;
		job.scanRequestFailed = true;
		job.waits.clear(AutomationData::WaitReason::ScanRequest);
		job.error = !error ? u"History request timed out."_q
			: MTP::IgnoreError(*error) ? u"History request interrupted."_q : error->type();
		job.needsSave = true;
	}
}

void VideoManager::Impl::receive(Job &job, const MTPmessages_Messages &result) {
	if (job.rescan && job.sources[job.source]->isChannel()
		&& !job.channelVersion.observe(result.type() == mtpc_messages_channelMessages
			? std::optional(result.c_messages_channelMessages().vpts().v)
			: std::nullopt)) {
		job.unstableSnapshot = true;
		job.state = State::Failed;
		return;
	}
	auto messages = QVector<MTPMessage>();
	result.match([&](const MTPDmessages_messages &data) {
		messages = data.vmessages().v;
	}, [&](const MTPDmessages_messagesSlice &data) {
		messages = data.vmessages().v;
	}, [&](const MTPDmessages_channelMessages &data) {
		messages = data.vmessages().v;
	}, [&](const MTPDmessages_messagesNotModified &) {
		job.error = u"The server returned an unexpected history response."_q;
	});
	if (!job.error.isEmpty()) {
		job.state = State::Failed;
		job.needsSave = true;
		return;
	}
	const auto source = job.sources[job.source];
	const auto requiresBypass = job.sourceRequiresBypass(source);
	if (job.manifest.scanStats.size() == job.source) {
		job.manifest.scanStats.push_back({
			.requiresBypass = requiresBypass,
			.bypassEnabled = _session->settings().bypassCopyProtection(),
		});
	}
	auto &stats = job.manifest.scanStats[job.source];
	++stats.historyPages;
	if (messages.isEmpty()) {
		if (++job.source < int(job.sources.size())) {
			job.offset = job.snapshot = 0;
			return;
		}
		scanDisplayed(job);
		if (job.state != State::Scanning || job.hasStoryAttachment) {
			job.state = State::Failed;
			return;
		}
		const auto keys = QSet<QString>(job.discovered.keyBegin(), job.discovered.keyEnd());
		if (job.automation) {
			job.manifest.unavailable += AutomationData::MissingRetainedOccurrences(job.manifest, keys);
		}
		if (job.quizIncomplete && job.automation) {
			job.state = State::Failed;
			job.error = u"Telegram did not reveal the full quiz solution."_q;
		} else if (job.rescan) {
			job.mediaWatch->finish();
			job.mediaWatch.reset();
			if (!job.partialHistory) {
				job.changed |= !AutomationData::SameOccurrences(job.manifest, keys);
			}
			job.state = job.manifest.unavailable ? State::Failed : State::Complete;
		} else {
			job.state = State::Downloading;
			if (job.automation) {
				validateDiscovered(job);
			} else {
				job.manifest.scanComplete = true;
				job.needsSave = true;
			}
		}
		return;
	}
	auto minimum = std::numeric_limits<int>::max();
	auto maximum = 0;
	for (const auto &message : messages) {
		const auto origin = FullMsgId(source->id, IdFromMessage(message));
		CountHistoryMessage(stats, message);
		scanMessageMedia(job, origin, message, requiresBypass);
		if (job.hasStoryAttachment || job.state != State::Scanning) {
			job.state = State::Failed;
			return;
		}
		message.match([&](const MTPDmessage &data) {
			const auto id = data.vid().v;
			minimum = std::min(minimum, id);
			maximum = std::max(maximum, id);
			const auto restricted = requiresBypass || data.is_noforwards();
			if (const auto rich = data.vrich_message()) {
				if (rich->data().is_part()) {
					job.richPreviews.enqueue({ origin.msg, restricted });
				} else {
					richMedia(job, origin, *rich, restricted);
				}
			}
		}, [&](const MTPDmessageService &data) {
			minimum = std::min(minimum, data.vid().v);
			maximum = std::max(maximum, data.vid().v);
		}, [&](const MTPDmessageEmpty &data) {
			minimum = std::min(minimum, data.vid().v);
			maximum = std::max(maximum, data.vid().v);
		});
		if (job.mediaBlocker) {
			return;
		}
	}
	job.scanned += messages.size();
	if (job.source == 0) {
		job.maxId = std::max(job.maxId, maximum);
	}
	if (minimum <= 0 || (job.offset && minimum >= job.offset)) {
		job.error = u"History pagination stopped advancing; completeness cannot be confirmed."_q;
		job.state = State::Failed;
	} else {
		job.offset = minimum;
		if (!job.snapshot && maximum < std::numeric_limits<int>::max()) {
			job.snapshot = maximum + 1;
		}
	}
	job.needsSave = !job.automation;
}

void VideoManager::Impl::scanDisplayed(Job &job) {
	for (auto i = 0; i != int(job.sources.size()); ++i) {
		const auto source = job.sources[i];
		const auto requiresBypass = job.sourceRequiresBypass(source);
		auto &stats = job.manifest.scanStats[i];
		_session->data().enumerateMessages(source->id, [&](not_null<HistoryItem*> item) {
			const auto origin = item->fullId();
			const auto deleted = item->isDeletedByOther();
			auto found = false;
			DisplayedVideoMedia{
				.automation = job.automation,
				.video = [&](not_null<DocumentData*> document, bool restricted, bool rich) {
					found = true;
					const auto entry = VideoOccurrence(origin, document->id, document->size);
					const auto retained = deleted
						|| !job.discovered.contains(VideoFiles::Key(entry));
					addVideo(job, origin, document, restricted, rich, retained);
				},
				.incomplete = [&] {
					if (job.automation) {
						job.blockMediaScan(AutomationExport::DisplayIncomplete);
					} else {
						++job.manifest.unavailable;
					}
				},
				.block = [&](AutomationExport reason) { job.blockMediaScan(reason); },
				.storyAttached = [&] {
					job.hasStoryAttachment |= job.automation;
					return job.automation;
				},
				.mediaWatch = job.mediaWatch.get(),
			}.scan(item, requiresBypass || item->hasForwardProtection());
			if (deleted) {
				stats.retainedDeletedVideoMessages += found;
				job.retainedItems.push_back(origin);
			}
		});
	}
	std::sort(job.retainedItems.begin(), job.retainedItems.end());
}

void VideoManager::Impl::validateDiscovered(Job &job) {
	const auto keys = QSet<QString>(job.discovered.keyBegin(), job.discovered.keyEnd());
	AutomationData::PruneUnseen(job.manifest, keys);
	for (const auto &video : job.videos) {
		const auto key = VideoFiles::Key(video.entry);
		const auto prior = job.manifest.entries.constFind(key);
		if (prior != job.manifest.entries.cend() && prior->size != video.entry.size) {
			job.manifest.entries.remove(key);
		}
	}
	const auto folder = job.folder;
	const auto cancelled = job.cancelled;
	auto manifest = job.manifest;
	beginIO(job);
	_workers.start([=, &job, weak = base::make_weak(this)]() mutable {
		const auto error = ValidateExisting(folder, manifest, *cancelled);
		crl::on_main(weak, [=, &job, manifest = std::move(manifest)]() mutable {
			endIO(job);
			if (job.state != State::Downloading) {
				return;
			} else if (!error.isEmpty()) {
				job.state = State::Failed;
				job.error = error;
				return;
			}
			job.manifest = std::move(manifest);
			job.manifest.scanComplete = true;
			for (auto &video : job.videos) {
				const auto old = job.manifest.entries.constFind(VideoFiles::Key(video.entry));
				if (old != job.manifest.entries.cend() && old->status == u"complete"_q) {
					const auto retained = video.entry.retained;
					video.entry = *old;
					video.entry.retained |= retained;
				}
			}
			job.needsSave = true;
		});
	});
}

bool VideoManager::Impl::richMedia(
		Job &job,
		FullMsgId origin,
		const MTPRichMessage &message,
		bool requiresBypass) {
	auto visitor = mediaVisitor(job, origin);
	visitor.document = [&](const MTPDocument &value, bool restricted, bool expected) {
		scanDocument(job, origin, value, restricted, expected, true);
	};
	return visitor.scanRich(message, requiresBypass);
}

MessageVideoMedia VideoManager::Impl::mediaVisitor(Job &job, FullMsgId origin) {
	return {
		job.automation,
		[this, &job, origin](const MTPDocument &value, bool restricted, bool videoExpected) {
			scanDocument(job, origin, value, restricted, videoExpected, false);
		},
		[&job] { ++job.manifest.unavailable; },
		[&job] {
			if (job.automation) {
				job.hasStoryAttachment = true;
			}
			return job.hasStoryAttachment;
		},
		[&job] {
			if (job.automation) {
				job.partialWebPage = true;
				job.state = State::Failed;
			}
			return job.automation;
		},
		[&job](AutomationExport reason) { job.blockMediaScan(reason); },
		[&job, origin](quint64 pollId, bool restricted, bool reload) {
			if (reload) {
				job.quizSolutions.enqueue({ origin.msg, pollId, restricted });
			} else {
				job.quizIncomplete = true;
				++job.manifest.unavailable;
			}
		},
		job.mediaWatch.get(),
	};
}

void VideoManager::Impl::scanMessageMedia(
		Job &job,
		FullMsgId origin,
		const MTPMessage &message,
		bool requiresBypass) {
	auto visitor = mediaVisitor(job, origin);
	message.match([&](const MTPDmessage &data) {
		const auto restricted = requiresBypass || data.is_noforwards();
		if (const auto media = data.vmedia()) {
			visitor.scan(*media, restricted, true);
		}
		visitor.scan(data.vreply_to(), restricted);
		if (data.is_video_processing_pending()) {
			++job.manifest.unavailable;
		}
	}, [&](const MTPDmessageService &data) {
		visitor.scan(data.vaction(), requiresBypass);
		visitor.scan(data.vreply_to(), requiresBypass);
	}, [](const MTPDmessageEmpty &) {
	});
}

void VideoManager::Impl::scanDocument(
		Job &job,
		FullMsgId origin,
		const MTPDocument &value,
		bool requiresBypass,
		bool expectedVideo,
		bool rich) {
	const auto description = DescribeDocument(value, job.automation);
	if (description.kind == VideoRich::Kind::Ambiguous) {
		job.blockMediaScan(AutomationExport::AmbiguousDocument);
		return;
	} else if (description.kind == VideoRich::Kind::Other && !expectedVideo) {
		return;
	} else if (description.kind != VideoRich::Kind::Video || !description.id) {
		++job.manifest.unavailable;
		return;
	}
	const auto &entry = value.c_document();
	if (!DownloadableVideo(entry)) {
		++job.manifest.unavailable;
		return;
	}
	const auto stored = _session->data().document(description.id);
	// A history response must not overwrite the size of a document already
	// used by the display model and then verify that same overwritten size.
	if (stored->date && stored->size != entry.vsize().v) {
		++job.manifest.unavailable;
		return;
	}
	const auto document = _session->data().processDocument(entry);
	if (document->size != entry.vsize().v) {
		++job.manifest.unavailable;
		return;
	}
	addVideo(job, origin, document, requiresBypass, rich);
}

void VideoManager::Impl::addVideo(
		Job &job,
		FullMsgId origin,
		not_null<DocumentData*> document,
		bool requiresBypass,
		bool rich,
		bool retained) {
	if (requiresBypass && !_session->settings().bypassCopyProtection()) {
		++job.manifest.unavailable;
		return;
	}
	if (!document->id || document->size <= 0 || !document->hasRemoteLocation()) {
		++job.manifest.unavailable;
		return;
	}
	auto entry = VideoOccurrence(origin, document->id, document->size);
	const auto key = VideoFiles::Key(entry);
	const auto seen = job.discovered.constFind(key);
	if (seen != job.discovered.cend()) {
		if (seen->size != entry.size) {
			++job.manifest.unavailable;
		}
		if (seen->index >= 0) {
			auto &video = job.videos[seen->index];
			video.entry.retained |= retained;
			video.requiresBypass |= requiresBypass;
		}
		return;
	}
	job.discovered.insert(key, { entry.size, job.rescan ? -1 : int(job.videos.size()) });
	entry.name = VideoFiles::FileName(entry, document->filename());
	const auto old = job.manifest.entries.constFind(key);
	if (job.rescan) {
		job.changed |= old == job.manifest.entries.cend() || old->size != entry.size;
		return;
	}
	entry.retained = retained;
	if (old != job.manifest.entries.cend() && old->size == entry.size) {
		entry.name = old->name;
		entry.retained |= old->retained;
		if (!job.automation && old->status == u"complete"_q) {
			entry.status = old->status;
			entry.sha256 = old->sha256;
			_completed.insert(document->id, QDir(job.folder).filePath(entry.name));
		}
	}
	job.videos.push_back({
		std::move(entry),
		document,
		rich ? Data::FileOrigin(Data::FileOriginRichMessage{ origin }) : Data::FileOrigin(origin),
		origin,
		0,
		requiresBypass,
	});
}

void VideoManager::Impl::beginIO(Job &job) {
	job.ioPending = true;
	if (job.automation) {
		job.waits.observe(AutomationData::WaitReason::ExportFile, true, _clock.elapsed());
	}
}

void VideoManager::Impl::endIO(Job &job) {
	job.ioPending = false;
	job.waits.clear(AutomationData::WaitReason::ExportFile);
	if (!job.waitFailure.isEmpty()) {
		job.lock = nullptr;
	}
}

void VideoManager::Impl::pump() {
	using AutomationData::WaitReason;
	const auto now = _clock.elapsed();
	auto scans = 0;
	auto active = 0;
	const auto failWait = [&](Job &job, WaitReason reason) {
		if (job.current >= 0 && !job.loader) {
			_activeDocuments.remove(job.videos[job.current].document->id);
			++job.generation;
			job.current = -1;
		}
		stop(job, State::Failed);
		job.needsSave = false;
		job.waitFailure = AutomationData::WaitDetail(reason);
		if (!job.ioPending) {
			job.lock = nullptr;
		}
	};
	for (const auto &job : _jobs) {
		if (const auto timeout = job->waits.expired(now)) {
			failWait(*job, timeout->reason == WaitReason::DownloadSlot
				? job->downloadBlocker : timeout->reason);
		}
		if (job->request && job->scanRetry.expired(now)) {
			_api.request(base::take(job->request)).cancel();
			(void)finishScanRequest(*job);
		}
		if (job->automation && job->loader && !job->loader->finished()
			&& job->downloadProgress.stalled(job->loader->currentOffset(), now)) {
			job->loading.destroy();
			job->loader->cancel();
			finish(*job, job->generation, kDownloadTimeout.toString());
		}
		scans += (job->request != 0);
		active += (job->loader != nullptr || (job->ioPending && job->waitFailure.isEmpty()));
		if (job->needsSave && !job->ioPending && !job->loader) {
			save(*job);
		}
	}
	for (auto i = 0; i != int(_jobs.size()); ++i) {
		const auto index = (_roundRobin + i) % int(_jobs.size());
		auto &job = *_jobs[index];
		if (job.ioPending || job.waitUntil > now) {
			continue;
		}
		const auto scanQueued = job.state == State::Scanning && !job.request;
		if (job.automation) {
			job.waits.observe(WaitReason::ScanSlot, scanQueued && scans >= kParallelScans, now);
		}
		if (scanQueued && scans < kParallelScans) {
			scan(job);
			++scans;
		}
		if (!job.rescan && (job.state == State::Downloading
			|| (!job.automation && job.state == State::Scanning)) && !job.loader) {
			auto next = -1;
			auto pending = false;
			auto heldByManual = false;
			auto failed = job.manifest.unavailable > 0;
			for (auto j = 0; j != int(job.videos.size()); ++j) {
				const auto &video = job.videos[j];
				failed |= (video.entry.status == u"failed"_q);
				if (video.entry.status == u"pending"_q) {
					pending = true;
					const auto owner = _activeDocuments.value(video.document->id);
					heldByManual |= owner && !owner->automation;
					if (next < 0 && !owner) {
						next = j;
					}
				}
			}
			const auto canDownload = next >= 0 && active < kParallelDownloads;
			// One clock for the entire wait, even if the competing resource changes.
			if (job.automation) {
				job.downloadBlocker = next >= 0 ? WaitReason::DownloadSlot
					: heldByManual ? WaitReason::ManualDocument : WaitReason::Document;
				job.waits.observe(WaitReason::DownloadSlot, pending && !canDownload, now);
			}
			if (!pending && job.manifest.scanComplete) {
				job.state = failed ? State::Failed : State::Complete;
				job.needsSave = true;
			} else if (canDownload) {
				download(job, next);
				++active;
			}
		}
	}
	if (!_jobs.empty()) {
		_roundRobin = (_roundRobin + 1) % int(_jobs.size());
	}
	const auto running = ranges::any_of(_jobs, [](const auto &job) {
		return job->state == State::Preparing
			|| job->state == State::Scanning
			|| job->state == State::Downloading
			|| job->ioPending
			|| job->needsSave;
	});
	base::UpdatePowerSaveBlocker(
		_keepAwake,
		running,
		base::PowerSaveBlockType::PreventAppSuspension,
		[] { return tr::lng_video_export_title(tr::now); },
		[] { return static_cast<QWindow*>(nullptr); });
	if (!running && (!_panel || !_panel->isVisible())) {
		_timer.stop();
	}
}

void VideoManager::Impl::download(Job &job, int index) {
	job.current = index;
	_activeDocuments.insert(job.videos[index].document->id, &job);
	const auto generation = ++job.generation;
	auto &video = job.videos[index];
	if (!_session->settings().bypassCopyProtection()
		&& (video.requiresBypass || !job.peer->allowsForwarding())) {
		finish(job, generation, u"Copy protection is enabled."_q);
		return;
	}
	const auto path = QDir(job.folder).filePath(video.entry.name);
	const auto reuse = [&] {
		if (job.automation || video.entry.retained) {
			return QString();
		}
		const auto saved = _completed.value(video.document->id);
		return saved.isEmpty() ? video.document->filepath(true) : saved;
	}();
	const auto cancelled = job.cancelled;
	const auto size = video.entry.size;
	auto manifest = job.manifest;
	for (const auto &video : job.videos) {
		manifest.entries.insert(VideoFiles::Key(video.entry), video.entry);
	}
	const auto key = VideoFiles::Key(video.entry);
	const auto folder = job.folder;
	const auto partial = path + '.' + QUuid::createUuid().toString(QUuid::WithoutBraces) + u".partial"_q;
	beginIO(job);
	_workers.start([=, &job, weak = base::make_weak(this)]() mutable {
		auto error = QString();
		auto copied = false;
		const auto disk = QStorageInfo(folder);
		if (QFileInfo::exists(path)) {
			error = u"Destination already exists; it was not overwritten."_q;
		} else if (disk.isValid() && disk.bytesAvailable() >= 0 && disk.bytesAvailable() < size) {
			error = u"Not enough free disk space."_q;
		} else if (!reuse.isEmpty() && QFileInfo(reuse).size() == size) {
			auto &entry = manifest.entries[key];
			entry.sha256 = VideoFiles::Checksum(reuse, cancelled.get());
			entry.status = u"complete"_q;
			if (entry.sha256.isEmpty()) {
				error = u"Could not verify the reusable file."_q;
			} else {
				error = VideoFiles::Write(folder, manifest);
				if (error.isEmpty()) {
					error = VideoFiles::Copy(reuse, path, size, *cancelled, entry.sha256, manifest.privateFiles);
				}
			}
			copied = error.isEmpty();
		}
		crl::on_main(weak, [=, &job] {
			endIO(job);
			if (generation != job.generation) {
				return;
			}
			if (copied || !error.isEmpty()) {
				if (copied) {
					job.videos[job.current].entry.sha256 = manifest.entries[key].sha256;
				}
				finish(job, generation, error);
				return;
			}
			if (job.state != State::Downloading && job.state != State::Scanning) {
				finish(job, generation, u"Cancelled"_q);
				return;
			}
			auto &video = job.videos[job.current];
			++video.attempts;
			job.downloadProgress.start(_clock.elapsed());
			job.loader = std::make_unique<mtpFileLoader>(
				_session,
				video.document->videoPreloadLocation(),
				video.origin,
				UnknownFileLocation,
				partial,
				size,
				size,
				LoadToFileOnly,
				LoadFromCloudOrLocal,
				false,
				video.document->cacheTag());
			job.loader->updates() | rpl::on_next_error_done(
				[] {},
				[=, &job](const FileLoader::Error &error) {
					if (error.failureReason == FileLoader::FailureReason::FileReferenceFailure) {
						crl::on_main(weak, [=, &job] { tryRetainedCopy(job, generation, partial); });
						return;
					}
					const auto text = error.failureReason == FileLoader::FailureReason::FileWriteFailure
						? u"Could not write the video to disk."_q
						: u"Telegram could not download this video."_q;
					crl::on_main(weak, [=, &job] { finish(job, generation, text); });
				},
				[=, &job] {
					crl::on_main(weak, [=, &job] { finish(job, generation, QString(), partial); });
				},
				job.loading);
			job.loader->start();
		});
	});
}

void VideoManager::Impl::tryRetainedCopy(Job &job, int generation, const QString &partial) {
	if (generation != job.generation || job.current < 0) {
		return;
	}
	auto &video = job.videos[job.current];
	const auto item = _session->data().message(video.messageId);
	auto matches = false;
	if (item) {
		DisplayedVideoMedia{
			.video = [&](not_null<DocumentData*> document, bool restricted, bool) {
				if (document == video.document && document->size == video.entry.size) {
					matches = true;
					video.requiresBypass |= restricted;
				}
			},
			.incomplete = [] {},
			.block = [](AutomationExport) {},
			.storyAttached = [] { return false; },
		}.scan(item, job.sourceRequiresBypass(item->history()->peer) || item->hasForwardProtection());
	}
	if (!matches) {
		finish(job, generation, u"Telegram could not download this video."_q);
		return;
	}
	video.entry.retained = true;
	if (!_session->settings().bypassCopyProtection()
		&& (video.requiresBypass || !job.peer->allowsForwarding())) {
		finish(job, generation, u"Copy protection is enabled."_q);
		return;
	}
	const auto document = video.document;
	const auto key = document->cacheKey();
	const auto streamingKey = document->bigFileBaseCacheKey();
	const auto cache = &_session->data().cache();
	const auto streamingCache = &_session->data().cacheBigFile();
	const auto size = video.entry.size;
	const auto cancelled = job.cancelled;
	const auto privateFile = job.manifest.privateFiles;
	finish(job, generation, QString(), partial, [=] {
		return CopyCachedVideo(
			*cache, key, *streamingCache, streamingKey,
			partial, size, *cancelled, privateFile);
	});
}

void VideoManager::Impl::finish(
		Job &job,
		int generation,
		QString error,
		QString partial,
		Fn<QString()> stage) {
	if (generation != job.generation || job.current < 0) {
		return;
	}
	job.loading.destroy();
	job.loader = nullptr;
	auto &video = job.videos[job.current];
	const auto path = QDir(job.folder).filePath(video.entry.name);
	if (!partial.isEmpty()) {
		beginIO(job);
		const auto size = video.entry.size;
		auto manifest = job.manifest;
		for (const auto &video : job.videos) {
			manifest.entries.insert(VideoFiles::Key(video.entry), video.entry);
		}
		const auto key = VideoFiles::Key(video.entry);
		const auto folder = job.folder;
		const auto cancelled = job.cancelled;
		_workers.start([=, &job, weak = base::make_weak(this)]() mutable {
			auto &entry = manifest.entries[key];
			auto error = stage ? stage() : QString();
			if (error.isEmpty()) {
				entry.sha256 = VideoFiles::Checksum(partial, cancelled.get());
				entry.status = u"complete"_q;
				if (cancelled->load()) {
					error = u"Cancelled"_q;
				} else if (entry.sha256.isEmpty()) {
					error = u"Could not verify the downloaded file."_q;
				} else {
					error = VideoFiles::Write(folder, manifest);
					if (error.isEmpty()) {
						error = VideoFiles::Publish(partial, path, size, manifest.privateFiles);
					}
				}
			}
			if (!error.isEmpty()) {
				QFile::remove(partial);
			}
			crl::on_main(weak, [=, &job] {
				endIO(job);
				if (generation != job.generation || job.current < 0) {
					return;
				}
				job.videos[job.current].entry.sha256 = entry.sha256;
				finish(job, generation, error);
			});
		});
		return;
	}
	video.entry.error = error;
	_activeDocuments.remove(video.document->id);
	if (error == VideoFiles::ManifestTooLargeError()) {
		job.state = State::Failed;
		job.error = error;
		job.current = -1;
		job.needsSave = false;
		return;
	}
	if (error.isEmpty()) {
		video.entry.status = u"complete"_q;
		if (!job.automation) {
			_completed.insert(video.document->id, path);
			video.document->setLocation(Core::FileLocation(path));
			_session->local().writeFileLocation(video.document->mediaKey(), Core::FileLocation(path));
		}
	} else if ((error == u"Telegram could not download this video."_q || error == kDownloadTimeout)
		&& video.attempts < kMaxAttempts) {
		job.waitUntil = _clock.elapsed() + 2000 * video.attempts;
	} else if (error != u"Cancelled"_q) {
		video.entry.status = u"failed"_q;
		if (error == kRetainedUnavailable) {
			++job.manifest.unavailable;
		}
		if (error == kDownloadTimeout) {
			job.state = State::Failed;
		}
	}
	job.current = -1;
	job.needsSave = true;
}

void VideoManager::Impl::save(Job &job) {
	if (job.rescan || (job.automation && !job.manifest.scanComplete)
		|| !job.lock || !job.lock->isLocked()) {
		job.needsSave = false;
		return;
	}
	for (const auto &video : job.videos) {
		job.manifest.entries.insert(VideoFiles::Key(video.entry), video.entry);
	}
	job.manifest.state = StateKey(job.state);
	const auto manifest = job.manifest;
	const auto folder = job.folder;
	beginIO(job);
	job.needsSave = false;
	_workers.start([=, &job, weak = base::make_weak(this)] {
		const auto config = manifest.privateFiles ? std::nullopt : AutomationDisk::ReadConfig();
		const auto error = (config && AutomationDisk::InAutomationRoot(config->root, folder))
			? u"Choose a folder outside the automation directory."_q
			: VideoFiles::Write(folder, manifest);
		crl::on_main(weak, [=, &job] {
			endIO(job);
			if (!error.isEmpty()) {
				job.state = State::Failed;
				job.error = (error == VideoFiles::ManifestTooLargeError())
					? error : u"Could not save the export manifest: "_q + error;
			}
		});
	});
}

void VideoManager::Impl::stop(Job &job, State state) {
	job.scanRetry.received();
	job.waits = {};
	job.state = state;
	job.cancelled->store(true);
	if (job.request) {
		_api.request(base::take(job.request)).cancel();
	}
	if (job.loader) {
		_activeDocuments.remove(job.videos[job.current].document->id);
		++job.generation;
		job.loading.destroy();
		job.loader = nullptr;
		job.current = -1;
	}
	job.needsSave = true;
	refresh();
}

void VideoManager::Impl::resume(Job &job) {
	if (job.ioPending || !job.lock || !job.lock->isLocked()) {
		return;
	}
	job.cancelled = std::make_shared<std::atomic<bool>>(false);
	const auto scanned = job.source == int(job.sources.size());
	job.state = scanned ? State::Downloading : State::Scanning;
	job.error.clear();
	if (scanned && job.automation && !job.manifest.scanComplete) {
		validateDiscovered(job);
	}
	job.needsSave = true;
	pump();
	refresh();
}

VideoManager::Impl::Job *VideoManager::Impl::selected() {
	const auto index = _table->currentRow();
	return (index >= 0 && index < int(_jobs.size())) ? _jobs[index].get() : nullptr;
}

void VideoManager::Impl::refresh() {
	refreshStates();
	if (!_panel || !_panel->isVisible()) {
		return;
	}
	auto total = 0;
	auto doneTotal = 0;
	while (_table->rowCount() < int(_jobs.size())) {
		const auto row = _table->rowCount();
		_table->insertRow(row);
		for (const auto column : { 0, 1, 3, 4 }) {
			_table->setItem(row, column, new QTableWidgetItem());
		}
		_table->setCellWidget(row, 2, new QProgressBar(_table));
	}
	for (auto row = 0; row != int(_jobs.size()); ++row) {
		auto &job = *_jobs[row];
		auto done = 0;
		auto failed = job.manifest.unavailable;
		auto bytes = qint64(0);
		auto bytesTotal = qint64(0);
		auto firstError = QString();
		for (const auto &video : job.videos) {
			bytesTotal += video.entry.size;
			if (video.entry.status == u"complete"_q) {
				++done;
				bytes += video.entry.size;
			} else if (video.entry.status == u"failed"_q) {
				failed += (video.entry.error != kRetainedUnavailable);
				if (firstError.isEmpty()) {
					firstError = video.entry.name + u": "_q + video.entry.error;
				}
			}
		}
		if (job.loader) {
			bytes += job.loader->currentOffset();
		}
		const auto now = _clock.elapsed();
		if (now - job.speedTime >= 1000) {
			job.speed = std::max(qint64(0), bytes - job.speedBytes) * 1000. / (now - job.speedTime);
			job.speedBytes = bytes;
			job.speedTime = now;
		}
		auto status = VideoStateText(job.attention ? State::Failed : job.state);
		if (job.waitUntil > now) {
			status += u" ("_q + QString::number((job.waitUntil - now + 999) / 1000) + u" s)"_q;
		}
		auto details = QString::number(done) + u" / "_q + QString::number(job.videos.size())
			+ u" · "_q + Bytes(bytes) + u" / "_q + Bytes(bytesTotal);
		if (job.state == State::Scanning) {
			details += u" · "_q + QString::number(job.scanned) + u" messages"_q;
		}
		if (failed) {
			details += u" · "_q + QString::number(failed) + u" errors / unavailable"_q;
		}
		if (job.loader && job.speed > 0.) {
			details += u" · "_q + Bytes(qint64(job.speed)) + u"/s · ~"_q
				+ QString::number(int((bytesTotal - bytes) / job.speed / 60.) + 1) + u" min"_q;
		}
		if (job.attention && !job.attention->isEmpty()) {
			details += u" · "_q + *job.attention;
		} else if (!job.error.isEmpty()) {
			details += u" · "_q + job.error;
		} else if (!firstError.isEmpty()) {
			details += u" · "_q + firstError;
		}
		_table->item(row, 0)->setText(job.manifest.title);
		_table->item(row, 0)->setToolTip(
			job.peer->name() + u"\nID: "_q + QString::number(job.peer->id.value)
			+ '\n' + job.folder);
		_table->item(row, 4)->setText(QString::number(job.peer->id.value));
		_table->item(row, 1)->setText(status);
		_table->item(row, 3)->setText(details);
		_table->item(row, 3)->setToolTip(details + '\n' + job.folder);
		const auto progress = static_cast<QProgressBar*>(_table->cellWidget(row, 2));
		progress->setRange(0, (job.attention || job.manifest.scanComplete) ? 1000 : 0);
		progress->setValue(bytesTotal ? int(bytes * 1000 / bytesTotal) : 0);
		total += job.videos.size();
		doneTotal += done;
	}
	_summary->setText(QString::number(_jobs.size()) + u" chats · "_q
		+ QString::number(doneTotal) + u" / "_q + QString::number(total) + u" videos"_q);
	const auto job = selected();
	_pause->setText(job && job->state == State::Paused
		? tr::lng_video_export_resume(tr::now)
		: tr::lng_video_export_pause(tr::now));
	_pause->setEnabled(job && !job->automation && !job->ioPending
		&& (job->state == State::Scanning || job->state == State::Downloading || job->state == State::Paused));
	_cancel->setEnabled(job && !job->automation && job->state != State::Complete && job->state != State::Cancelled);
	_retry->setEnabled(job && !job->automation && !job->ioPending && !job->loader && !job->request
		&& (job->state == State::Failed || job->state == State::Cancelled));
}

State VideoManager::Impl::state(not_null<PeerData*> peer) const {
	Expects(&peer->session() == _session.get());
	return _states.value(QString::number(peer->id.value), State::None);
}

void VideoManager::Impl::refreshStates() {
	if (!_restoreAnnounced) {
		_restoreAnnounced = true;
		for (auto i = _states.begin(); i != _states.end(); ++i) {
			if (const auto history = _session->data().historyLoaded(PeerId(i.key().toULongLong()))) {
				history->updateChatListEntry();
			}
		}
	}
	auto current = VideoExportStates();
	for (const auto &job : _jobs) {
		auto state = job->attention ? State::Failed : job->state;
		if (job->manifest.unavailable || ranges::any_of(job->videos, [](const Video &video) {
			return video.entry.status == u"failed"_q;
		})) {
			state = State::Failed;
		}
		const auto key = QString::number(job->peer->id.value);
		current[key] = CombineVideoExportStates(current.value(key, State::None), state);
	}
	applyStates(current, true);
}

void VideoManager::Impl::applyStates(const VideoExportStates &states, bool overwrite) {
	auto changed = QStringList();
	for (auto i = states.begin(); i != states.end(); ++i) {
		if ((!_states.contains(i.key()) || overwrite)
			&& _states.value(i.key(), State::None) != i.value()) {
			_states.insert(i.key(), i.value());
			changed.push_back(i.key());
		}
	}
	if (changed.isEmpty()) {
		return;
	}
	_session->local().writePref<QString>(
		"video-export-statuses",
		SaveVideoExportStates(QString::number(_session->uniqueId()), _states));
	for (const auto &key : changed) {
		if (const auto history = _session->data().historyLoaded(PeerId(key.toULongLong()))) {
			history->updateChatListEntry();
		}
	}
}

VideoManager::VideoManager(not_null<Main::Session*> session)
: _impl(std::make_unique<Impl>(session)) {
}

VideoManager::~VideoManager() = default;

void VideoManager::chooseFolder(not_null<PeerData*> peer) {
	_impl->chooseFolder(peer);
}

void VideoManager::show() {
	_impl->show();
}

AutomationStart VideoManager::startAutomation(
		not_null<PeerData*> peer,
		const QString &folder,
		std::shared_ptr<ScanMediaWatch> mediaWatch,
		bool partialHistory) {
	return _impl->startAutomation(peer, folder, std::move(mediaWatch), partialHistory);
}

std::optional<std::vector<FullMsgId>> VideoManager::recheckDisplayCoverage(
		const QString &folder,
		const AutomationData::Verdict &verdict) const {
	return _impl->recheckDisplayCoverage(folder, verdict);
}

bool VideoManager::automationFoundStoryAttachment(const QString &folder) const {
	return _impl->automationFoundStoryAttachment(folder);
}

bool VideoManager::manualExportOwns(const QString &folder) const {
	return _impl->manualExportOwns(folder);
}

void VideoManager::stopAutomation(const QString &folder) {
	_impl->stopAutomation(folder);
}

void VideoManager::setAutomationAttention(
		not_null<PeerData*> peer,
		const QString &folder,
		const QString &detail) {
	_impl->setAutomationAttention(peer, folder, detail);
}

AutomationExport VideoManager::automationResult(
		const QString &folder,
		int &maxId,
		AutomationData::ChannelScanVersion &channelVersion,
		QString *waitFailure) const {
	return _impl->automationResult(folder, maxId, channelVersion, waitFailure);
}

VideoExportState VideoManager::state(not_null<PeerData*> peer) const {
	return _impl->state(peer);
}

QString VideoManager::StateText(VideoExportState state) {
	return VideoStateText(state);
}

} // namespace Export
