// Verifies Milestone 5C: app_server pooled damage tracking, partial vs full-frame fallback,
// pixel-identical last_frame() updates, and warm partial-present vs full-present latency.
#include <Application.h>
#include <View.h>
#include <Window.h>

#include <algorithm>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

#include "server.h"

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t PackRGB(rgb_color c)
{
	return 0xFF000000u | ((uint32_t)c.red << 16) | ((uint32_t)c.green << 8) | (uint32_t)c.blue;
}

struct CanvasView : BView {
	rgb_color bg{230, 232, 236, 255};
	rgb_color patchColor{40, 120, 210, 255};
	BRect patchRect{100, 120, 139, 149};

	CanvasView(BRect frame)
		: BView(frame, "canvas", B_FOLLOW_ALL, B_WILL_DRAW)
	{
		SetViewColor(bg);
	}

	void Draw(BRect updateRect) override
	{
		if (updateRect.Intersects(patchRect)) {
			SetHighColor(patchColor);
			FillRect(patchRect);
		}
	}
};

struct TileView : BView {
	rgb_color fill{80, 160, 90, 255};

	TileView(BRect frame, const char* name)
		: BView(frame, name, B_FOLLOW_NONE, B_WILL_DRAW)
	{
		SetViewColor(B_TRANSPARENT_COLOR);
	}

	void Draw(BRect) override
	{
		SetHighColor(fill);
		FillRect(Bounds());
	}
};

struct DamageWin : BWindow {
	BView* container = nullptr;
	CanvasView* canvas = nullptr;
	std::vector<TileView*> tiles;

	DamageWin()
		: BWindow(BRect(0, 0, 1279, 799), "Present Damage Test", B_TITLED_WINDOW, 0)
	{
		// Container does NOT set B_WILL_DRAW so disjoint child tile invalidations stay disjoint.
		container = new BView(Bounds(), "container", B_FOLLOW_ALL, 0);
		container->SetViewColor(230, 232, 236);
		AddChild(container);

		canvas = new CanvasView(BRect(0, 0, 1279, 599));
		container->AddChild(canvas);

		// 36 disjoint 12x12 tiles in y=[620..680] to trigger the >32-rect full-frame fallback.
		for (int i = 0; i < 36; ++i) {
			int col = i % 18;
			int row = i / 18;
			float x = 20.0f + col * 24.0f;
			float y = 620.0f + row * 28.0f;
			char name[32];
			snprintf(name, sizeof(name), "tile_%d", i);
			TileView* tv = new TileView(BRect(x, y, x + 11.0f, y + 11.0f), name);
			container->AddChild(tv);
			tiles.push_back(tv);
		}
	}
};

static bool WaitPresent(uint64_t afterPresents, aurora::PresentStats* st, aurora::Frame* frame)
{
	for (int i = 0; i < 400; ++i) {
		aurora::PresentStats s;
		if (aurora::last_present_stats(0, &s) && s.presents > afterPresents) {
			if (st) *st = s;
			if (frame) aurora::last_frame(0, frame);
			return true;
		}
		snooze(5000);
	}
	return false;
}

static bool InAnyRect(int x, int y, const std::vector<int>& rects)
{
	for (size_t i = 0; i + 3 < rects.size(); i += 4) {
		int rx = rects[i], ry = rects[i + 1], rw = rects[i + 2], rh = rects[i + 3];
		if (x >= rx && x < rx + rw && y >= ry && y < ry + rh) return true;
	}
	return false;
}

static int DiffPixelsOutside(const aurora::Frame& a, const aurora::Frame& b, const std::vector<int>& rects)
{
	if (a.width != b.width || a.height != b.height) return -1;
	int diffs = 0;
	for (int y = 0; y < a.height; ++y) {
		for (int x = 0; x < a.width; ++x) {
			if (InAnyRect(x, y, rects)) continue;
			if (a.argb[(size_t)y * a.width + x] != b.argb[(size_t)y * b.width + x]) diffs++;
		}
	}
	return diffs;
}

int main()
{
	setenv("AURORA_APPSERVER_PRESENT", "0", 1);
	BApplication app("application/x-vnd.aurora-test-present-damage");
	DamageWin* w = new DamageWin;
	w->Show();

	const double scale = aurora::output_scale();
	auto P = [&](double v) { return (int)lround(v * scale); };

	// 1. Initial show must be a full-frame present.
	aurora::PresentStats st;
	aurora::Frame f0;
	CHECK(WaitPresent(0, &st, &f0), "no initial present");
	CHECK(st.last_was_full, "initial show should be full-frame");
	CHECK(st.full_presents >= 1, "expected full_presents >= 1");
	CHECK(st.last_rects.empty(), "full-frame present should report empty last_rects");
	CHECK(f0.width == (int)ceil(1280 * scale) && f0.height == (int)ceil(800 * scale),
		"unexpected initial frame size %dx%d", f0.width, f0.height);

	// 2. Partial invalidation: tight damage rect, updated pixels inside, untouched outside.
	uint64_t prev = st.presents;
	const rgb_color kRed{220, 40, 40, 255};
	CHECK(w->Lock(), "lock for partial invalidation");
	w->canvas->patchColor = kRed;
	w->canvas->Invalidate(w->canvas->patchRect);
	w->Unlock();

	aurora::Frame f1;
	CHECK(WaitPresent(prev, &st, &f1), "no partial present");
	CHECK(!st.last_was_full, "small invalidation should use partial damage path");
	CHECK(st.last_rects.size() == 4, "expected 1 damage rect (4 ints), got %zu ints", st.last_rects.size());
	if (st.last_rects.size() == 4) {
		const int rx = st.last_rects[0], ry = st.last_rects[1];
		const int rw = st.last_rects[2], rh = st.last_rects[3];
		const int64_t dmgArea = (int64_t)rw * rh;
		const int64_t fullArea = (int64_t)f1.width * f1.height;
		printf("partial damage rect: {%d, %d, %d, %d} (%.2f%% of frame)\n",
			rx, ry, rw, rh, 100.0 * (double)dmgArea / (double)fullArea);
		CHECK(rx <= P(100) && ry <= P(120) && rx + rw >= P(140) && ry + rh >= P(150),
			"damage rect {%d,%d,%d,%d} does not cover patch", rx, ry, rw, rh);
		CHECK(dmgArea * 20 < fullArea, "damage area too large (%lld / %lld)",
			(long long)dmgArea, (long long)fullArea);
	}
	CHECK(f1.argb[(size_t)P(135) * f1.width + P(120)] == PackRGB(kRed),
		"partial update pixel mismatch: got %08x want %08x",
		f1.argb[(size_t)P(135) * f1.width + P(120)], PackRGB(kRed));
	CHECK(DiffPixelsOutside(f0, f1, st.last_rects) == 0,
		"pixels outside partial damage rect changed");

	// 3. Direct draw outside update: AS_VIEW_INVERT_RECT produces tight damage rect.
	prev = st.presents;
	const BRect invRect(300, 200, 319, 229);
	const uint32_t beforeInv = f1.argb[(size_t)P(215) * f1.width + P(310)];
	const uint32_t wantInv = 0xFF000000u | (~beforeInv & 0x00FFFFFFu);
	CHECK(w->Lock(), "lock for InvertRect");
	w->canvas->InvertRect(invRect);
	w->Flush();
	w->Unlock();

	aurora::Frame f2;
	CHECK(WaitPresent(prev, &st, &f2), "no present after InvertRect");
	CHECK(!st.last_was_full, "InvertRect outside update should use partial damage path");
	CHECK(st.last_rects.size() == 4, "InvertRect expected 1 damage rect, got %zu ints", st.last_rects.size());
	if (st.last_rects.size() == 4) {
		const int rx = st.last_rects[0], ry = st.last_rects[1];
		const int rw = st.last_rects[2], rh = st.last_rects[3];
		CHECK(rx <= P(300) && ry <= P(200) && rx + rw >= P(320) && ry + rh >= P(230),
			"InvertRect damage {%d,%d,%d,%d} missed rect", rx, ry, rw, rh);
		CHECK((int64_t)rw * rh * 20 < (int64_t)f2.width * f2.height,
			"InvertRect dirtied too much area (%dx%d)", rw, rh);
	}
	CHECK(f2.argb[(size_t)P(215) * f2.width + P(310)] == wantInv,
		"inverted pixel mismatch: got %08x want %08x",
		f2.argb[(size_t)P(215) * f2.width + P(310)], wantInv);
	CHECK(DiffPixelsOutside(f1, f2, st.last_rects) == 0,
		"pixels outside InvertRect damage changed");

	// 4. AS_VIEW_COPY_BITS outside update produces tight destination damage rect.
	prev = st.presents;
	const BRect dstRect(500, 400, 539, 429);
	CHECK(w->Lock(), "lock for CopyBits");
	w->canvas->CopyBits(w->canvas->patchRect, dstRect);
	w->Flush();
	w->Unlock();

	aurora::Frame f3;
	CHECK(WaitPresent(prev, &st, &f3), "no present after CopyBits");
	CHECK(!st.last_was_full, "CopyBits outside update should use partial damage path");
	CHECK(st.last_rects.size() == 4, "CopyBits expected 1 damage rect, got %zu ints", st.last_rects.size());
	CHECK(f3.argb[(size_t)P(415) * f3.width + P(520)] == PackRGB(kRed),
		"CopyBits destination pixel mismatch: got %08x want %08x",
		f3.argb[(size_t)P(415) * f3.width + P(520)], PackRGB(kRed));
	CHECK(DiffPixelsOutside(f2, f3, st.last_rects) == 0,
		"pixels outside CopyBits damage changed");

	// 5. >32 disjoint dirty rects falls back cleanly to full-frame present.
	prev = st.presents;
	const rgb_color kTileNew{190, 90, 220, 255};
	CHECK(w->Lock(), "lock for >32 disjoint rects");
	w->DisableUpdates();
	for (TileView* tv : w->tiles) {
		tv->fill = kTileNew;
		tv->Invalidate();
	}
	w->EnableUpdates();
	w->Unlock();

	aurora::Frame f4;
	CHECK(WaitPresent(prev, &st, &f4), "no present after 36 disjoint invalidations");
	CHECK(st.last_was_full, "36 disjoint dirty rects (>32) must fall back to full-frame present");
	CHECK(st.last_rects.empty(), "full-frame fallback should have empty last_rects");
	CHECK(f4.argb[(size_t)P(626) * f4.width + P(26)] == PackRGB(kTileNew),
		"first tile did not update on full-frame fallback");
	CHECK(f4.argb[(size_t)P(654) * f4.width + P(20 + 17 * 24 + 6)] == PackRGB(kTileNew),
		"last tile did not update on full-frame fallback");

	// 6. Window resize forces full-frame present.
	prev = st.presents;
	CHECK(w->Lock(), "lock for resize");
	w->ResizeTo(639, 479);
	w->Unlock();

	aurora::Frame f5;
	bool resized = false;
	for (int i = 0; i < 400; ++i) {
		if (aurora::last_present_stats(0, &st) && st.presents > prev && aurora::last_frame(0, &f5)
			&& f5.width == (int)ceil(640 * scale) && f5.height == (int)ceil(480 * scale)) {
			resized = true;
			break;
		}
		snooze(5000);
	}
	CHECK(resized, "window did not present resized 640x480 frame");
	CHECK(st.last_was_full, "resize must force a full-frame present");

	// 7. Benchmark warm partial-present vs full-frame present on a 1280x800 window.
	prev = st.presents;
	CHECK(w->Lock(), "lock for restore 1280x800");
	w->ResizeTo(1279, 799);
	w->Unlock();
	for (int i = 0; i < 400; ++i) {
		if (aurora::last_present_stats(0, &st) && st.presents > prev && aurora::last_frame(0, &f5)
			&& f5.width == (int)ceil(1280 * scale) && f5.height == (int)ceil(800 * scale))
			break;
		snooze(5000);
	}

	// Warmup 5 partial frames.
	for (int i = 0; i < 5; ++i) {
		prev = st.presents;
		CHECK(w->Lock(), "lock warmup");
		w->canvas->patchColor = rgb_color{(uint8)(30 + i * 20), 100, 150, 255};
		w->canvas->Invalidate(w->canvas->patchRect);
		w->Unlock();
		CHECK(WaitPresent(prev, &st, nullptr), "warmup present %d failed", i);
	}

	// Interleave 15 rounds of partial (40x30) vs full-frame (>32 tiles -> full copy) on 1280x800.
	constexpr int kRounds = 15;
	std::vector<double> partialUs;
	std::vector<double> fullUs;
	partialUs.reserve(kRounds);
	fullUs.reserve(kRounds);

	for (int i = 0; i < kRounds; ++i) {
		// Partial present
		const rgb_color pc{(uint8)(40 + i * 11), (uint8)(180 - i * 7), 60, 255};
		prev = st.presents;
		CHECK(w->Lock(), "lock bench partial");
		w->canvas->patchColor = pc;
		w->canvas->Invalidate(w->canvas->patchRect);
		w->Unlock();
		aurora::Frame bf;
		CHECK(WaitPresent(prev, &st, &bf), "bench partial %d failed", i);
		CHECK(!st.last_was_full, "bench partial %d unexpectedly full", i);
		CHECK(bf.argb[(size_t)P(135) * bf.width + P(120)] == PackRGB(pc), "bench partial %d pixel stale", i);
		partialUs.push_back((double)st.last_present_ns / 1000.0);

		// Full present (36 tiles triggers full copy of 1280x800 buffer)
		const rgb_color fc{(uint8)(200 - i * 8), (uint8)(60 + i * 9), 190, 255};
		prev = st.presents;
		CHECK(w->Lock(), "lock bench full");
		w->DisableUpdates();
		for (TileView* tv : w->tiles) {
			tv->fill = fc;
			tv->Invalidate();
		}
		w->EnableUpdates();
		w->Unlock();
		CHECK(WaitPresent(prev, &st, &bf), "bench full %d failed", i);
		CHECK(st.last_was_full, "bench full %d unexpectedly partial", i);
		CHECK(bf.argb[(size_t)P(626) * bf.width + P(26)] == PackRGB(fc), "bench full %d pixel stale", i);
		fullUs.push_back((double)st.last_present_ns / 1000.0);
	}

	std::sort(partialUs.begin(), partialUs.end());
	std::sort(fullUs.begin(), fullUs.end());
	printf("PresentWindow 1280x800 (n=%d interleaved): partial median %.2f us (range %.2f..%.2f us), full median %.2f us (range %.2f..%.2f us)\n",
		kRounds, partialUs[kRounds / 2], partialUs.front(), partialUs.back(),
		fullUs[kRounds / 2], fullUs.front(), fullUs.back());

	int unhr = 0;
	int unh = aurora::unhandled_opcodes(&unhr);
	CHECK(unh == 0, "unhandled opcodes %d (with reply %d)", unh, unhr);

	printf("%d checks, %d failed\n", checks, fails);
	w->Lock();
	w->Quit();
	return fails ? 1 : 0;
}
