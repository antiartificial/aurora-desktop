#include "canvas.h"

#include <math.h>
#include <string.h>
#include <algorithm>

namespace aurora {

void Canvas::Init(int lw, int lh, double scale)
{
	fScale = scale;
	fW = (int)ceil(lw * scale);
	fH = (int)ceil(lh * scale);
	fPx.assign((size_t)fW * fH, 0xFFFFFFFFu);
	fClip = DRect{0, 0, fW, fH};
}

void Canvas::Resize(int lw, int lh, double scale)
{
	const int ow = fW, oh = fH;
	const int nw = (int)ceil(lw * scale), nh = (int)ceil(lh * scale);
	if (nw == ow && nh == oh && scale == fScale) return;

	std::vector<uint32_t> old;
	old.swap(fPx);
	fScale = scale;
	fW = nw;
	fH = nh;
	fClip = DRect{0, 0, fW, fH};

	// Every pixel is written ONCE. The obvious version -- fill the whole buffer white, then
	// copy the overlap over it -- writes most of the window twice, and a resize is not a rare
	// event: the grab sends a configure per pointer motion, so this runs several times per
	// frame during a drag. At 1856x1160 (1280x800 at scale 1.45, 8.2 MB) the double write cost
	// 9.5 ms against 2.7 ms for the old white fill, which is a stuttering drag in exchange for
	// a fixed flash. Not a trade worth making.
	//
	// So: a value-initialised vector, which a large allocation gets from the allocator as fresh
	// zero pages rather than as a write; then the overlap by row; then white in the L the
	// window grew by, and nowhere else.
	fPx.resize((size_t)fW * fH);

	// Pointer arithmetic, not operator[]: the end of the last row is one past the end of the
	// vector, and a checked operator[] aborts on that index even though the pointer is legal.
	uint32_t* const dst = fPx.data();
	const uint32_t* const src = old.data();
	const int cw = ow < nw ? ow : nw, chh = oh < nh ? oh : nh;
	for (int y = 0; y < chh; y++)
		memcpy(dst + (size_t)y * fW, src + (size_t)y * ow, (size_t)cw * sizeof(uint32_t));

	// The strip to the right of the kept area, on the rows that were kept.
	if (cw < fW)
		for (int y = 0; y < chh; y++)
			std::fill(dst + (size_t)y * fW + cw, dst + (size_t)(y + 1) * fW, 0xFFFFFFFFu);
	// And the rows below it, whole.
	if (chh < fH)
		std::fill(dst + (size_t)chh * fW, dst + (size_t)fH * fW, 0xFFFFFFFFu);
}

void Canvas::Clear(Color c)
{
	// The colour's OWN alpha, not a forced 0xFF. Clearing to {0,0,0,0} has to mean transparent:
	// the icon cache does exactly that before rasterising a glyph, and with alpha forced opaque
	// every pixel the glyph does not cover came out as black rather than as nothing. That is the
	// dark corner on every folder, page and badge.
	uint32_t v = ((uint32_t)c.a << 24) | (c.r << 16) | (c.g << 8) | c.b;
	std::fill(fPx.begin(), fPx.end(), v);
}

void Canvas::ClearRect(FRect r, Color c)
{
	DRect d = Intersect(ToDevice(r), fClip);
	uint32_t v = ((uint32_t)c.a << 24) | (c.r << 16) | (c.g << 8) | c.b;
	for (int y = d.y0; y < d.y1; y++)
		for (int x = d.x0; x < d.x1; x++) fPx[(size_t)y * fW + x] = v;
}

DRect Canvas::Intersect(DRect a, DRect b)
{
	DRect r{std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1)};
	if (r.x1 < r.x0) r.x1 = r.x0;
	if (r.y1 < r.y0) r.y1 = r.y0;
	return r;
}

DRect Canvas::ToDevice(FRect r) const
{
	// BeOS rect is inclusive of right/bottom: the covered span is [l, r+1) layout units.
	return DRect{(int)lround(r.l * fScale), (int)lround(r.t * fScale),
		(int)lround((r.r + 1) * fScale), (int)lround((r.b + 1) * fScale)};
}

void Canvas::Blend(int x, int y, Color c, int cov)
{
	if (x < fClip.x0 || y < fClip.y0 || x >= fClip.x1 || y >= fClip.y1 || cov <= 0) return;
	int a = (cov * c.a + 127) / 255;
	uint32_t& d = fPx[(size_t)y * fW + x];
	if (fAlphaMode) {
		const int da = (d >> 24) & 255;
		const int inv = 255 - a;
		const int oa = a + (da * inv + 127) / 255;
		const int sr = (c.r * a + 127) / 255;
		const int sg = (c.g * a + 127) / 255;
		const int sb = (c.b * a + 127) / 255;
		const int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
		const int r = sr + (dr * inv + 127) / 255;
		const int g = sg + (dg * inv + 127) / 255;
		const int b = sb + (db * inv + 127) / 255;
		d = (oa << 24) | (r << 16) | (g << 8) | b;
		return;
	}
	if (a >= 255) { d = 0xFF000000u | (c.r << 16) | (c.g << 8) | c.b; return; }
	int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
	dr += ((c.r - dr) * a + 127) / 255;
	dg += ((c.g - dg) * a + 127) / 255;
	db += ((c.b - db) * a + 127) / 255;
	d = 0xFF000000u | (dr << 16) | (dg << 8) | db;
}

void Canvas::FillRect(FRect r, Color c)
{
	DRect d = Intersect(ToDevice(r), fClip);
	uint32_t v = 0xFF000000u | (c.r << 16) | (c.g << 8) | c.b;
	if (c.a == 255) {
		for (int y = d.y0; y < d.y1; y++)
			for (int x = d.x0; x < d.x1; x++) fPx[(size_t)y * fW + x] = v;
	} else {
		for (int y = d.y0; y < d.y1; y++)
			for (int x = d.x0; x < d.x1; x++) Blend(x, y, c, 255);
	}
}

void Canvas::InvertRect(FRect r)
{
	DRect d = Intersect(ToDevice(r), fClip);
	for (int y = d.y0; y < d.y1; y++)
		for (int x = d.x0; x < d.x1; x++) { uint32_t& p = fPx[(size_t)y * fW + x]; p = 0xFF000000u | (~p & 0x00FFFFFFu); }
}

void Canvas::DrawImage(const uint32_t* argb, int sw, int sh, FRect src, FRect dst)
{
	DRect d = ToDevice(dst), v = Intersect(d, fClip);
	int dw = d.x1 - d.x0, dh = d.y1 - d.y0;
	if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
	float sx0 = src.l, sy0 = src.t, sW = src.r - src.l + 1, sH = src.b - src.t + 1;
	for (int y = v.y0; y < v.y1; y++) {
		int iy = (int)floorf(sy0 + (y - d.y0 + 0.5f) * sH / dh);
		if (iy < 0 || iy >= sh) continue;
		for (int x = v.x0; x < v.x1; x++) {
			int ix = (int)floorf(sx0 + (x - d.x0 + 0.5f) * sW / dw);
			if (ix < 0 || ix >= sw) continue;
			uint32_t p = argb[(size_t)iy * sw + ix];
			Blend(x, y, Color{(uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p, (uint8_t)(p >> 24)}, 255);
		}
	}
}

void Canvas::StrokeRect(FRect r, Color c, float pen)
{
	StrokeLine(r.l, r.t, r.r, r.t, c, pen);
	StrokeLine(r.l, r.b, r.r, r.b, c, pen);
	StrokeLine(r.l, r.t, r.l, r.b, c, pen);
	StrokeLine(r.r, r.t, r.r, r.b, c, pen);
}

// Even-odd fill of one or more closed loops with 4x4 supersampling, in device space. Several loops are what a stroked
// ellipse or round rect is: an outer and an inner outline, with the hole between them left unfilled by even-odd.
void Canvas::FillDevicePolys(const std::vector<std::vector<float> >& loops, const Paint& paint)
{
	float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f;
	for (size_t l = 0; l < loops.size(); l++)
		for (size_t i = 0; i + 1 < loops[l].size(); i += 2) {
			minx = std::min(minx, loops[l][i]); maxx = std::max(maxx, loops[l][i]);
			miny = std::min(miny, loops[l][i + 1]); maxy = std::max(maxy, loops[l][i + 1]);
		}
	if (minx > maxx) return;
	int x0 = std::max((int)floorf(minx), fClip.x0), x1 = std::min((int)ceilf(maxx), fClip.x1);
	int y0 = std::max((int)floorf(miny), fClip.y0), y1 = std::min((int)ceilf(maxy), fClip.y1);
	if (x1 <= x0 || y1 <= y0) return;
	const int S = 4;
	std::vector<uint8_t> cov((size_t)(x1 - x0), 0);
	std::vector<float> xs;
	for (int y = y0; y < y1; y++) {
		std::fill(cov.begin(), cov.end(), 0);
		for (int sy = 0; sy < S; sy++) {
			float py = y + (sy + 0.5f) / S;
			xs.clear();
			for (size_t l = 0; l < loops.size(); l++) {
				const std::vector<float>& xy = loops[l];
				int n = (int)xy.size() / 2;
				if (n < 3) continue;
				for (int i = 0; i < n; i++) {
					float ax = xy[2 * i], ay = xy[2 * i + 1];
					float bx = xy[2 * ((i + 1) % n)], by = xy[2 * ((i + 1) % n) + 1];
					if ((ay <= py && by > py) || (by <= py && ay > py))
						xs.push_back(ax + (py - ay) * (bx - ax) / (by - ay));
				}
			}
			std::sort(xs.begin(), xs.end());
			for (size_t k = 0; k + 1 < xs.size(); k += 2) {
				float a = xs[k], b = xs[k + 1];
				int xa = std::max((int)floorf(a), x0), xb = std::min((int)ceilf(b), x1);
				for (int x = xa; x < xb; x++) {
					float l = std::max(a, (float)x), r = std::min(b, (float)x + 1);
					if (r > l) cov[x - x0] = (uint8_t)std::min(255, cov[x - x0] + (int)((r - l) * 255.0f / S + 0.5f));
				}
			}
		}
		for (int x = x0; x < x1; x++) if (cov[x - x0]) Blend(x, y, PaintAt(paint, x, y), cov[x - x0]);
	}
}

void Canvas::FillDevicePoly(const std::vector<float>& xy, const Paint& paint)
{
	FillDevicePolys(std::vector<std::vector<float> >(1, xy), paint);
}

void Canvas::FillPolygon(const float* xy, int n, Color c)
{
	std::vector<float> d(2 * n);
	for (int i = 0; i < 2 * n; i++) d[i] = xy[i] * (float)fScale;
	FillDevicePoly(d, Paint(c));
}

void Canvas::FillPolygons(const float* xy, const int* loop_points, int loops, Color c)
{
	std::vector<std::vector<float> > d;
	d.reserve((size_t)std::max(loops, 0));
	int at = 0;
	for (int l = 0; l < loops; l++) {
		const int n = loop_points[l];
		if (n < 0) return;
		std::vector<float> one((size_t)(2 * n));
		for (int i = 0; i < 2 * n; i++) one[(size_t)i] = xy[2 * at + i] * (float)fScale;
		at += n;
		d.push_back(one);
	}
	FillDevicePolys(d, Paint(c));
}

void Canvas::StrokeLine(float x0, float y0, float x1, float y1, Color c, float pen)
{
	// BeOS: the pen is centred on pixel centres, so (x,y) means the middle of pixel (x,y).
	float ax = (x0 + 0.5f) * fScale, ay = (y0 + 0.5f) * fScale, bx = (x1 + 0.5f) * fScale, by = (y1 + 0.5f) * fScale;
	float w = std::max(pen, 0.0f) * (float)fScale * 0.5f;
	float dx = bx - ax, dy = by - ay, len = sqrtf(dx * dx + dy * dy);
	if (len < 1e-6f) {	// a point: a pen-sized square
		std::vector<float> p = {ax - w, ay - w, ax + w, ay - w, ax + w, ay + w, ax - w, ay + w};
		FillDevicePoly(p, Paint(c)); return;
	}
	float nx = -dy / len * w, ny = dx / len * w, ex = dx / len * w, ey = dy / len * w;
	// butt caps extended by half a pen so axis-aligned 1px lines cover exactly their end pixels
	std::vector<float> p = {ax - nx - ex, ay - ny - ey, bx - nx + ex, by - ny + ey,
		bx + nx + ex, by + ny + ey, ax + nx - ex, ay + ny - ey};
	FillDevicePoly(p, Paint(c));
}

static void RoundRectPath(std::vector<float>& p, FRect r, float rx, float ry, double s)
{
	float l = r.l * s, t = r.t * s, rr = (r.r + 1) * s, bb = (r.b + 1) * s;
	rx = std::min(rx * (float)s, (rr - l) / 2); ry = std::min(ry * (float)s, (bb - t) / 2);
	const int N = 16;
	// clockwise from the top-right corner, matching the angle sweep below: top-right, bottom-right, bottom-left, top-left
	float cx[4] = {rr - rx, rr - rx, l + rx, l + rx}, cy[4] = {t + ry, bb - ry, bb - ry, t + ry};
	for (int q = 0; q < 4; q++)
		for (int i = 0; i <= N; i++) {
			float a = (float)M_PI * 0.5f * (q + (float)i / N) - (float)M_PI * 0.5f;
			p.push_back(cx[q] + cosf(a) * rx); p.push_back(cy[q] + sinf(a) * ry);
		}
}

void Canvas::CopyBits(FRect src, FRect dst)
{
	DRect s = ToDevice(src), d = ToDevice(dst);
	// BColumnListView copies a 1,000,000 px wide strip: keep to the part of the source inside the canvas (and the matching part of dst).
	if (s.x0 < 0) { d.x0 -= s.x0; s.x0 = 0; }
	if (s.y0 < 0) { d.y0 -= s.y0; s.y0 = 0; }
	s.x1 = std::min(s.x1, fW); s.y1 = std::min(s.y1, fH);
	int w = std::min(s.x1 - s.x0, d.x1 - d.x0), h = std::min(s.y1 - s.y0, d.y1 - d.y0);
	if (w <= 0 || h <= 0) return;
	std::vector<uint32_t> tmp((size_t)w * h);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			int sx = s.x0 + x, sy = s.y0 + y;
			tmp[(size_t)y * w + x] = (sx >= 0 && sy >= 0 && sx < fW && sy < fH) ? fPx[(size_t)sy * fW + sx] : 0;
		}
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			int dx = d.x0 + x, dy = d.y0 + y;
			if (dx >= fClip.x0 && dx < fClip.x1 && dy >= fClip.y0 && dy < fClip.y1) fPx[(size_t)dy * fW + dx] = tmp[(size_t)y * w + x];
		}
}

void Canvas::FillRoundRect(FRect r, float rx, float ry, Color c) { FillRoundRect(r, rx, ry, Paint(c)); }
void Canvas::FillRoundRect(FRect r, float rx, float ry, const Paint& pt)
{
	std::vector<float> p; RoundRectPath(p, r, rx, ry, fScale); FillDevicePoly(p, pt);
}

Color Canvas::PaintAt(const Paint& p, int x, int y) const
{
	if (!p.gradient || p.stops.empty()) return p.solid;
	// project the pixel centre (layout units) on the gradient axis
	float px = (x + 0.5f) / (float)fScale, py = (y + 0.5f) / (float)fScale;
	float dx = p.x1 - p.x0, dy = p.y1 - p.y0, len2 = dx * dx + dy * dy;
	float t = len2 > 0 ? ((px - p.x0) * dx + (py - p.y0) * dy) / len2 : 0;
	if (t <= p.stops.front().offset) return p.stops.front().c;
	if (t >= p.stops.back().offset) return p.stops.back().c;
	for (size_t i = 1; i < p.stops.size(); i++) {
		if (t <= p.stops[i].offset) {
			const Stop& a = p.stops[i - 1]; const Stop& b = p.stops[i];
			float u = b.offset > a.offset ? (t - a.offset) / (b.offset - a.offset) : 0;
			return Color{(uint8_t)(a.c.r + (b.c.r - a.c.r) * u + 0.5f), (uint8_t)(a.c.g + (b.c.g - a.c.g) * u + 0.5f),
				(uint8_t)(a.c.b + (b.c.b - a.c.b) * u + 0.5f), (uint8_t)(a.c.a + (b.c.a - a.c.a) * u + 0.5f)};
		}
	}
	return p.stops.back().c;
}

void Canvas::FillRect(FRect r, const Paint& p)
{
	DRect d = Intersect(ToDevice(r), fClip);
	for (int y = d.y0; y < d.y1; y++)
		for (int x = d.x0; x < d.x1; x++) Blend(x, y, PaintAt(p, x, y), 255);
}

// An ellipse as a closed polyline in device space. (cx,cy) and radii are in layout units; grow widens both radii
// (a stroke's half pen), so one function makes the outer and the inner outline of a ring.
static void EllipsePath(std::vector<float>& p, float cx, float cy, float rx, float ry, double s, float grow)
{
	rx = std::max(rx + grow, 0.0f); ry = std::max(ry + grow, 0.0f);
	int n = std::max(48, (int)(std::max(rx, ry) * s * 1.5));
	for (int i = 0; i < n; i++) {
		float a = 2 * (float)M_PI * i / n;
		p.push_back((cx + cosf(a) * rx) * (float)s); p.push_back((cy + sinf(a) * ry) * (float)s);
	}
}

void Canvas::FillEllipse(FRect r, Color c) { FillEllipse(r, Paint(c)); }
void Canvas::FillEllipse(FRect r, const Paint& pt)
{
	std::vector<float> p;
	EllipsePath(p, (r.l + r.r + 1) * 0.5f, (r.t + r.b + 1) * 0.5f, (r.r - r.l + 1) * 0.5f, (r.b - r.t + 1) * 0.5f, fScale, 0);
	FillDevicePoly(p, pt);
}

// BeOS strokes a shape with the pen centred on its outline, and an outline of BRect(l,t,r,b) runs through pixel
// centres, so the path is the ellipse inscribed in [l+.5, r+.5] and the ring is half a pen either side of it.
void Canvas::StrokeEllipse(FRect r, Color c, float pen)
{
	std::vector<std::vector<float> > loops(2);
	float cx = (r.l + r.r + 1) * 0.5f, cy = (r.t + r.b + 1) * 0.5f, rx = (r.r - r.l) * 0.5f, ry = (r.b - r.t) * 0.5f, h = pen * 0.5f;
	EllipsePath(loops[0], cx, cy, rx, ry, fScale, h);
	EllipsePath(loops[1], cx, cy, rx, ry, fScale, -h);
	FillDevicePolys(loops, Paint(c));
}

void Canvas::StrokeRoundRect(FRect r, float rx, float ry, Color c, float pen)
{
	std::vector<std::vector<float> > loops(2);
	float h = pen * 0.5f;
	// RoundRectPath takes an inclusive rect (outline at [l, r+1]); the pen path is [l+.5, r+.5], so shift by .5 and by h.
	FRect o{r.l + .5f - h, r.t + .5f - h, r.r - .5f + h, r.b - .5f + h}, i{r.l + .5f + h, r.t + .5f + h, r.r - .5f - h, r.b - .5f - h};
	RoundRectPath(loops[0], o, rx + h, ry + h, fScale);
	RoundRectPath(loops[1], i, std::max(rx - h, 0.0f), std::max(ry - h, 0.0f), fScale);
	FillDevicePolys(loops, Paint(c));
}

void Canvas::DrawGlyph(const text::GlyphBitmap& g, float penX, float penY, Color c)
{
	int ox = (int)floorf(penX * fScale), oy = (int)lroundf(penY * fScale);
	for (int y = 0; y < g.height; y++) {
		int dy = oy - g.top + y;
		for (int x = 0; x < g.width; x++) {
			int a = g.alpha[(size_t)y * g.pitch + x];
			if (a) Blend(ox + g.left + x, dy, c, a);
		}
	}
}

}	// namespace aurora
