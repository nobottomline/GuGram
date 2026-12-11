#pragma once

namespace Export {

// Inline groups, nested blocks and list entries all carry real attachments.
// Take only the blocks the renderer can reach, not the page's document table.
template <typename Blocks, typename Attachment, typename Incomplete>
void WalkDisplayedRichBlocks(
		const Blocks &blocks,
		const Attachment &attachment,
		const Incomplete &incomplete) {
	for (const auto &block : blocks) {
		using Kind = decltype(block.kind);
		if (block.kind == Kind::Unsupported) {
			incomplete();
			continue;
		}
		attachment(block, block.kind == Kind::Video);
		for (const auto &item : block.mediaItems) {
			attachment(item, item.kind == Kind::Video);
		}
		WalkDisplayedRichBlocks(block.blocks, attachment, incomplete);
		for (const auto &item : block.listItems) {
			WalkDisplayedRichBlocks(item.blocks, attachment, incomplete);
		}
	}
}

} // namespace Export
