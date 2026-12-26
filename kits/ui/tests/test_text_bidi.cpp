// Unit tests for bidi shaping (ICU ubidi + HarfBuzz in kits/render/fonts.cpp) and filename
// bidi-spoof control escaping (visible_text_controls in kits/ui/text_util.h).
#include "text_util.h"
#include "text_backend.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
                          printf(__VA_ARGS__); printf("\n"); } } while (0)

int main() {
    // 1. Filename spoof protection: every explicit bidi override/isolate/mark control must be
    //    escaped visibly, while legitimate RTL/LTR/CJK text passes through untouched.
    {
        struct Case {
            const char* input;
            const char* expected;
            const char* label;
        };
        const Case cases[] = {
            {"invoice\xe2\x80\xae" "fdp.exe", "invoice<U+202E>fdp.exe", "RLO filename spoof"},
            {"a\xd8\x9c" "b", "a<U+061C>b", "ALM U+061C"},
            {"a\xe2\x80\x8e" "b", "a<U+200E>b", "LRM U+200E"},
            {"a\xe2\x80\x8f" "b", "a<U+200F>b", "RLM U+200F"},
            {"a\xe2\x80\xaa" "b", "a<U+202A>b", "LRE U+202A"},
            {"a\xe2\x80\xab" "b", "a<U+202B>b", "RLE U+202B"},
            {"a\xe2\x80\xac" "b", "a<U+202C>b", "PDF U+202C"},
            {"a\xe2\x80\xad" "b", "a<U+202D>b", "LRO U+202D"},
            {"a\xe2\x81\xa6" "b", "a<U+2066>b", "LRI U+2066"},
            {"a\xe2\x81\xa7" "b", "a<U+2067>b", "RLI U+2067"},
            {"a\xe2\x81\xa8" "b", "a<U+2068>b", "FSI U+2068"},
            {"a\xe2\x81\xa9" "b", "a<U+2069>b", "PDI U+2069"},
        };
        for (const Case& c : cases) {
            const std::string got = aurora::ui::visible_text_controls(c.input);
            CHECK(got == c.expected, "%s: expected \"%s\", got \"%s\"",
                  c.label, c.expected, got.c_str());
        }

        // Legitimate Hebrew, Arabic, Latin, and CJK strings pass through unchanged.
        const std::string hebrew = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d.txt";       // שלום.txt
        const std::string arabic = "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7.md"; // مرحبا.md
        CHECK(aurora::ui::visible_text_controls(hebrew) == hebrew,
              "legitimate Hebrew filename preserved");
        CHECK(aurora::ui::visible_text_controls(arabic) == arabic,
              "legitimate Arabic filename preserved");
    }

    // 2. Bidi shaping via aurora::text::DefaultBackend() (ICU ubidi visual runs + HarfBuzz).
    {
        aurora::text::Backend* backend = aurora::text::DefaultBackend();
        aurora::text::FontKey font{};
        float size = 14.0f;
        if (!backend || !backend->SystemFont("plain", &font, &size)) {
            printf("  (no system font: shaping checks skipped)\n");
        } else {
            // Pure LTR fast path: clusters monotonically non-decreasing.
            {
                const std::string ltr = "hello world";
                std::vector<aurora::text::Glyph> glyphs;
                CHECK(backend->Shape(font, 14.0f, ltr.c_str(), (int)ltr.size(), &glyphs),
                      "LTR shaping succeeds");
                CHECK(glyphs.size() == ltr.size(), "LTR glyph count %zu", glyphs.size());
                bool monotonic = true;
                float total_adv = 0.0f;
                for (size_t i = 0; i < glyphs.size(); ++i) {
                    total_adv += glyphs[i].advance;
                    if (i > 0 && glyphs[i].cluster < glyphs[i - 1].cluster) monotonic = false;
                }
                CHECK(monotonic && total_adv > 0.0f, "LTR clusters ascend and advance > 0");
            }

            // Pure Hebrew RTL: visual order reverses logical clusters (non-increasing).
            {
                const std::string heb = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d"; // שלום (4 letters, 8 bytes)
                std::vector<aurora::text::Glyph> glyphs;
                CHECK(backend->Shape(font, 14.0f, heb.c_str(), (int)heb.size(), &glyphs),
                      "Hebrew RTL shaping succeeds");
                CHECK(glyphs.size() == 4, "Hebrew has 4 glyphs, got %zu", glyphs.size());
                bool descending = glyphs.size() >= 2;
                for (size_t i = 1; i < glyphs.size(); ++i) {
                    if (glyphs[i].cluster > glyphs[i - 1].cluster) descending = false;
                }
                CHECK(descending && glyphs.front().cluster > glyphs.back().cluster,
                      "Hebrew RTL clusters run visually right-to-left (first=%u, last=%u)",
                      glyphs.empty() ? 0u : glyphs.front().cluster,
                      glyphs.empty() ? 0u : glyphs.back().cluster);
            }

            // Pure Arabic RTL: visual order reverses logical clusters.
            {
                const std::string ara = "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7"; // مرحبا
                std::vector<aurora::text::Glyph> glyphs;
                CHECK(backend->Shape(font, 14.0f, ara.c_str(), (int)ara.size(), &glyphs),
                      "Arabic RTL shaping succeeds");
                CHECK(glyphs.size() >= 2, "Arabic produced glyphs (%zu)", glyphs.size());
                bool descending = glyphs.size() >= 2;
                for (size_t i = 1; i < glyphs.size(); ++i) {
                    if (glyphs[i].cluster > glyphs[i - 1].cluster) descending = false;
                }
                CHECK(descending && glyphs.front().cluster > glyphs.back().cluster,
                      "Arabic RTL clusters run visually right-to-left (first=%u, last=%u)",
                      glyphs.empty() ? 0u : glyphs.front().cluster,
                      glyphs.empty() ? 0u : glyphs.back().cluster);
            }

            // Mixed LTR + Hebrew RTL + LTR: three visual runs with distinct directions!
            {
                const std::string prefix = "abc ";
                const std::string rtl = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d"; // שלום
                const std::string suffix = " def";
                const std::string mixed = prefix + rtl + suffix;
                const uint32_t rtl_start = static_cast<uint32_t>(prefix.size());
                const uint32_t rtl_end = static_cast<uint32_t>(prefix.size() + rtl.size());

                std::vector<aurora::text::Glyph> glyphs;
                CHECK(backend->Shape(font, 14.0f, mixed.c_str(), (int)mixed.size(), &glyphs),
                      "mixed LTR+RTL shaping succeeds");

                std::vector<uint32_t> ltr1, rtl_clusters, ltr2;
                for (const auto& g : glyphs) {
                    if (g.cluster < rtl_start) ltr1.push_back(g.cluster);
                    else if (g.cluster < rtl_end) rtl_clusters.push_back(g.cluster);
                    else ltr2.push_back(g.cluster);
                }
                CHECK(ltr1.size() >= 3 && rtl_clusters.size() == 4 && ltr2.size() >= 3,
                      "mixed string produced all 3 runs (%zu / %zu / %zu)",
                      ltr1.size(), rtl_clusters.size(), ltr2.size());
                bool rtl_reversed = rtl_clusters.size() >= 2 &&
                                    rtl_clusters.front() > rtl_clusters.back();
                for (size_t i = 1; i < rtl_clusters.size(); ++i) {
                    if (rtl_clusters[i] > rtl_clusters[i - 1]) rtl_reversed = false;
                }
                CHECK(rtl_reversed, "embedded RTL run clusters are visually reversed");
                CHECK(!ltr1.empty() && ltr1.front() < ltr1.back(), "leading LTR run ascends");
                CHECK(!ltr2.empty() && ltr2.front() < ltr2.back(), "trailing LTR run ascends");

                // Visual order of the three runs in an LTR paragraph: prefix before rtl before suffix.
                size_t last_ltr1 = 0, first_rtl = glyphs.size(), last_rtl = 0, first_ltr2 = glyphs.size();
                for (size_t i = 0; i < glyphs.size(); ++i) {
                    const uint32_t c = glyphs[i].cluster;
                    if (c < rtl_start) last_ltr1 = i;
                    else if (c < rtl_end) {
                        if (first_rtl == glyphs.size()) first_rtl = i;
                        last_rtl = i;
                    } else if (first_ltr2 == glyphs.size()) {
                        first_ltr2 = i;
                    }
                }
                CHECK(last_ltr1 < first_rtl && last_rtl < first_ltr2,
                      "visual run order is LTR prefix -> RTL middle -> LTR suffix");
            }

            // au_text_width reports positive finite widths for LTR, RTL, and mixed strings.
            {
                au_font f{font.family, font.style};
                const float w_ltr = au_text_width(f, 14.0f, "report.pdf", -1);
                const float w_rtl = au_text_width(f, 14.0f, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d", -1);
                const float w_mix = au_text_width(f, 14.0f,
                    "file_\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7.txt", -1);
                CHECK(std::isfinite(w_ltr) && w_ltr > 0.0f, "LTR width finite > 0");
                CHECK(std::isfinite(w_rtl) && w_rtl > 0.0f, "RTL width finite > 0");
                CHECK(std::isfinite(w_mix) && w_mix > 0.0f, "mixed width finite > 0");
            }
        }
    }

    printf("test_text_bidi: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
