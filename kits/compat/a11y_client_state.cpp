// In-process client enrichment for aurora.ui.tree/1: truthful enabled (BControl::IsEnabled) and
// focused (BWindow::CurrentFocus) without modifying HAIKU_SRC or blocking on busy windows.
#include "a11y_client_state.h"

#include <AppMisc.h>
#include <Application.h>
#include <Control.h>
#include <Looper.h>
#include <View.h>
#include <Window.h>

#include <unordered_map>

extern port_id _get_looper_port_(const BLooper* looper);

namespace aurora {
namespace {

constexpr bigtime_t kWindowLockTimeoutUs = 50000;	// 50 ms per window

struct WindowLockGuard {
	BWindow* win = nullptr;
	bool locked = false;

	WindowLockGuard(BWindow* w, bigtime_t timeout)
		: win(w)
	{
		if (win != nullptr && win->LockLooperWithTimeout(timeout) == B_OK)
			locked = true;
	}

	~WindowLockGuard()
	{
		if (locked && win != nullptr)
			win->UnlockLooper();
	}

	WindowLockGuard(const WindowLockGuard&) = delete;
	WindowLockGuard& operator=(const WindowLockGuard&) = delete;
};

UiWindow* MatchWindow(std::vector<UiWindow>& windows, std::vector<bool>& matched, BWindow* win)
{
	const port_id port = _get_looper_port_(win);
	const int32 token = _get_object_token_(win);

	for (size_t i = 0; i < windows.size(); ++i) {
		if (matched[i]) continue;
		if (windows[i].client_looper_port >= 0 && windows[i].client_looper_port == port
			&& (windows[i].client_token < 0 || windows[i].client_token == token)) {
			matched[i] = true;
			return &windows[i];
		}
	}

	for (size_t i = 0; i < windows.size(); ++i) {
		if (matched[i]) continue;
		if (windows[i].client_token >= 0 && windows[i].client_token == token) {
			matched[i] = true;
			return &windows[i];
		}
	}

	const char* title = win->Title();
	if (title != nullptr) {
		for (size_t i = 0; i < windows.size(); ++i) {
			if (matched[i]) continue;
			if (windows[i].title == title) {
				matched[i] = true;
				return &windows[i];
			}
		}
	}

	return nullptr;
}

void WalkViewTree(BView* view, BView* focusedView, const std::unordered_map<int32_t, UiNode*>& byToken)
{
	if (view == nullptr) return;

	auto it = byToken.find(_get_object_token_(view));
	if (it != byToken.end()) {
		UiNode* node = it->second;
		if (BControl* ctrl = dynamic_cast<BControl*>(view))
			node->enabled = ctrl->IsEnabled();
		node->focused = (view == focusedView);
	}

	const int32 count = view->CountChildren();
	for (int32 i = 0; i < count; ++i)
		WalkViewTree(view->ChildAt(i), focusedView, byToken);
}

}	// namespace

void EnrichUiSnapshotFromClient(std::vector<UiWindow>& windows)
{
	if (be_app == nullptr || windows.empty()) return;

	std::vector<bool> matched(windows.size(), false);
	const int32 winCount = be_app->CountWindows();
	for (int32 i = 0; i < winCount; ++i) {
		BWindow* win = be_app->WindowAt(i);
		if (win == nullptr) continue;

		WindowLockGuard guard(win, kWindowLockTimeoutUs);
		if (!guard.locked) continue;

		UiWindow* target = MatchWindow(windows, matched, win);
		if (target == nullptr) continue;

		std::unordered_map<int32_t, UiNode*> byToken;
		byToken.reserve(target->nodes.size());
		for (UiNode& n : target->nodes)
			byToken[n.token] = &n;

		BView* focusedView = win->CurrentFocus();
		const int32 childCount = win->CountChildren();
		for (int32 c = 0; c < childCount; ++c)
			WalkViewTree(win->ChildAt(c), focusedView, byToken);

		// BView::Parent() intentionally returns NULL for direct children of fTopView, so check
		// the window's handler list to enrich fTopView (the "window-root" node) as well.
		const int32 handlerCount = win->CountHandlers();
		for (int32 h = 0; h < handlerCount; ++h) {
			if (BView* v = dynamic_cast<BView*>(win->HandlerAt(h))) {
				auto it = byToken.find(_get_object_token_(v));
				if (it != byToken.end() && !it->second->focused.has_value()) {
					if (BControl* ctrl = dynamic_cast<BControl*>(v))
						it->second->enabled = ctrl->IsEnabled();
					it->second->focused = (v == focusedView);
				}
			}
		}
	}
}

}	// namespace aurora
