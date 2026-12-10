#pragma once

namespace Api {

template <typename Cancel, typename Finish>
void CancelCloudDraftSave(int requestId, Cancel cancel, Finish finish) {
	if (requestId) {
		cancel(requestId);
		finish();
	}
}

} // namespace Api
