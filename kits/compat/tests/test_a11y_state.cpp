// Verifies Milestone 5A: truthful enabled (BControl::IsEnabled) and focused (BWindow::CurrentFocus)
// enrichment in aurora.ui.tree/1 without HAIKU_SRC patches, including bounded lock-timeout safety.
#include <Application.h>
#include <Button.h>
#include <CheckBox.h>
#include <StringView.h>
#include <View.h>
#include <Window.h>

#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <thread>
#include <vector>

#include "a11y_client_state.h"
#include "server.h"

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

struct TestWin : BWindow {
	BView* bg = nullptr;
	BStringView* label = nullptr;
	BButton* btnEnabled = nullptr;
	BButton* btnDisabled = nullptr;
	BCheckBox* chkEnabled = nullptr;
	BCheckBox* chkDisabled = nullptr;

	TestWin()
		: BWindow(BRect(20, 20, 359, 239), "A11y State Test", B_TITLED_WINDOW, 0)
	{
		bg = new BView(Bounds(), "bg", B_FOLLOW_ALL, B_WILL_DRAW);
		AddChild(bg);

		label = new BStringView(BRect(10, 10, 200, 30), "label", "Plain Label");
		bg->AddChild(label);

		btnEnabled = new BButton(BRect(10, 40, 140, 70), "btn_enabled", "Enabled Btn", new BMessage('btne'));
		bg->AddChild(btnEnabled);

		btnDisabled = new BButton(BRect(160, 40, 300, 70), "btn_disabled", "Disabled Btn", new BMessage('btnd'));
		btnDisabled->SetEnabled(false);
		bg->AddChild(btnDisabled);

		chkEnabled = new BCheckBox(BRect(10, 90, 150, 115), "chk_enabled", "Enabled Chk", new BMessage('chke'));
		bg->AddChild(chkEnabled);

		chkDisabled = new BCheckBox(BRect(160, 90, 310, 115), "chk_disabled", "Disabled Chk", new BMessage('chkd'));
		chkDisabled->SetEnabled(false);
		bg->AddChild(chkDisabled);
	}
};

static const aurora::UiNode* FindNode(const aurora::UiWindow& w, const char* name)
{
	for (const aurora::UiNode& n : w.nodes) {
		if (n.name == name) return &n;
	}
	return nullptr;
}

static void CheckJsonState(const aurora::UiNode* node, const char* name,
	const char* wantEnabled, const char* wantFocused)
{
	CHECK(node != nullptr, "missing node '%s'", name);
	if (node == nullptr) return;

	Json j = aurora::A11yNodeJson(*node, true);
	const Json* st = j.get("state");
	CHECK(st != nullptr && st->isObject(), "%s: missing state object", name);
	if (st == nullptr) return;

	const Json* en = st->get("enabled");
	const Json* fo = st->get("focused");
	CHECK(en != nullptr && fo != nullptr, "%s: missing enabled/focused keys", name);
	if (en == nullptr || fo == nullptr) return;

	auto dumpVal = [](const Json& v) -> std::string { return v.Dump(); };
	std::string gotEn = dumpVal(*en);
	std::string gotFo = dumpVal(*fo);
	CHECK(gotEn == wantEnabled, "%s: JSON state.enabled = %s, want %s", name, gotEn.c_str(), wantEnabled);
	CHECK(gotFo == wantFocused, "%s: JSON state.focused = %s, want %s", name, gotFo.c_str(), wantFocused);
}

int main()
{
	setenv("AURORA_APPSERVER_PRESENT", "0", 1);
	BApplication app("application/x-vnd.aurora-test-a11y-state");
	TestWin* w = new TestWin;
	w->Show();

	aurora::Frame f;
	for (int i = 0; i < 300 && !aurora::last_frame(0, &f); ++i)
		snooze(10000);
	CHECK(f.width > 0, "no initial frame rendered");

	// Focus btn_enabled.
	CHECK(w->Lock(), "failed to lock window");
	w->btnEnabled->MakeFocus(true);
	w->Sync();
	w->Unlock();

	// 1. Raw server snapshot keeps enabled/focused as nullopt (JSON null).
	std::vector<aurora::UiWindow> raw = aurora::ui_snapshot();
	CHECK(raw.size() == 1, "expected 1 window in snapshot, got %zu", raw.size());
	if (!raw.empty()) {
		CheckJsonState(FindNode(raw[0], "btn_enabled"), "raw.btn_enabled", "null", "null");
		CheckJsonState(FindNode(raw[0], "label"), "raw.label", "null", "null");
	}

	// 2. Enriched snapshot reports truthful enabled/focused for controls and honest null enabled for non-controls.
	std::vector<aurora::UiWindow> wins = aurora::ui_snapshot();
	aurora::EnrichUiSnapshotFromClient(wins);
	CHECK(wins.size() == 1, "expected 1 window after enrichment, got %zu", wins.size());
	if (!wins.empty()) {
		CheckJsonState(FindNode(wins[0], "btn_enabled"), "btn_enabled", "true", "true");
		CheckJsonState(FindNode(wins[0], "btn_disabled"), "btn_disabled", "false", "false");
		CheckJsonState(FindNode(wins[0], "chk_enabled"), "chk_enabled", "true", "false");
		CheckJsonState(FindNode(wins[0], "chk_disabled"), "chk_disabled", "false", "false");
		CheckJsonState(FindNode(wins[0], "label"), "label", "null", "false");
		CheckJsonState(FindNode(wins[0], "bg"), "bg", "null", "false");
		CheckJsonState(FindNode(wins[0], "fTopView"), "fTopView", "null", "false");
	}

	// 3. Mutate focus and enabled state, re-enrich, verify transitions.
	CHECK(w->Lock(), "failed to lock window for mutation");
	w->chkEnabled->MakeFocus(true);
	w->btnDisabled->SetEnabled(true);
	w->Sync();
	w->Unlock();

	std::vector<aurora::UiWindow> after = aurora::ui_snapshot();
	aurora::EnrichUiSnapshotFromClient(after);
	if (!after.empty()) {
		CheckJsonState(FindNode(after[0], "btn_enabled"), "after.btn_enabled", "true", "false");
		CheckJsonState(FindNode(after[0], "btn_disabled"), "after.btn_disabled", "true", "false");
		CheckJsonState(FindNode(after[0], "chk_enabled"), "after.chk_enabled", "true", "true");
	}

	// 4. Deadlock safety: holding the window lock on another thread causes EnrichUiSnapshotFromClient
	//    to time out cleanly (~50 ms) and leave enabled/focused as JSON null.
	CHECK(w->Lock(), "failed to lock window for timeout test");
	std::vector<aurora::UiWindow> blocked = aurora::ui_snapshot();
	int64_t elapsedMs = -1;
	std::thread reader([&]() {
		auto t0 = std::chrono::steady_clock::now();
		aurora::EnrichUiSnapshotFromClient(blocked);
		auto t1 = std::chrono::steady_clock::now();
		elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
	});
	snooze(90000);	// hold lock past the 50 ms timeout
	w->Unlock();
	reader.join();

	printf("blocked enrichment returned in %lld ms\n", (long long)elapsedMs);
	CHECK(elapsedMs >= 35 && elapsedMs < 300, "timeout enrichment took %lld ms (expected ~50 ms)", (long long)elapsedMs);
	if (!blocked.empty()) {
		CheckJsonState(FindNode(blocked[0], "btn_enabled"), "blocked.btn_enabled", "null", "null");
		CheckJsonState(FindNode(blocked[0], "chk_enabled"), "blocked.chk_enabled", "null", "null");
		CheckJsonState(FindNode(blocked[0], "label"), "blocked.label", "null", "null");
	}

	int unhr = 0;
	int unh = aurora::unhandled_opcodes(&unhr);
	CHECK(unh == 0, "unhandled opcodes %d (with reply %d)", unh, unhr);

	printf("%d checks, %d failed\n", checks, fails);
	w->Lock();
	w->Quit();
	return fails ? 1 : 0;
}
