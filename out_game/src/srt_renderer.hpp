#pragma once

#include <SDL.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

namespace srt {

struct Span {
    std::vector<uint32_t> cps;
    bool italic = false;
    bool bold = false;
    bool underline = false;
};

struct Line {
    std::vector<Span> spans;
};

struct Cue {
    int64_t start_us = 0;
    int64_t end_us = 0;
    std::vector<Line> lines;
};

struct SubtitleConfig {
    bool enabled = true;
    std::string font = "Calibri";
    int size = 34;
    bool bold = true;
    float outline = 2.0f;
    float shadow = 3.0f;
    int shadow_alpha = 160;
    bool box = false;
    int box_alpha = 140;
    int margin_bottom = 50;
    int margin_side = 20;
};

inline void load_subtitle_config(const char *ini_path, SubtitleConfig &cfg) {
    if (!ini_path || !*ini_path) return;
    FILE *f = fopen(ini_path, "rb");
    if (!f) return;

    char buf[512];
    bool in_subtitles = false;
    while (fgets(buf, sizeof(buf), f)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        size_t b = 0;
        while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
        if (b >= line.size() || line[b] == ';' || line[b] == '#') continue;
        line = line.substr(b);

        if (line.front() == '[' && line.back() == ']') {
            std::string sec = line.substr(1, line.size() - 2);
            for (char &ch : sec) {
                if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
            }
            in_subtitles = (sec == "subtitles");
            continue;
        }
        if (!in_subtitles) continue;

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        size_t vb = 0;
        while (vb < val.size() && (val[vb] == ' ' || val[vb] == '\t')) ++vb;
        val = val.substr(vb);
        for (char &ch : key) {
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
        }

        if (key == "enabled") cfg.enabled = (atoi(val.c_str()) != 0);
        else if (key == "font" && !val.empty()) cfg.font = val;
        else if (key == "size") cfg.size = std::max(12, std::min(96, atoi(val.c_str())));
        else if (key == "bold") cfg.bold = (atoi(val.c_str()) != 0);
        else if (key == "outline") cfg.outline = std::max(0.0f, std::min(8.0f, (float)atof(val.c_str())));
        else if (key == "shadow") cfg.shadow = std::max(0.0f, std::min(12.0f, (float)atof(val.c_str())));
        else if (key == "shadow_alpha") cfg.shadow_alpha = std::max(0, std::min(255, atoi(val.c_str())));
        else if (key == "box") cfg.box = (atoi(val.c_str()) != 0);
        else if (key == "box_alpha") cfg.box_alpha = std::max(0, std::min(255, atoi(val.c_str())));
        else if (key == "margin_bottom") cfg.margin_bottom = std::max(0, std::min(300, atoi(val.c_str())));
        else if (key == "margin_side") cfg.margin_side = std::max(0, std::min(300, atoi(val.c_str())));
    }
    fclose(f);
}

namespace detail {

inline uint32_t cp1251_to_unicode(uint8_t b) {
    if (b < 0x80) return b;
    static const uint16_t kHi[128] = {
        0x0402,0x0403,0x201A,0x0453,0x201E,0x2026,0x2020,0x2021,0x20AC,0x2030,0x0409,0x2039,0x040A,0x040C,0x040B,0x040F,
        0x0452,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0x0020,0x2122,0x0459,0x203A,0x045A,0x045C,0x045B,0x045F,
        0x00A0,0x040E,0x045E,0x0408,0x00A4,0x0490,0x00A6,0x00A7,0x0401,0x00A9,0x0404,0x00AB,0x00AC,0x00AD,0x00AE,0x0407,
        0x00B0,0x00B1,0x0406,0x0456,0x0491,0x00B5,0x00B6,0x00B7,0x0451,0x2116,0x0454,0x00BB,0x0458,0x0405,0x0455,0x0457,
        0x0410,0x0411,0x0412,0x0413,0x0414,0x0415,0x0416,0x0417,0x0418,0x0419,0x041A,0x041B,0x041C,0x041D,0x041E,0x041F,
        0x0420,0x0421,0x0422,0x0423,0x0424,0x0425,0x0426,0x0427,0x0428,0x0429,0x042A,0x042B,0x042C,0x042D,0x042E,0x042F,
        0x0430,0x0431,0x0432,0x0433,0x0434,0x0435,0x0436,0x0437,0x0438,0x0439,0x043A,0x043B,0x043C,0x043D,0x043E,0x043F,
        0x0440,0x0441,0x0442,0x0443,0x0444,0x0445,0x0446,0x0447,0x0448,0x0449,0x044A,0x044B,0x044C,0x044D,0x044E,0x044F
    };
    return kHi[b - 0x80];
}

inline bool decode_utf8(const uint8_t *p, size_t n, std::vector<uint32_t> &out) {
    out.clear();
    out.reserve(n);
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        if (c < 0x80) {
            out.push_back(c);
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n && (p[i + 1] & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | (p[i + 1] & 0x3F);
            if (cp < 0x80) return false;
            out.push_back(cp);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n && (p[i + 1] & 0xC0) == 0x80 && (p[i + 2] & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(p[i + 1] & 0x3F) << 6) | (p[i + 2] & 0x3F);
            if (cp < 0x800) return false;
            out.push_back(cp);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n && (p[i + 1] & 0xC0) == 0x80 && (p[i + 2] & 0xC0) == 0x80 && (p[i + 3] & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(p[i + 1] & 0x3F) << 12) | ((uint32_t)(p[i + 2] & 0x3F) << 6) | (p[i + 3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            out.push_back(cp);
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

inline std::vector<uint32_t> decode_text_to_cps(const uint8_t *data, size_t size) {
    std::vector<uint32_t> cps;
    if (!data || size == 0) return cps;

    if (size >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
        cps.reserve((size - 2) / 2);
        for (size_t i = 2; i + 1 < size; i += 2) {
            cps.push_back((uint32_t)data[i] | ((uint32_t)data[i + 1] << 8));
        }
        return cps;
    }
    if (size >= 2 && data[0] == 0xFE && data[1] == 0xFF) {
        cps.reserve((size - 2) / 2);
        for (size_t i = 2; i + 1 < size; i += 2) {
            cps.push_back(((uint32_t)data[i] << 8) | (uint32_t)data[i + 1]);
        }
        return cps;
    }

    size_t off = 0;
    if (size >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) off = 3;

    if (decode_utf8(data + off, size - off, cps)) return cps;

    cps.clear();
    cps.reserve(size - off);
    for (size_t i = off; i < size; ++i) {
        cps.push_back(cp1251_to_unicode(data[i]));
    }
    return cps;
}

inline std::string cps_to_ascii(const std::vector<uint32_t> &cps) {
    std::string s;
    s.reserve(cps.size());
    for (uint32_t cp : cps) {
        s.push_back(cp < 128 ? (char)cp : '?');
    }
    return s;
}

inline void trim_cps(std::vector<uint32_t> &v) {
    size_t b = 0;
    while (b < v.size() && (v[b] == ' ' || v[b] == '\t' || v[b] == '\r' || v[b] == '\n')) ++b;
    size_t e = v.size();
    while (e > b && (v[e - 1] == ' ' || v[e - 1] == '\t' || v[e - 1] == '\r' || v[e - 1] == '\n')) --e;
    if (b > 0 || e < v.size()) {
        v.assign(v.begin() + b, v.begin() + e);
    }
}

inline bool parse_time_line(const std::vector<uint32_t> &line_cps, int64_t &start_us, int64_t &end_us) {
    std::string s = cps_to_ascii(line_cps);
    if (s.find("-->") == std::string::npos) return false;
    int h1 = 0, m1 = 0, s1 = 0, ms1 = 0;
    int h2 = 0, m2 = 0, s2 = 0, ms2 = 0;
    char sep1 = ',', sep2 = ',';
    if (sscanf(s.c_str(), "%d:%d:%d%c%d --> %d:%d:%d%c%d",
               &h1, &m1, &s1, &sep1, &ms1, &h2, &m2, &s2, &sep2, &ms2) < 8) {
        return false;
    }
    start_us = (((int64_t)h1 * 3600LL + (int64_t)m1 * 60LL + s1) * 1000LL + ms1) * 1000LL;
    end_us   = (((int64_t)h2 * 3600LL + (int64_t)m2 * 60LL + s2) * 1000LL + ms2) * 1000LL;
    return end_us > start_us;
}

struct StyleState {
    bool italic = false;
    bool bold = false;
    bool underline = false;
};

inline void apply_tag(const std::string &raw_tag, StyleState &st) {
    std::string tag;
    tag.reserve(raw_tag.size());
    for (char c : raw_tag) {
        if (c == ' ' || c == '\t') continue;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        tag.push_back(c);
    }
    auto handle = [&](const char *name, bool &flag) {
        std::string n(name);
        if (tag == n || tag.find("\\" + n + "1") != std::string::npos) flag = true;
        if (tag == "/" + n || tag.find("\\" + n + "0") != std::string::npos || tag == "\\" + n) flag = false;
    };
    handle("i", st.italic);
    handle("b", st.bold);
    handle("u", st.underline);
}

inline Line parse_styled_line(const std::vector<uint32_t> &line_cps, StyleState &st) {
    Line out;
    std::vector<uint32_t> buf;
    auto flush = [&]() {
        if (buf.empty()) return;
        out.spans.push_back(Span{std::move(buf), st.italic, st.bold, st.underline});
        buf.clear();
    };

    for (size_t i = 0; i < line_cps.size(); ++i) {
        uint32_t c = line_cps[i];
        if (c == '<' || c == '{') {
            uint32_t close_ch = (c == '<') ? '>' : '}';
            size_t close = i + 1;
            while (close < line_cps.size() && line_cps[close] != close_ch) ++close;
            if (close < line_cps.size()) {
                flush();
                std::vector<uint32_t> inner(line_cps.begin() + i + 1, line_cps.begin() + close);
                apply_tag(cps_to_ascii(inner), st);
                i = close;
                continue;
            }
        }
        buf.push_back(c);
    }
    flush();
    return out;
}

} // namespace detail

inline std::vector<Cue> parse_srt(const uint8_t *data, size_t size) {
    std::vector<Cue> result;
    std::vector<uint32_t> cps = detail::decode_text_to_cps(data, size);
    if (cps.empty()) return result;

    Cue cur;
    detail::StyleState style;
    bool in_entry = false;

    auto commit = [&]() {
        if (in_entry && !cur.lines.empty()) result.push_back(std::move(cur));
        cur = Cue{};
        style = detail::StyleState{};
        in_entry = false;
    };

    size_t pos = 0;
    while (pos < cps.size()) {
        size_t start = pos;
        while (pos < cps.size() && cps[pos] != '\n') ++pos;
        size_t end = pos;
        if (pos < cps.size() && cps[pos] == '\n') ++pos;

        std::vector<uint32_t> line(cps.begin() + start, cps.begin() + end);
        detail::trim_cps(line);

        if (line.empty()) {
            commit();
            continue;
        }

        int64_t st_us = 0, en_us = 0;
        if (detail::parse_time_line(line, st_us, en_us)) {
            commit();
            cur.start_us = st_us;
            cur.end_us = en_us;
            in_entry = true;
            continue;
        }

        if (!in_entry) continue;

        Line parsed = detail::parse_styled_line(line, style);
        if (!parsed.spans.empty()) cur.lines.push_back(std::move(parsed));
    }
    commit();

    std::stable_sort(result.begin(), result.end(), [](const Cue &a, const Cue &b) {
        return a.start_us < b.start_us;
    });
    return result;
}

class FontRenderer {
public:
    bool init(const char *custom_font_path = nullptr) {
        if (initialized_) return ready_;
        initialized_ = true;

        const char *cands[] = {
            custom_font_path,
            "fonts/calibri.ttf",
            "/system/fonts/Roboto-Regular.ttf",
            "/system/fonts/NotoSans-Regular.ttf",
            "/system/fonts/DroidSans.ttf",
            nullptr
        };
        for (int i = 0; cands[i] || i == 0; ++i) {
            if (!cands[i] || !cands[i][0]) continue;
            if (load_font_file(cands[i], reg_buf_, reg_info_)) {
                ready_ = true;
                break;
            }
        }
        if (!ready_) return false;

        load_font_file("fonts/calibrib.ttf", bold_buf_, bold_info_) ||
            load_font_file("/system/fonts/Roboto-Bold.ttf", bold_buf_, bold_info_) ||
            load_font_file("/system/fonts/NotoSans-Bold.ttf", bold_buf_, bold_info_);
        has_bold_ = !bold_buf_.empty();

        load_font_file("fonts/calibrii.ttf", ital_buf_, ital_info_) ||
            load_font_file("/system/fonts/Roboto-Italic.ttf", ital_buf_, ital_info_) ||
            load_font_file("/system/fonts/NotoSans-Italic.ttf", ital_buf_, ital_info_);
        has_ital_ = !ital_buf_.empty();

        load_font_file("fonts/calibriz.ttf", bi_buf_, bi_info_) ||
            load_font_file("/system/fonts/Roboto-BoldItalic.ttf", bi_buf_, bi_info_) ||
            load_font_file("/system/fonts/NotoSans-BoldItalic.ttf", bi_buf_, bi_info_);
        has_bi_ = !bi_buf_.empty();

        return true;
    }

    void render(uint8_t *bgra, int width, int height, const std::vector<Cue> &cues,
                int64_t pts_us, const SubtitleConfig &cfg) {
        if (!cfg.enabled || !ready_ || !bgra || width <= 0 || height <= 0 || cues.empty()) return;

        const Cue *active = find_active(cues, pts_us);
        if (!active) return;

        float res_scale = height / 720.0f;
        float font_px = std::max(16.0f, cfg.size * res_scale);
        int px_key = (int)(font_px + 0.5f);
        int side_margin = std::max(8, (int)(cfg.margin_side * res_scale + 0.5f));
        int bottom_margin = std::max(8, (int)(cfg.margin_bottom * res_scale + 0.5f));
        int max_line_w = std::max(64, width - 2 * side_margin);
        int outline_r = (cfg.outline > 0.1f) ? std::max(1, (int)(cfg.outline * res_scale + 0.5f)) : 0;
        int shadow_off = (cfg.shadow > 0.1f && cfg.shadow_alpha > 0) ? std::max(1, (int)(cfg.shadow * res_scale + 0.5f)) : 0;

        // Build wrapped visual lines
        struct VisualSpan {
            std::vector<uint32_t> cps;
            bool italic, bold, underline;
            int width_px;
        };
        struct VisualLine {
            std::vector<VisualSpan> spans;
            int total_w = 0;
        };

        std::vector<VisualLine> vlines;
        for (const auto &src_line : active->lines) {
            // Flatten spans into words/spaces for clean word wrapping
            struct Token {
                std::vector<uint32_t> cps;
                bool italic, bold, underline;
                bool is_space;
                int w;
            };
            std::vector<Token> tokens;
            for (const auto &sp : src_line.spans) {
                bool eff_bold = sp.bold || cfg.bold;
                size_t i = 0;
                while (i < sp.cps.size()) {
                    bool is_sp = (sp.cps[i] == ' ' || sp.cps[i] == '\t');
                    size_t j = i + 1;
                    while (j < sp.cps.size() && ((sp.cps[j] == ' ' || sp.cps[j] == '\t') == is_sp)) ++j;
                    Token tk;
                    tk.cps.assign(sp.cps.begin() + i, sp.cps.begin() + j);
                    tk.italic = sp.italic;
                    tk.bold = eff_bold;
                    tk.underline = sp.underline;
                    tk.is_space = is_sp;
                    tk.w = measure_cps(tk.cps, tk.bold, tk.italic, px_key, font_px, outline_r);
                    tokens.push_back(std::move(tk));
                    i = j;
                }
            }

            VisualLine cur_vl;
            for (const auto &tk : tokens) {
                if (cur_vl.total_w > 0 && !tk.is_space && cur_vl.total_w + tk.w > max_line_w) {
                    // Trim trailing space
                    while (!cur_vl.spans.empty() && cur_vl.spans.back().cps.size() == 1 && cur_vl.spans.back().cps[0] == ' ') {
                        cur_vl.total_w -= cur_vl.spans.back().width_px;
                        cur_vl.spans.pop_back();
                    }
                    if (!cur_vl.spans.empty()) vlines.push_back(std::move(cur_vl));
                    cur_vl = VisualLine{};
                }
                if (cur_vl.total_w == 0 && tk.is_space) continue;
                cur_vl.spans.push_back(VisualSpan{tk.cps, tk.italic, tk.bold, tk.underline, tk.w});
                cur_vl.total_w += tk.w;
            }
            if (!cur_vl.spans.empty()) vlines.push_back(std::move(cur_vl));
        }

        if (vlines.empty()) return;

        float scale = stbtt_ScaleForPixelHeight(&reg_info_, font_px);
        int ascent = 0, descent = 0, line_gap = 0;
        stbtt_GetFontVMetrics(&reg_info_, &ascent, &descent, &line_gap);
        int asc_px = (int)(ascent * scale + 0.5f);
        int desc_px = (int)(-descent * scale + 0.5f);
        int line_h = std::max((int)(font_px * 1.18f), asc_px + desc_px + 4);

        int total_h = (int)vlines.size() * line_h;
        int start_y = height - bottom_margin - total_h + asc_px;
        if (start_y < asc_px + 8) start_y = asc_px + 8;

        if (cfg.box && cfg.box_alpha > 0) {
            int max_w = 0;
            for (const auto &vl : vlines) max_w = std::max(max_w, vl.total_w);
            int pad_x = std::max(8, (int)(12 * res_scale + 0.5f));
            int pad_y = std::max(4, (int)(6 * res_scale + 0.5f));
            int bx = (width - max_w) / 2 - pad_x;
            int by = start_y - asc_px - pad_y;
            int bw = max_w + 2 * pad_x;
            int bh = total_h + 2 * pad_y;
            fill_rect(bgra, width, height, bx, by, bw, bh, 0, 0, 0, (uint8_t)cfg.box_alpha);
        }

        for (size_t li = 0; li < vlines.size(); ++li) {
            const auto &vl = vlines[li];
            int pen_y = start_y + (int)li * line_h;
            int pen_x = (width - vl.total_w) / 2;

            // Pass 1: shadow + outline
            if (shadow_off > 0 || outline_r > 0) {
                int x = pen_x;
                for (const auto &sp : vl.spans) {
                    for (uint32_t cp : sp.cps) {
                        const Glyph *g = get_glyph(cp, sp.bold, sp.italic, px_key, font_px, outline_r);
                        if (!g) continue;
                        const uint8_t *mask = (outline_r > 0) ? g->outline.data() : g->bmp.data();
                        int mw = (outline_r > 0) ? g->ow : g->w;
                        int mh = (outline_r > 0) ? g->oh : g->h;
                        int mx = (outline_r > 0) ? g->ox : g->xoff;
                        int my = (outline_r > 0) ? g->oy : g->yoff;
                        if (mw > 0 && mh > 0) {
                            if (shadow_off > 0) {
                                blend_mono(bgra, width, height, x + mx + shadow_off, pen_y + my + shadow_off,
                                           mask, mw, mh, 0, 0, 0, (uint8_t)cfg.shadow_alpha);
                            }
                            if (outline_r > 0) {
                                blend_mono(bgra, width, height, x + mx, pen_y + my,
                                           mask, mw, mh, 0, 0, 0, 240);
                            }
                        }
                        x += g->advance;
                    }
                }
            }

            // Pass 2: foreground white text + underline
            int x = pen_x;
            for (const auto &sp : vl.spans) {
                int span_x0 = x;
                for (uint32_t cp : sp.cps) {
                    const Glyph *g = get_glyph(cp, sp.bold, sp.italic, px_key, font_px, outline_r);
                    if (!g) continue;
                    if (g->w > 0 && g->h > 0) {
                        blend_mono(bgra, width, height, x + g->xoff, pen_y + g->yoff,
                                   g->bmp.data(), g->w, g->h, 255, 255, 255, 255);
                    }
                    x += g->advance;
                }
                if (sp.underline && x > span_x0) {
                    int uy = pen_y + std::max(2, desc_px / 3);
                    int ut = std::max(1, (int)(font_px / 16.0f));
                    if (outline_r > 0) {
                        fill_rect(bgra, width, height, span_x0, uy + 1, x - span_x0, ut + 2, 0, 0, 0, 200);
                    }
                    fill_rect(bgra, width, height, span_x0, uy, x - span_x0, ut, 255, 255, 255, 255);
                }
            }
        }
    }

private:
    struct Glyph {
        int w = 0, h = 0, xoff = 0, yoff = 0, advance = 0;
        int ow = 0, oh = 0, ox = 0, oy = 0;
        std::vector<uint8_t> bmp;
        std::vector<uint8_t> outline;
    };

    bool initialized_ = false;
    bool ready_ = false;
    bool has_bold_ = false;
    bool has_ital_ = false;
    bool has_bi_ = false;
    std::vector<uint8_t> reg_buf_, bold_buf_, ital_buf_, bi_buf_;
    stbtt_fontinfo reg_info_{}, bold_info_{}, ital_info_{}, bi_info_{};
    std::unordered_map<uint64_t, Glyph> cache_;

    static bool load_font_file(const char *path, std::vector<uint8_t> &buf, stbtt_fontinfo &info) {
        if (!path || !*path) return false;
        if (path[0] == '/') {
            FILE *f = fopen(path, "rb");
            if (!f) return false;
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            if (sz <= 0 || sz > 32 * 1024 * 1024) { fclose(f); return false; }
            fseek(f, 0, SEEK_SET);
            buf.resize((size_t)sz);
            size_t got = fread(buf.data(), 1, (size_t)sz, f);
            fclose(f);
            if (got != (size_t)sz) { buf.clear(); return false; }
        } else {
            SDL_RWops *rw = SDL_RWFromFile(path, "rb");
            if (!rw) return false;
            Sint64 sz = SDL_RWsize(rw);
            if (sz <= 0 || sz > 32 * 1024 * 1024) { SDL_RWclose(rw); return false; }
            buf.resize((size_t)sz);
            size_t got = SDL_RWread(rw, buf.data(), 1, (size_t)sz);
            SDL_RWclose(rw);
            if (got != (size_t)sz) { buf.clear(); return false; }
        }
        if (!stbtt_InitFont(&info, buf.data(), stbtt_GetFontOffsetForIndex(buf.data(), 0))) {
            buf.clear();
            return false;
        }
        return true;
    }

    static const Cue *find_active(const std::vector<Cue> &cues, int64_t pts_us) {
        auto it = std::upper_bound(cues.begin(), cues.end(), pts_us,
            [](int64_t t, const Cue &c) { return t < c.start_us; });
        const Cue *found = nullptr;
        size_t scanned = 0;
        while (it != cues.begin() && scanned++ < 16) {
            --it;
            if (pts_us <= it->end_us) found = &*it;
        }
        return (found && !found->lines.empty()) ? found : nullptr;
    }

    const Glyph *get_glyph(uint32_t cp, bool bold, bool italic, int px_key, float font_px, int outline_r) {
        int style_bits = (bold ? 1 : 0) | (italic ? 2 : 0);
        uint64_t key = ((uint64_t)cp << 16) | ((uint64_t)(px_key & 0xFFF) << 4) | (uint64_t)style_bits;
        auto it = cache_.find(key);
        if (it != cache_.end()) return &it->second;

        const stbtt_fontinfo *fi = &reg_info_;
        bool fake_bold = false;
        if (bold && italic && has_bi_ && stbtt_FindGlyphIndex(&bi_info_, (int)cp) != 0) {
            fi = &bi_info_;
        } else if (bold && has_bold_ && stbtt_FindGlyphIndex(&bold_info_, (int)cp) != 0) {
            fi = &bold_info_;
        } else if (italic && has_ital_ && stbtt_FindGlyphIndex(&ital_info_, (int)cp) != 0) {
            fi = &ital_info_;
        } else if (bold) {
            fake_bold = true;
        }

        float scale = stbtt_ScaleForPixelHeight(fi, font_px);
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(fi, (int)cp, &adv, &lsb);

        Glyph g;
        g.advance = (int)(adv * scale + 0.5f) + (fake_bold ? 1 : 0);

        int gw = 0, gh = 0, gx = 0, gy = 0;
        uint8_t *bm = stbtt_GetCodepointBitmap(fi, 0, scale, (int)cp, &gw, &gh, &gx, &gy);
        if (bm && gw > 0 && gh > 0) {
            g.w = gw + (fake_bold ? 1 : 0);
            g.h = gh;
            g.xoff = gx;
            g.yoff = gy;
            g.bmp.assign((size_t)g.w * (size_t)g.h, 0);
            for (int y = 0; y < gh; ++y) {
                for (int x = 0; x < gw; ++x) {
                    uint8_t v = bm[y * gw + x];
                    g.bmp[y * g.w + x] = std::max(g.bmp[y * g.w + x], v);
                    if (fake_bold) {
                        g.bmp[y * g.w + x + 1] = std::max(g.bmp[y * g.w + x + 1], v);
                    }
                }
            }
            // Build dilated outline bitmap
            g.ow = g.w + 2 * outline_r;
            g.oh = g.h + 2 * outline_r;
            g.ox = g.xoff - outline_r;
            g.oy = g.yoff - outline_r;
            g.outline.assign((size_t)g.ow * (size_t)g.oh, 0);
            int r2 = outline_r * outline_r;
            for (int y = 0; y < g.h; ++y) {
                for (int x = 0; x < g.w; ++x) {
                    uint8_t a = g.bmp[y * g.w + x];
                    if (a == 0) continue;
                    for (int dy = -outline_r; dy <= outline_r; ++dy) {
                        for (int dx = -outline_r; dx <= outline_r; ++dx) {
                            if (dx * dx + dy * dy > r2 + 1) continue;
                            int ox = x + outline_r + dx;
                            int oy = y + outline_r + dy;
                            uint8_t &dst = g.outline[(size_t)oy * (size_t)g.ow + (size_t)ox];
                            if (a > dst) dst = a;
                        }
                    }
                }
            }
        }
        if (bm) stbtt_FreeBitmap(bm, nullptr);

        auto ins = cache_.emplace(key, std::move(g));
        return &ins.first->second;
    }

    int measure_cps(const std::vector<uint32_t> &cps, bool bold, bool italic, int px_key, float font_px, int outline_r) {
        int w = 0;
        for (uint32_t cp : cps) {
            const Glyph *g = get_glyph(cp, bold, italic, px_key, font_px, outline_r);
            if (g) w += g->advance;
        }
        return w;
    }

    static void blend_mono(uint8_t *bgra, int bw, int bh, int dst_x, int dst_y,
                           const uint8_t *mask, int mw, int mh,
                           uint8_t r, uint8_t g, uint8_t b, uint8_t alpha_scale) {
        int x0 = std::max(0, dst_x);
        int y0 = std::max(0, dst_y);
        int x1 = std::min(bw, dst_x + mw);
        int y1 = std::min(bh, dst_y + mh);
        for (int y = y0; y < y1; ++y) {
            const uint8_t *mrow = mask + (size_t)(y - dst_y) * (size_t)mw + (x0 - dst_x);
            uint8_t *drow = bgra + ((size_t)y * (size_t)bw + (size_t)x0) * 4;
            for (int x = x0; x < x1; ++x, ++mrow, drow += 4) {
                uint32_t ma = *mrow;
                if (!ma) continue;
                uint32_t a = (ma * (uint32_t)alpha_scale + 127) / 255;
                if (!a) continue;
                uint32_t inv = 255 - a;
                drow[0] = (uint8_t)((drow[0] * inv + (uint32_t)b * a) / 255);
                drow[1] = (uint8_t)((drow[1] * inv + (uint32_t)g * a) / 255);
                drow[2] = (uint8_t)((drow[2] * inv + (uint32_t)r * a) / 255);
                drow[3] = 255;
            }
        }
    }

    static void fill_rect(uint8_t *bgra, int bw, int bh, int rx, int ry, int rw, int rh,
                          uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        int x0 = std::max(0, rx);
        int y0 = std::max(0, ry);
        int x1 = std::min(bw, rx + rw);
        int y1 = std::min(bh, ry + rh);
        uint32_t inv = 255 - a;
        for (int y = y0; y < y1; ++y) {
            uint8_t *drow = bgra + ((size_t)y * (size_t)bw + (size_t)x0) * 4;
            for (int x = x0; x < x1; ++x, drow += 4) {
                drow[0] = (uint8_t)((drow[0] * inv + (uint32_t)b * a) / 255);
                drow[1] = (uint8_t)((drow[1] * inv + (uint32_t)g * a) / 255);
                drow[2] = (uint8_t)((drow[2] * inv + (uint32_t)r * a) / 255);
                drow[3] = 255;
            }
        }
    }
};

} // namespace srt
