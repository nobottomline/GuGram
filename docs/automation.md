# GuGram video automation

Video automation is opt-in. Put this configuration in
`~/.config/gugram/automation.json` on the ingest host:

```json
{
  "schema": 1,
  "enabled": true,
  "command": "$r2",
  "root": "/absolute/path/to/ingest"
}
```

Use a private root shared only with the ingest service. GuGram reloads
the file without a restart. If the file is absent, disabled or invalid, no
automation requests are made and manual video downloads keep working. Changing
the root or disabling automation stops the background jobs on that client.
Signing out stops only that account's work. Jobs on disk can resume when the
account signs in again.

With automation enabled, the normal desktop composer saves drafts only on
this Mac, even when sending a message. The only cloud writes are the guarded
status drafts described below. Leave command drafts on another synced Telegram
client, or use Saved Messages on this Mac. Disabling automation restores normal
draft sync.

## Starting a job

- **Draft**: leave `$r2` in the chat without sending it. GuGram accepts
  a chat-level draft once per peer and Telegram server date, without clearing
  it. GuGram atomically records the observation before returning from the
  draft handler, even if that chat's previous deletion is still in flight. The new run waits for that
  outcome to be reconciled and, if the previous run completed, for the ingest service to
  archive it. Topic and monoforum drafts are ignored.
  If draft discovery must be repeated after a sync gap, the server's draft on
  reread is authoritative. A draft removed or replaced before that reread does
  not start a job unless GuGram had already recorded the command.
- **Saved Messages**: forward a message to Saved Messages, then send
  `$r2` as a reply to that copy. The forwarded copy's `saved_from_peer`
  identifies the chat, not the original author. GuGram accepts each reply
  from the account owner once by message ID, even when Telegram omits the
  outgoing flag. It leaves both messages in place and does not
  reinterpret an accepted reply after an edit. GuGram polls from a per-account
  history cursor, including replies sent while it was offline. If it cannot
  resolve the peer directly, it uses the forwarded copy as Telegram message
  context. If the owner removes that copy before GuGram reads it as the
  reply target, the reply has no target and creates no job, even if the
  reply remains in Saved Messages. This is the same rule as removing a draft
  before GuGram reads it. GuGram retries unresolved commands from disk without
  blocking later replies. On the first successful start for each account and
  root, it saves the top Saved Messages ID (zero for an empty history) as its
  initial cursor. It does not scan or advance the cursor until that boundary is on
  disk. Only commands with higher IDs are new, even when Telegram timestamps
  them in the same second. Restarting or recreating the configuration file
  does not change the boundary. On upgrade from a timestamp-based boundary,
  GuGram keeps already queued replies and starts from the greater of its
  persisted cursor and the current top ID. Replies not yet queued at that
  point are not backfilled.
- **Agent**: run `the ingest service's pull command`. The CLI
  publishes `requests/<uuid>.json` with only `schema: 1`, `account` and
  `peer`. The IDs are decimal strings. A well-formed request stays in the
  queue until the account signs in and the peer resolves. GuGram removes it
  after writing the job. GuGram renames malformed or invalid requests to
  `*.rejected`. An I/O error leaves the file queued for a later read.

The Telegram entry points accept only `$r2`, case-insensitive, as the
entire trimmed text. Every command means export, upload, then delete. There
is no mode or submission order to reconcile. An unseen draft date, a new
reply ID or a new request file starts a fresh run. If GuGram restarts
between accepting a request and removing its file, it acknowledges the
same file without starting a second run. GuGram never clears command drafts
directly. To retry, leave a new draft, send a new reply or submit a new request.

Automated jobs download directly from Telegram into their own folder. For a
video still displayed in the chat, if Telegram cannot refresh the file
reference, GuGram reads only its own Telegram media cache. It saves a copy
only if it can read every byte in one pass and the byte count matches the
Telegram document. It never uses saved or downloaded files from outside its
cache for this fallback, even if they are the right size. If the cache has
no complete copy, the job goes to attention.
The manual exporter refuses the active automation root and any destination
inside it, including paths that resolve there through a symbolic link.
A manual export for the same chat elsewhere can run alongside automation.
If manual work holds a scan slot, download slot, or required document, the
automated job can time out without cancelling that manual work.
Before waiting for the ingest service, GuGram checks the manifest and local exporter.
If a manual export took the folder, or the automated manifest is missing,
invalid or incomplete, only that job goes to attention.
On resume, a file can be reused only for the same occurrence and document
if it matches the SHA-256 recorded at download. A missing or mismatched hash
means the file is downloaded again. Manifests from older builds do not
authorize deletion. Retrying the export downloads those files again. If the
previous job is complete and still on disk, GuGram waits for the ingest service to archive
it before starting a new run. Those commands stay queued without using a
scheduler slot. When jobs and command intake both need the file worker, they
alternate passes. Jobs take turns, as do drafts, Saved Messages and CLI
requests. An idle source yields its turn. A pending state write only blocks
commands for its own chat. A ready CLI request for the same chat gets a chance
to replace the run before a new deletion request. If it is still queued when
the grace period expires, the deletion job resumes its normal checks. GuGram
leaves the request queued and still requires a fresh, covering confirmation.
Automated jobs appear in the export queue and badge without opening a picker
or a queue window. Manual jobs remain independent.

## Status on the phone

GuGram can show `⏳ r2: скачано 3 из 12 · в облаке 1 из 12` in the
chat's cloud draft. The downloaded count and total come from GuGram's own
manifest. The total has a `+` suffix until scanning finishes.
`progress/<account>_<peer>.json` supplies the verified count for the current
run. A missing report or one for a different run counts as zero. The
displayed cloud count never exceeds the downloaded count. If the run needs
attention before deletion, GuGram shows `⚠ r2: <reason>` instead. These are
drafts, never sent messages or commands.

Immediately before every write, GuGram reads the draft directly from Telegram
and compares the full snapshot, including text, entities, reply, media,
both web-preview flags, message effect, suggested post, rich content and
server date. Only an empty draft, the exact accepted command or the last
status confirmed for this run can be replaced. An empty draft also works
for runs started in Saved Messages or by the CLI. Any other draft stops
status updates for the run. An identical command typed again in the same
second can be indistinguishable from the one already accepted. One five-second
monotonic deadline covers the read, queued update processing and the handoff
to MTProto. A pause, system sleep, reconnect or later draft observation for
that chat invalidates the read before handoff. MTProto checks a sleep-aware
clock again immediately before handing the one-shot request to the transport.
An expired or invalidated request that has not reached the transport is
dropped without a server read.

GuGram recognizes its plain status format as preview-only when Telegram sends
it back in dialogs or updates, including after a restart. It updates the
cloud snapshot and the chat-list preview without changing the local editor,
its cursor or its unsynced input. The status format is reserved for these
previews, not proof that the automation may overwrite a draft.

Telegram's save call returns only a boolean. After a successful response,
GuGram reads the draft back and records its server date only if the full
content matches what it sent. A refusal, timeout, missing readback or
mismatch stops status updates for the run. Export progress and attention
details remain in the queue. The run-scoped record under
`gugram/<account>/status/` stores only confirmed ownership and whether
status updates have stopped. An interrupted save is not replayed or
reconciled after restart, and an unconfirmed draft does not grant ownership.

GuGram writes only when the status text changes, at least 30 seconds apart
per chat across runs. Before dispatch, GuGram skips chats with unsynced input
in the desktop composer. The read and write are separate Telegram requests, so
there is still a narrow window in which an edit from another device can be
overwritten. Status writes stop before the run starts its final rescan, even
if it later needs attention or returns to export. GuGram drops queued status
writes at that point. Neither deletion nor command intake waits for a status
write or its readback. A status write already transmitted when deletion
starts can still land afterwards, leaving an empty chat with a `⏳ r2` draft.
The owner can remove that draft. No data is lost.

## Files and deletion

Automation job files live in the shared private root. Jobs are
`jobs/<account>_<peer>.json`. Exports use
`exports/account_<account>/<chat>_<peer>/video-export.json` and the existing
video receipt format. Job and queue records are replaced atomically. Each
account's Saved Messages initial top ID, cursor, pending replies, observed
drafts, acceptance clock and command receipts are stored under
`gugram/<account>/`. The cursor advances in the same write that saves a pending
reply and its forwarded-message context. A per-chat journal stages acceptance before publishing a job and its
command receipt.
Telegram command receipts survive archival. An old job record with
unsupported fields is not resumed, and an old receipt that cannot be read
as a current job does not suppress the command. A blocked export directory
puts its job in attention. If the job JSON path itself is blocked, GuGram
preserves the obstruction and stores attention in `gugram/<account>/attention/`. That
reason appears in GuGram's queue, but not in the ingest service's status until a job can be
written to `jobs/`. A new command can retry after the path is fixed.
An interrupted write for one chat does not stop the other chats. If a command
journal cannot be read, GuGram puts that chat in attention before renaming
the journal to `*.corrupt` for inspection. The previous deletion is not
resumed. A new command starts a clean run with a fresh confirmation, and
already accepted commands do not replay. File polling and publication run
off the UI thread, except for the small atomic draft observation write.
GuGram does not connect to cloud storage.

An exported job has a complete scan, no unavailable videos and a complete
SHA-256 receipt for each occurrence. GuGram limits manifests to 64 MiB on
both read and write. Exceeding the limit puts the job in attention with the
reason shown in the queue.

A completed export records optional `scan_stats` in its manifest, even if
the history contains no videos. `history_pages` counts accepted history
pages, including each source's final empty page. `sources` lists the current
chat first and a migrated basic group second, if present. Each source has
`history_pages`, `messages_scanned`, and one class per message:
`empty`, `service`, `no_media`, `document_video_attribute`,
`document_video_mime`, `document_other`, `photo`, `webpage`,
`paid_media`, `poll`, `unsupported` or `other`. The document classes
inspect both the primary document and its alternatives. A video attribute
takes precedence over a declared `video/*` MIME type. The overlapping
`rich_message`, `webpage_with_embed`, `webpage_video_preview_without_document`
and `message_noforwards` counters describe additional properties.
`retained_deleted_video_messages` counts in-memory deleted messages with at
least one recognized video document, separately from the server page totals.
A video preview without a document is a web page of type video with a
preview photo but no direct document. `requires_bypass` and
`bypass_enabled` record the source's forwarding restriction and the client
setting when its first page arrived. The counts describe the top-level
history response and the separate local scan. They do not change video
classification or contain IDs, names, message text or filenames. The final rescan does not
rewrite the export manifest, and coverage does not depend on these fields.

Only a verified verdict for the same
run, covering every manifest key and hash, can complete a job. A missing,
pending or stale verdict never authorizes deletion. A deletion job rescans
the full history, including the basic group history that predates a
supergroup migration.

Migration discovery reads the old chat ID and its forwarding restriction
without applying full channel info to the live chat. Draft discovery reads
commands without applying drafts or their previews to the live chat. If a
real sync reports a new history availability boundary, it keeps messages
already marked as deleted by someone else.

The export includes what GuGram displays. After the server-history pass in
both scans, GuGram walks all in-memory messages in the chat and its migrated
source. It uses the current attachments, including bot replies that temporarily
replace a message, applied web previews and collages, and nested rich content.
A video found only in this pass is kept as `"retained": true` and uses the
same occurrence key and file verification as a server-history video.
Deleted messages still visible in the chat are included. If a known retained
occurrence disappears after restart and is not in server history, GuGram puts
the job in attention without dropping its receipt. Local retention also does
not survive server-side deletion of a forum topic. When the client learns
that the topic was deleted, it removes the topic's locally kept messages.
A missing or unidentified displayed video also puts the job in attention.
A retained deleted message with a poll remains a blocker because the shared
poll can change independently.

An empty server history is not proof that a deletion request succeeded. In
a private chat or bot dialog, GuGram uses the highest verified retained
message ID as a positive deletion bound. It never sends an unbounded
history deletion to replace a zero server head. With an empty history,
basic groups, channels and supergroups go to attention without a leave
request or local cleanup. Leaving cannot be bounded by a message ID.

Immediately before every deletion request and again before its local
cleanup, GuGram checks the currently displayed videos against the verified
verdict by chat, message, document, size and hash. If any displayed video is
unidentified or lacks a matching verified receipt, GuGram stops and puts the
job in attention. This applies to ordinary messages as well as retained
deleted messages, even if Telegram already confirmed the server request.
Only the exact retained message IDs from the final scan may be explicitly
cleared. An uncertain response also leaves the job in attention.
A partial cached web page also puts an automated job in attention in either
scan. GuGram does not try to fetch the full page. An open-answer poll or an
unclosed poll with answer attachments puts the job in attention in either
scan, even if no current answer contains video. A forwarded poll's source
can change its attachments without an update in the chat being exported.
Without Telegram's video attribute, a generic or unknown MIME type or a
MIME type or extension for a container that can carry video puts the job in
attention in either scan. For example, `audio/mp4` and `.m4a` are ambiguous
even if another video in the chat is already verified. GuGram checks only
the declared MIME type and filename, never the file contents. These
restrictions do not change manual exports.

Automated history pages, channel-source lookup, full rich-message requests
and poll-result requests have three attempts each, with a 60-second
response deadline per attempt.
Flood waits delay retries as requested by Telegram. Persistent failure
puts the job in attention. An automated video download that receives no new
bytes for 120 seconds is cancelled, freeing its download slot. The timeout
counts as one of the three attempts. If the last attempt stalls, the job
goes to attention. This timeout does not apply to manual downloads.
Any story attachment puts the automated job in attention, whether the
story contains a photo or video or is unavailable. This applies to both the
initial scan and the final rescan, including stories embedded in link
previews. Story media can change independently of the chat history. Manual
exports can still download video carried by an available story. In both scans,
closed paid or invoice media is unavailable, even if the preview has no
`video_duration`. Only full media can be inspected for video. GuGram does not
unlock the attachment or spend Stars. If the migration source is unconfirmed,
GuGram loads full channel info. Any new, replaced or
missing occurrence returns the job to export. After a complete export scan,
missing server occurrences are dropped from the manifest without removing their files.
The job stays in export until the resulting manifest is complete. A verdict for
a larger set of occurrences cannot authorize deletion after pruning.

GuGram checks the group's ownership, the rescan's top message ID and the
server's account update state before every deletion request. Disabling
automation or changing its root invalidates any pending confirmation. A pending
difference, an update gap, or a changed history version invalidates the
rescan. If the gap is too old for Telegram to replay, GuGram fetches the
latest account state, restarts update fetching, and rereads cloud drafts
before allowing another deletion. In private chats and basic groups, GuGram
tracks new, edited and deleted messages for that chat, including the
original basic group when scanning a migrated supergroup. Poll results,
paid-media updates and web preview updates can invalidate a scan without
changing the message ID. Polls and web previews can be shared across chats.
Poll updates, server web page updates and local preview changes invalidate
only final rescans that contain the updated poll or page ID. GuGram tracks
IDs from nested attachments as well as direct attachments. It holds updates
that arrive during a scan until it knows whether the ID occurs in the
history. After the scan, it checks each shared-media update against those IDs.
Open-poll answer service messages have no poll ID. They still invalidate all
active final rescans on receipt, before Telegram's update-sequence checks
can defer or skip them while the source chat catches up. Other media updates
still invalidate all rescans if they do not identify their chat. Advances in
common `pts` from unrelated activity do not invalidate a scan that has caught up.

An incomplete or lossy sync invalidates every active final rescan of the
account, even when Telegram identifies the source channel. A forwarded poll
can change without changing the copy chat's top message or channel `pts`.
The update paths in `api_updates.cpp` that trigger this are:

- A new MTProto session, a new account `getDifference`, an account sequence
  gap, or an account or channel PTS gap reported by `PtsWaiter`, including
  later packets held behind the gap. Starting a channel difference also
  invalidates rescans if the channel's deferred PTS queue is being discarded.
- Account `differenceSlice` and `differenceTooLong`, a failed `getDifference`,
  or failure of the `getState` used after `differenceTooLong`.
- `updateChannelTooLong` with unknown or newer PTS, or an unloaded channel,
  ordinary or empty non-final channel differences, `channelDifferenceTooLong`
  even when marked final, and failed channel difference requests.
- Filtered channel range differences, including final and empty replies,
  failures and cancellation when replacing the filtered request. If there is
  no usable range, the original `channelDifferenceTooLong` has already
  invalidated the rescans.
- Push packets not fully applied while account difference is in progress,
  and new messages, edits, pins, deletions and web page updates skipped while
  the source channel is fetching its difference.
- A channel message or channel read-contents update deferred because the
  channel is not loaded, an invalid or unmatched short-sent message, and
  updates that trigger account difference because a packet is too long or
  peer data is missing.

Stale sequence or PTS duplicates and the second pass over message IDs already
applied by `feedMessageIds` do not represent missing updates. A final,
unfiltered channel difference is not a gap by itself. Its individual
history and shared-media changes still invalidate the affected scans.

Saved Messages tracks its own history revision. Unrelated known updates
do not make it stale, but an unknown account gap does. A confirmed loss of
history access during synchronization or scanning puts the job in attention. Channels and supergroups require the channel `pts` to match
across scan pages, local state and the final history check.
If the final snapshot is invalidated six times in a row, the job goes to
attention. That retry count survives restarts and resets on a new run or
after the job makes progress by re-exporting or completing a deletion step.
History deletion passes the rescan's top message ID to Telegram as an upper
bound. These checks are not an atomic Telegram API operation.

In `deleting`, GuGram atomically writes a random `confirm` nonce to the job.
The ingest service answers in the verdict with the same nonce in `confirmation` only after
checking that every holding copy is still present in cloud storage. GuGram consumes the
confirmation once and only during the 60 seconds starting at `confirmedAt`,
the start of that check. A separate monotonic deadline limits the nonce to
60 seconds from publication, even if the system clock is set back. The verdict
must still cover the current run and manifest. GuGram replaces an unanswered
nonce at the monotonic deadline without sending a deletion request. An expired
confirmation, the next request, and a retry after restart also require a new
nonce. GuGram stops after five nonce publications for an active run in
the current process, even if the ingest service never answers. The ingest service also tracks the
nonces it has seen across restarts and writes a lasting attention verdict
if it sees more than five.

Users and bots use bounded history deletion. Basic groups with nonempty
server history leave first, then delete bounded history, with a separate
confirmation for each request.
GuGram records the group's confirmed stages separately from the bound so a
restart does not repeat a confirmed leave or mistake it for confirmed history
removal. Once Telegram confirms the leave, GuGram retries only the state write
every ten seconds until `left` is saved. It neither repeats the leave nor starts
history deletion while that write is pending. After the write succeeds, new
commands can be accepted and the separate history step still requires its own
fresh confirmation. Once Telegram confirms history deletion and displayed
videos pass the local cleanup checks, GuGram retries writing `done` every ten
seconds until the write succeeds. It does not ask Telegram to delete again. If GuGram restarts with an
armed step or waits 60 seconds without
a deletion response, it checks the outcome using the saved history bound or
the account's membership. The bounded check starts below the first excluded
ID so newer messages cannot hide history inside the bound. A sync gap
invalidates the scan for the next request, not the bound for a request whose
result is still unknown. Only that chat waits. GuGram allows up to three
outcome probes, each with a 60-second response deadline, within a five-minute
reconciliation window. On exhaustion it records `исход удаления неизвестен`
in attention and does not resend the deletion for that run.
If Telegram reports a partial history deletion, GuGram records the outcome
and rescans before continuing. The scan may find fewer occurrences than the
verified manifest, but an added or replaced video still requires a new export
and verdict. Channels and supergroups with nonempty server history use leave
without deleting history. GuGram never
revokes messages for anyone else, deletes anything in Saved Messages, or
leaves a group or channel owned by the account. It checks Telegram for the
outcome of an interrupted deletion before trying again.

GuGram arms the deletion journal and verifies coverage against the
manifest before the final Telegram checks. After the final history and
account-state replies, it rereads the verdict, configuration and current job
on the main thread immediately before each delete or leave request. The
on-disk run, deleting state, confirmation nonce, deletion phase and message
bound must still match. Any unfinished command-intake journal for that
account blocks submission. This includes a replacement run whose job file
was written but whose command receipt could not be saved. GuGram also checks
the exact verdict bytes and consumes the fresh confirmation, without
rereading the manifest or going back to a file worker. If a check fails,
the job waits or revalidates without sending a request. Telegram has no
conditional delete tied to the checked version. A change can still race these final
reads and submission. The upper message ID cannot exclude an updated video
in an older message, and leaving a channel is not bounded by message ID.

MTProto may retransmit an already submitted request after reconnect. GuGram
only submits a request inside the window opened by its fresh confirmation.
That window bounds GuGram's submission, not MTProto delivery or execution
on Telegram's servers.

## Waits and retry limits

Job deadlines and retry delays use monotonic time. A polling tick does not
renew a deadline. A response must arrive before its request deadline.
GuGram honors Telegram flood backoff. If a job's deadline expires first,
GuGram stops the job instead of sending early. Exhausted jobs go to
attention with a reason specific to the operation.

| Wait | Deadline and retry policy |
|---|---|
| Direct peer lookup and dialog fallback | Each direct lookup and dialog page gets 60 seconds per attempt, up to three failed attempts. Pending drafts, Saved Messages replies, and request files retry both paths after transient failures. A new burst starts after ten minutes or a longer flood wait. Dialog lookup resumes at the failed page. An existing job keeps its own ten-minute limit for peer resolution, including missing connectivity. |
| Rights or membership check, final history head, final account state | Independent 60-second request deadlines and three attempts for each check. A check that has failed also has a ten-minute ceiling across backoff. A successful history check does not reset the account-state budget. |
| Account and channel differences | Ten minutes of continuous lack of readiness per job. GuGram schedules at most three synchronization nudges per continuous wait. The underlying Telegram update and difference requests are shared with the client and are not cancelled on automation timeout. |
| Cloud drafts | GetAllDrafts and targeted peer-dialog rereads get 60 seconds per request. Discovery pauses for ten minutes or the longer flood delay after three failures, then starts a fresh observation cycle. Targeted rereads retry at most three times per observed revision. A deletion job waits at most ten minutes for draft readiness. |
| Status drafts | Five seconds from the preflight read to dispatch. A queued write gets at most one second of the remaining budget. The save has 30 seconds for its response. A successful response gets one readback with an eight-second limit. These waits affect only status updates, never deletion or command intake. |
| Saved Messages | The initial history head, history pages, replied-message batches, and context lookups get 60 seconds per request. The initial head request retries after 15 seconds or the longer flood delay until it succeeds. After three failures, history discovery and context lookup pause for ten minutes or the longer flood delay before trying again. A deletion job waits at most ten minutes for Saved Messages readiness, including unresolved commands for that chat. |
| Ready CLI request for a deleting chat | 60 seconds from when a request first blocks the run. Retries and backoff do not renew the deadline. The request stays in the intake queue if it has not been accepted. |
| Export start, scan slots, download slots, required document | Ten minutes of continuous blocking for each wait. Download slots and document locks share one clock so a change in what is blocking the download cannot restart it. Waiting for a slot never cancels its owner. |
| Export history, migration source, rich messages and poll results | Three attempts with 60 seconds per response. Backoff after a failure cannot defer automated scan work for more than ten minutes. A valid next page or completed refetch starts a new request budget. |
| Video download | 120 seconds without new bytes, with up to three attempts. No inactivity cancellation for manual downloads. |
| Local file workers | Ten minutes per export operation (opening or locking a folder, validating existing files, preparing a download, hashing or publishing a download, and saving the manifest), per job coverage read, and per job-state write. A timed-out operation is not replayed while in flight. Late state writes for attention or confirmed deletion outcomes can still complete. Coverage reads or job writes waiting on the OS are isolated from other chats while a worker remains available. Other state writes have up to three attempts. |
| Deletion confirmation, request and reconciliation | 60 seconds per nonce, up to five publications per active run in the client. A submitted delete or leave has a 60-second response deadline and is never repeated on that response budget. Recovery uses up to three 60-second probes in five minutes. A deletion flood delay longer than the job's ten-minute wait goes to attention without sending another request. |
| Unstable final rescan | Six consecutive invalidations exhaust the persisted budget. |

The account-wide file pass (prepare directories, recover pending command
transactions, enumerate jobs and requests, or update shared command state)
also has a ten-minute callback deadline. It discards an overdue result, but
does not run another account-wide writer concurrently with a filesystem call
still blocked in the OS. If the filesystem itself is unavailable, GuGram
cannot promise a durable attention record until writes are possible.

Waiting at `exported` for the ingest service's first covering verdict is a parked protocol
state, not a running RPC. An unaccepted command for an offline account,
a peer still unknown to Telegram, or a completed run waiting for the ingest service to
archive it likewise stays queued without an active job deadline. No
authorization is granted by any of these waits.

An attention job shows its reason in GuGram's export queue and, when the job
file is writable, in the job record used by the ingest service. While automation is enabled,
GuGram retries failed attention writes every ten seconds, without resuming
deletion for that run. It accepts new commands for the chat once the state is
saved. Automation sends no chat messages. GuGram emits no automation logs containing chat names, paths,
message text or identifiers.

Command identity, request validation and recovery, Saved Messages reply
matching and sync, draft recovery, status draft deadlines and readback,
isolation of status writes from command intake and deletion, command rotation
and CLI grace, shared job deadlines, retry budgets, scan and download
deadlines, incomplete channel
differences, closed paid previews, quiz-result completeness, coverage, final verdict
rereads, deletion confirmation and reconciliation, reserved
destinations and corrupt journal recovery have standalone tests in
`tests/video_export`. Testing real cloud drafts,
forwarded replies, attached stories, partial cached pages and the three
deletion paths requires a Telegram test account.

For the full exchange format and service-owned state and quarantine, see
the ingest service's contract.
