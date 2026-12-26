/*
 * FreeType + HarfBuzz implementation of aurora::text::Backend. Written fresh.
 * Font discovery: scans AURORA_FONT_DIR (colon separated) or /usr/share/fonts/truetype, registers every
 * face FreeType can open under its (family, style) names. Plain/bold/fixed come from AURORA_FONT_PLAIN,
 * AURORA_FONT_BOLD, AURORA_FONT_FIXED (file paths) or the first of a short preference list that exists.
 */
#include "text_backend.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H
#include <hb.h>
#include <hb-ft.h>
#include <unicode/ubidi.h>
#include <unicode/utypes.h>

#include <dirent.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <algorithm>
#include <strings.h>
#include <mutex>
#include <map>

namespace aurora {
namespace text {
namespace {

// Haiku face bits (Font.h): B_ITALIC_FACE 1, B_BOLD_FACE 0x20, B_REGULAR_FACE 0x40.
const uint16_t kItalic = 0x01, kBold = 0x20, kRegular = 0x40;

struct FaceEntry {
	std::string path, family, style;
	uint16_t haikuFace;
	bool fixedWidth;
	FT_Face ft;		// opened lazily
	hb_font_t* hb;
	int upem;
};

struct Family {
	std::string name;
	std::vector<int> faces;		// indexes into FtBackend::fFaces; the style id is the position here
};

class FtBackend : public Backend {
public:
	FtBackend() : fLib(NULL)
	{
		FT_Init_FreeType(&fLib);
		const char* dirs = getenv("AURORA_FONT_DIR");
		// Follow the standard system and administrator font roots. In particular, locally
		// installed families such as Hack Nerd Font commonly live under /usr/local/share/fonts,
		// outside the old distro-specific truetype directory.
		std::string d = dirs && *dirs ? dirs : "/usr/share/fonts:/usr/local/share/fonts";
		size_t pos = 0;
		while (pos <= d.size()) {
			size_t e = d.find(':', pos);
			if (e == std::string::npos) e = d.size();
			if (e > pos) Scan(d.substr(pos, e - pos), 2);
			pos = e + 1;
		}
			// The Linux adapter exposes only conventional user font directories here, read-only,
			// without mounting the rest of the user's data directory into an app sandbox.
			Scan("/run/aurora/fonts", 3);
		ResolveSystem();
	}

	int FamilyCount() { return (int)fFamilies.size(); }
	bool FamilyName(int f, std::string* n)
	{
		if (f < 0 || f >= (int)fFamilies.size()) return false;
		*n = fFamilies[f].name; return true;
	}
	int StyleCount(int f) { return f >= 0 && f < (int)fFamilies.size() ? (int)fFamilies[f].faces.size() : 0; }
	bool StyleName(int f, int s, std::string* n, uint16_t* face)
	{
		FaceEntry* e = Entry(FontKey{(uint16_t)f, (uint16_t)s});
		if (!e) return false;
		*n = e->style; if (face) *face = e->haikuFace; return true;
	}
	bool Lookup(const char* family, const char* style, FontKey* key, uint16_t* face)
	{
		for (size_t f = 0; f < fFamilies.size(); f++) {
			if (family && *family && fFamilies[f].name != family) continue;
			for (size_t s = 0; s < fFamilies[f].faces.size(); s++) {
				FaceEntry& e = fFaces[fFamilies[f].faces[s]];
				if (style && *style && e.style != style) continue;
				*key = FontKey{(uint16_t)f, (uint16_t)s};
				if (face) *face = e.haikuFace;
				return true;
			}
		}
		return false;
	}
	const char* FilePath(FontKey k) { FaceEntry* e = Entry(k); return e ? e->path.c_str() : ""; }
	bool SystemFont(const char* which, FontKey* key, float* size)
	{
		if (!strcmp(which, "plain")) { *key = fPlain; *size = 12; }
		else if (!strcmp(which, "bold")) { *key = fBold; *size = 12; }
		else if (!strcmp(which, "fixed")) { *key = fFixed; *size = 12; }
		else return false;
		return true;
	}

	bool GetMetrics(FontKey k, float size, Metrics* m)
	{
		std::lock_guard<std::recursive_mutex> g(fLock);
		FaceEntry* e = Open(k);
		if (!e || size <= 0) return false;
		FT_Face f = e->ft;
		float u = size / (float)e->upem;
		m->ascent = f->ascender * u;
		m->descent = -f->descender * u;
		float line = f->height * u;
		m->leading = line - m->ascent - m->descent;
		if (m->leading < 0) m->leading = 0;
		m->underline_pos = -f->underline_position * u;
		m->underline_thickness = f->underline_thickness * u;
		m->units_per_em = (float)e->upem;
		return true;
	}

	bool Shape(FontKey k, float size, const char* utf8, int len, std::vector<Glyph>* out)
	{
		std::lock_guard<std::recursive_mutex> g(fLock);
		FaceEntry* e = Open(k);
		if (!e || size <= 0 || !utf8 || len <= 0) return false;
		out->clear();
		if (!HasRtlOrBidi(utf8, len)) {
			ShapeSegment(e, size, utf8, len, 0, len, HB_DIRECTION_INVALID, false, out);
			return true;
		}

		std::vector<UChar> utf16;
		std::vector<int> u16_to_u8;
		Utf8ToUtf16WithMap(utf8, len, &utf16, &u16_to_u8);
		if (utf16.empty()) {
			ShapeSegment(e, size, utf8, len, 0, len, HB_DIRECTION_INVALID, false, out);
			return true;
		}

		UErrorCode status = U_ZERO_ERROR;
		UBiDi* bidi = ubidi_openSized((int32_t)utf16.size(), 0, &status);
		if (!bidi || U_FAILURE(status)) {
			if (bidi) ubidi_close(bidi);
			ShapeSegment(e, size, utf8, len, 0, len, HB_DIRECTION_INVALID, false, out);
			return true;
		}
		ubidi_setPara(bidi, utf16.data(), (int32_t)utf16.size(), UBIDI_DEFAULT_LTR, NULL, &status);
		int32_t run_count = U_SUCCESS(status) ? ubidi_countRuns(bidi, &status) : 0;
		if (U_FAILURE(status) || run_count <= 0) {
			ubidi_close(bidi);
			ShapeSegment(e, size, utf8, len, 0, len, HB_DIRECTION_INVALID, false, out);
			return true;
		}

		for (int32_t r = 0; r < run_count; ++r) {
			int32_t logical_start = 0, logical_len = 0;
			UBiDiDirection dir = ubidi_getVisualRun(bidi, r, &logical_start, &logical_len);
			if (logical_len <= 0 || logical_start < 0 ||
				(size_t)(logical_start + logical_len) >= u16_to_u8.size()) {
				continue;
			}
			const int utf8_start = u16_to_u8[(size_t)logical_start];
			const int utf8_end = u16_to_u8[(size_t)(logical_start + logical_len)];
			if (utf8_end <= utf8_start) continue;
			const hb_direction_t hb_dir = (dir == UBIDI_RTL) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
			ShapeSegment(e, size, utf8, len, utf8_start, utf8_end - utf8_start, hb_dir, true, out);
		}
		ubidi_close(bidi);
		return true;
	}

	bool Rasterize(FontKey k, float size, float scale, uint32_t glyph, float subx, GlyphBitmap* out)
	{
		std::lock_guard<std::recursive_mutex> g(fLock);
		FaceEntry* e = Open(k);
		if (glyph >> 16) {	// a fallback glyph: the face is in the high half, the glyph index in the low
			size_t fi = (glyph >> 16) - 1;
			e = fi < fFaces.size() ? OpenIdx((int)fi) : NULL;
			glyph &= 0xffff;
		}
		if (!e || size <= 0 || scale <= 0) return false;
		FT_Face f = e->ft;
		// 26.6 pixel size; unhinted so the shape is the same outline at every scale.
		if (FT_Set_Char_Size(f, 0, (FT_F26Dot6)lroundf(size * scale * 64.0f), 72, 72)) return false;
		if (FT_Load_Glyph(f, glyph, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) return false;
		if (f->glyph->format == FT_GLYPH_FORMAT_OUTLINE)
			FT_Outline_Translate(&f->glyph->outline, (FT_Pos)lroundf(subx * 64.0f), 0);
		if (FT_Render_Glyph(f->glyph, FT_RENDER_MODE_NORMAL)) return false;
		FT_Bitmap& b = f->glyph->bitmap;
		out->width = (int)b.width; out->height = (int)b.rows; out->pitch = (int)b.width;
		out->left = f->glyph->bitmap_left; out->top = f->glyph->bitmap_top;
		out->alpha.assign((size_t)out->width * out->height, 0);
		for (int y = 0; y < out->height; y++)
			memcpy(&out->alpha[(size_t)y * out->width], b.buffer + (size_t)y * b.pitch, out->width);
		return true;
	}

private:
	FaceEntry* Entry(FontKey k)
	{
		if (k.family >= fFamilies.size() || k.style >= fFamilies[k.family].faces.size()) return NULL;
		return &fFaces[fFamilies[k.family].faces[k.style]];
	}
	FaceEntry* Open(FontKey k) { return OpenEntry(Entry(k)); }
	FaceEntry* OpenIdx(int i) { return i >= 0 && i < (int)fFaces.size() ? OpenEntry(&fFaces[i]) : NULL; }

	static bool IsRtlCodepoint(uint32_t cp)
	{
		return (cp >= 0x0590 && cp <= 0x05FF) ||   // Hebrew
			(cp >= 0x0600 && cp <= 0x06FF) ||      // Arabic
			(cp >= 0x0700 && cp <= 0x074F) ||      // Syriac
			(cp >= 0x0750 && cp <= 0x077F) ||      // Arabic Supplement
			(cp >= 0x0780 && cp <= 0x07BF) ||      // Thaana
			(cp >= 0x07C0 && cp <= 0x085F) ||      // NKo, Samaritan, Mandaic
			(cp >= 0x0860 && cp <= 0x08FF) ||      // Syriac Supplement, Arabic Extended-A/B
			(cp >= 0xFB1D && cp <= 0xFDFF) ||      // Hebrew/Arabic Presentation Forms-A
			(cp >= 0xFE70 && cp <= 0xFEFF) ||      // Arabic Presentation Forms-B
			(cp >= 0x10800 && cp <= 0x10FFF) ||    // Ancient RTL scripts
			(cp >= 0x1E800 && cp <= 0x1EFFF);      // Adlam, Mende Kikakui, etc.
	}

	static bool IsBidiControl(uint32_t cp)
	{
		return cp == 0x061C || (cp >= 0x200E && cp <= 0x200F) ||
			(cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069);
	}

	static int DecodeUtf8(const char* s, int len, int at, uint32_t* out_cp)
	{
		const unsigned char* p = (const unsigned char*)s + at;
		const int left = len - at;
		if (left <= 0) { *out_cp = 0; return 0; }
		if (p[0] < 0x80) { *out_cp = p[0]; return 1; }
		int n = (p[0] & 0xE0) == 0xC0 ? 2 :
			(p[0] & 0xF0) == 0xE0 ? 3 :
			(p[0] & 0xF8) == 0xF0 ? 4 : 0;
		if (n == 0 || n > left) { *out_cp = 0xFFFD; return 1; }
		uint32_t cp = p[0] & (uint32_t)(0xFF >> (n + 1));
		for (int i = 1; i < n; ++i) {
			if ((p[i] & 0xC0) != 0x80) { *out_cp = 0xFFFD; return 1; }
			cp = (cp << 6) | (p[i] & 0x3F);
		}
		const uint32_t min_cp = n == 2 ? 0x80u : n == 3 ? 0x800u : 0x10000u;
		if (cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
			*out_cp = 0xFFFD;
			return 1;
		}
		*out_cp = cp;
		return n;
	}

	static bool HasRtlOrBidi(const char* utf8, int len)
	{
		for (int i = 0; i < len;) {
			if ((unsigned char)utf8[i] < 0x80) { ++i; continue; }
			uint32_t cp = 0;
			int step = DecodeUtf8(utf8, len, i, &cp);
			if (step <= 0) break;
			if (IsRtlCodepoint(cp) || IsBidiControl(cp)) return true;
			i += step;
		}
		return false;
	}

	static void Utf8ToUtf16WithMap(const char* utf8, int len,
		std::vector<UChar>* utf16, std::vector<int>* u16_to_u8)
	{
		utf16->clear();
		u16_to_u8->clear();
		utf16->reserve((size_t)len);
		u16_to_u8->reserve((size_t)len + 1);
		for (int i = 0; i < len;) {
			uint32_t cp = 0;
			int step = DecodeUtf8(utf8, len, i, &cp);
			if (step <= 0) break;
			if (cp <= 0xFFFFu) {
				utf16->push_back((UChar)cp);
				u16_to_u8->push_back(i);
			} else {
				cp -= 0x10000u;
				utf16->push_back((UChar)(0xD800u + (cp >> 10)));
				u16_to_u8->push_back(i);
				utf16->push_back((UChar)(0xDC00u + (cp & 0x3FFu)));
				u16_to_u8->push_back(i);
			}
			i += step;
		}
		u16_to_u8->push_back(len);
	}

	void ShapeSegment(FaceEntry* primary, float size, const char* utf8, int full_len,
		int seg_start, int seg_len, hb_direction_t dir, bool explicit_dir,
		std::vector<Glyph>* out)
	{
		FaceEntry* active = primary;
		int active_fb = -1;
		// For RTL runs whose script is absent from the primary face, shape the whole run with
		// a single covering fallback face so Arabic cursive joining and ligatures remain intact.
		if (explicit_dir && dir == HB_DIRECTION_RTL) {
			for (int i = seg_start; i < seg_start + seg_len;) {
				uint32_t cp = 0;
				int step = DecodeUtf8(utf8, full_len, i, &cp);
				if (step <= 0) break;
				if (IsRtlCodepoint(cp)) {
					if (FT_Get_Char_Index(primary->ft, cp) == 0) {
						int fb = Fallback(cp, primary->haikuFace, primary);
						if (fb >= 0 && fb + 1 <= 0xffff) {
							FaceEntry* fbe = OpenIdx(fb);
							if (fbe && fbe->hb) {
								active = fbe;
								active_fb = fb;
							}
						}
					}
					break;
				}
				i += step;
			}
		}

		hb_buffer_t* buf = hb_buffer_create();
		hb_buffer_add_utf8(buf, utf8, full_len, seg_start, seg_len);
		if (explicit_dir) hb_buffer_set_direction(buf, dir);
		hb_buffer_guess_segment_properties(buf);
		hb_shape(active->hb, buf, NULL, 0);
		unsigned n;
		hb_glyph_info_t* gi = hb_buffer_get_glyph_infos(buf, &n);
		hb_glyph_position_t* gp = hb_buffer_get_glyph_positions(buf, &n);
		const float u = size / (float)active->upem;	// hb font scale is set to upem, so values are font units
		for (unsigned i = 0; i < n; i++) {
			Glyph gl;
			gl.id = gi[i].codepoint;
			if (active_fb >= 0 && gl.id != 0 && gl.id <= 0xffff)
				gl.id = ((uint32_t)(active_fb + 1) << 16) | gl.id;
			gl.advance = gp[i].x_advance * u;
			gl.x_offset = gp[i].x_offset * u;
			gl.y_offset = gp[i].y_offset * u;
			gl.cluster = gi[i].cluster;
			// .notdef: this face has no glyph for the character. Draw it from the first installed
			// face that does, rather than as the box, which is what made every CJK file name in
			// Atlas read as the same row of squares. The fallback glyph is tagged with its face.
			if (gi[i].codepoint == 0 && (int)gi[i].cluster < full_len) {
				const uint32_t cp = DecodeAt(utf8, full_len, gi[i].cluster);
				int fb = Fallback(cp, primary->haikuFace, active);
				if (fb >= 0 && FallbackGlyph(fb, cp, size, &gl)) {
					gl.cluster = gi[i].cluster;
				}
			}
			out->push_back(gl);
		}
		hb_buffer_destroy(buf);
	}

	static uint32_t DecodeAt(const char* s, int len, unsigned at)
	{
		const unsigned char* p = (const unsigned char*)s + at;
		int left = len - (int)at;
		if (left <= 0) return 0;
		if (p[0] < 0x80) return p[0];
		int n = p[0] >= 0xf0 ? 3 : p[0] >= 0xe0 ? 2 : p[0] >= 0xc0 ? 1 : 0;
		if (n == 0 || n >= left) return 0;
		uint32_t cp = p[0] & (0x3f >> n);
		for (int i = 1; i <= n; i++) cp = (cp << 6) | (p[i] & 0x3f);
		return cp;
	}

	// The face to draw `cp` from when the primary has no glyph for it, or -1. Preferred families
	// first, in an order that gives Chinese its Simplified forms (the Han block is shared by all
	// four CJK faces and each draws the same code point differently), then anything installed
	// that covers it. Cached per code point, including the "nobody has it" answer.
	int Fallback(uint32_t cp, uint16_t haikuFace, FaceEntry* primary)
	{
		if (!cp) return -1;
		auto hit = fFallback.find(cp);
		if (hit != fFallback.end()) return hit->second;
		static const char* prefer[] = { "Noto Sans CJK SC", "Noto Sans CJK JP", "Noto Sans CJK KR",
			"Noto Sans CJK TC", "Noto Sans Symbols", "Noto Sans Symbols 2", "Noto Sans Math", 0 };
		int found = -1;
		auto covers = [&](int i) {
			FaceEntry* c = OpenIdx(i);
			return c && c != primary && c->ft && FT_Get_Char_Index(c->ft, cp) != 0;
		};
		for (int p = 0; prefer[p] && found < 0; p++)
			for (size_t f = 0; f < fFamilies.size() && found < 0; f++)
				if (fFamilies[f].name == prefer[p])
					for (int i : fFamilies[f].faces) if (covers(i)) { found = i; break; }
		for (int pass = 0; pass < 2 && found < 0; pass++)
			for (size_t i = 0; i < fFaces.size() && found < 0; i++)
				if ((pass == 1 || fFaces[i].haikuFace == haikuFace) && covers((int)i)) found = (int)i;
		fFallback[cp] = found;
		return found;
	}
	bool FallbackGlyph(int face, uint32_t cp, float size, Glyph* gl)
	{
		FaceEntry* c = OpenIdx(face);
		if (!c) return false;
		FT_UInt gid = FT_Get_Char_Index(c->ft, cp);
		if (!gid || gid > 0xffff || face + 1 > 0xffff) return false;
		hb_position_t adv = hb_font_get_glyph_h_advance(c->hb, gid);
		gl->id = ((uint32_t)(face + 1) << 16) | gid;
		gl->advance = adv * size / (float)c->upem;
		gl->x_offset = gl->y_offset = 0;
		return true;
	}

	FaceEntry* OpenEntry(FaceEntry* e)
	{
		if (!e) return NULL;
		if (!e->ft) {
			if (FT_New_Face(fLib, e->path.c_str(), 0, &e->ft)) { e->ft = NULL; return NULL; }
			e->upem = e->ft->units_per_EM ? e->ft->units_per_EM : 1000;
			// Shape from the font file itself (OpenType funcs), NOT hb_ft_font_create: that one reads advances
			// through the FT_Face at whatever size Rasterize last set, so a string's width depended on which
			// glyphs had been drawn before it. Here advances are pure font units, so metrics are stable.
			hb_blob_t* blob = hb_blob_create_from_file_or_fail(e->path.c_str());
			hb_face_t* face = blob ? hb_face_create(blob, 0) : hb_face_get_empty();
			if (blob) hb_blob_destroy(blob);
			hb_face_set_upem(face, e->upem);
			e->hb = hb_font_create(face);
			hb_face_destroy(face);
			hb_font_set_scale(e->hb, e->upem, e->upem);
			hb_font_set_ptem(e->hb, 0);
		}
		return e;
	}

	void Scan(const std::string& dir, int depth)
	{
		DIR* d = opendir(dir.c_str());
		if (!d) return;
		std::vector<std::string> files;
		while (dirent* de = readdir(d)) {
			if (de->d_name[0] == '.') continue;
			std::string p = dir + "/" + de->d_name;
			struct stat st;
			if (stat(p.c_str(), &st)) continue;
			if (S_ISDIR(st.st_mode)) { if (depth > 0) Scan(p, depth - 1); continue; }
			size_t n = p.size();
			if (n > 4 && (!strcasecmp(p.c_str() + n - 4, ".ttf") || !strcasecmp(p.c_str() + n - 4, ".otf")))
				files.push_back(p);
		}
		closedir(d);
		std::sort(files.begin(), files.end());
		for (size_t i = 0; i < files.size(); i++) Register(files[i]);
	}

	void Register(const std::string& path)
	{
		FT_Face f;
		if (FT_New_Face(fLib, path.c_str(), 0, &f)) return;
		if (!f->family_name || !FT_IS_SCALABLE(f)) { FT_Done_Face(f); return; }
		FaceEntry e;
		e.path = path; e.family = f->family_name; e.style = f->style_name ? f->style_name : "Regular";
		e.fixedWidth = FT_IS_FIXED_WIDTH(f) != 0;
		e.haikuFace = 0;
		if (f->style_flags & FT_STYLE_FLAG_ITALIC) e.haikuFace |= kItalic;
		if (f->style_flags & FT_STYLE_FLAG_BOLD) e.haikuFace |= kBold;
		if (!(e.haikuFace & (kItalic | kBold))) e.haikuFace = kRegular;
		e.ft = NULL; e.hb = NULL; e.upem = 0;
		FT_Done_Face(f);
		// Skip variable-width cuts ("SemiCondensed Bold"): keep one entry per (family, style) name.
		size_t fam = 0;
		for (; fam < fFamilies.size(); fam++) if (fFamilies[fam].name == e.family) break;
		if (fam == fFamilies.size()) { Family nf; nf.name = e.family; fFamilies.push_back(nf); }
		for (size_t s = 0; s < fFamilies[fam].faces.size(); s++)
			if (fFaces[fFamilies[fam].faces[s]].style == e.style) return;
		fFaces.push_back(e);
		fFamilies[fam].faces.push_back((int)fFaces.size() - 1);
	}

	bool FindFile(const char* path, FontKey* key)
	{
		if (!path || !*path) return false;
		for (size_t f = 0; f < fFamilies.size(); f++)
			for (size_t s = 0; s < fFamilies[f].faces.size(); s++)
				if (fFaces[fFamilies[f].faces[s]].path == path) { *key = FontKey{(uint16_t)f, (uint16_t)s}; return true; }
		return false;
	}

	void ResolveSystem()
	{
		// Resolve by the family/style metadata collected from the font files, not
		// Debian-specific paths. Fonts can live in distro-specific system roots or
		// in the read-only per-user mount exposed to a sandbox.
		static const char* plainFamilies[] = { "Noto Sans", "DejaVu Sans", "Liberation Sans",
			"Cantarell", "Inter", "Arial", 0 };
		static const char* plainStyles[] = { "Regular", "Book", "Normal", "Roman", 0 };
		static const char* fixedFamilies[] = { "Hack Nerd Font Mono", "Hack", "DejaVu Sans Mono",
			"Liberation Mono", "Noto Sans Mono", "JetBrains Mono", "Fira Code",
			"Source Code Pro", "Cascadia Mono", "Ubuntu Mono", 0 };
		static const char* regularStyles[] = { "Regular", "Book", "Normal", "Roman", 0 };
		static const char* boldStyles[] = { "Bold", "Demi Bold", "Semibold", 0 };

		fPlain = FontKey{0, 0};
		if (!FindFile(getenv("AURORA_FONT_PLAIN"), &fPlain) &&
			!FindFamilyStyle(plainFamilies, plainStyles, false, &fPlain) && !fFaces.empty())
			fPlain = FontKey{0, 0};

		fBold = fPlain;
		if (!FindFile(getenv("AURORA_FONT_BOLD"), &fBold) &&
			!FindFamilyStyle(plainFamilies, boldStyles, false, &fBold))
			FindStyleInFamily(fPlain.family, true, &fBold);

		fFixed = fPlain;
		if (!FindFile(getenv("AURORA_FONT_FIXED"), &fFixed) &&
			!FindFamilyStyle(fixedFamilies, regularStyles, true, &fFixed))
			FindAnyFixed(&fFixed);
	}
	bool FindFamilyStyle(const char* const* families, const char* const* styles,
		bool fixedOnly, FontKey* out)
	{
		for (int i = 0; families[i]; i++) {
			for (size_t f = 0; f < fFamilies.size(); f++) {
				if (strcasecmp(fFamilies[f].name.c_str(), families[i]) != 0) continue;
				for (int j = 0; styles[j]; j++) {
					for (size_t s = 0; s < fFamilies[f].faces.size(); s++) {
						FaceEntry& face = fFaces[fFamilies[f].faces[s]];
						if (strcasecmp(face.style.c_str(), styles[j]) == 0 &&
							(!fixedOnly || face.fixedWidth)) {
							*out = FontKey{(uint16_t)f, (uint16_t)s};
							return true;
						}
					}
				}
			}
		}
		return false;
	}
	void FindStyleInFamily(uint16_t family, bool bold, FontKey* out)
	{
		if (family >= fFamilies.size()) return;
		for (size_t s = 0; s < fFamilies[family].faces.size(); s++) {
			FaceEntry& face = fFaces[fFamilies[family].faces[s]];
			if (((face.haikuFace & kBold) != 0) == bold && !(face.haikuFace & kItalic)) {
				*out = FontKey{family, (uint16_t)s};
				return;
			}
		}
	}
	void FindAnyFixed(FontKey* out)
	{
		for (size_t f = 0; f < fFamilies.size(); f++)
			for (size_t s = 0; s < fFamilies[f].faces.size(); s++) {
				FaceEntry& face = fFaces[fFamilies[f].faces[s]];
				if (face.fixedWidth && !(face.haikuFace & kItalic)) {
					*out = FontKey{(uint16_t)f, (uint16_t)s};
					return;
				}
			}
	}

	FT_Library fLib;
	std::vector<FaceEntry> fFaces;
	std::vector<Family> fFamilies;
	FontKey fPlain{0, 0}, fBold{0, 0}, fFixed{0, 0};
	std::recursive_mutex fLock;
	std::map<uint32_t, int> fFallback;
};

}	// namespace

Backend* DefaultBackend()
{
	static FtBackend* b = new FtBackend;
	return b;
}

}	// namespace text
}	// namespace aurora
