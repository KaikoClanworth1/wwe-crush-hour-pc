// Key cap button prompts for keyboard players (key_caps.h). The caps are drawn here, in code; their lettering is the
// game's own font, copied out of its menu font page as the game loads it (port/tools/make_key_caps.py finds the
// glyphs and labels and draws the few symbols the font lacks).
#include "key_caps.h"
#include "host/input_mapping.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" int ps2x_keyboard_prompts(); // win32_host.cpp: 1 while the keyboard and mouse were used last
extern "C" int ps2x_button_key(int bit); // win32_host.cpp: the first key bound to a PS2 button (0: none)

namespace ps2gs::keycaps
{
    namespace
    {
#include "key_caps.inc"

        // PS2 pad button bits (input::kButtonNames).
        constexpr int kTriangle = 12, kCircle = 13, kCross = 14, kSquare = 15;

        struct Rgb
        {
            float r, g, b;
        };
        // The face buttons' colours on the game's own prompts; the shoulder / stick labels' lavender, lighter.
        Rgb buttonColour(int bit)
        {
            switch (bit)
            {
            case kTriangle: return {0.30f, 0.72f, 0.47f};
            case kCircle: return {0.86f, 0.22f, 0.24f};
            case kCross: return {0.58f, 0.52f, 0.93f};
            case kSquare: return {0.88f, 0.48f, 0.82f};
            default: return {0.84f, 0.86f, 1.0f};
            }
        }

        // An image, premultiplied RGBA 0..1.
        struct Img
        {
            int w = 0, h = 0;
            std::vector<float> px;
            Img() = default;
            Img(int w_, int h_) : w(w_), h(h_), px(static_cast<size_t>(std::max(0, w_ * h_)) * 4u, 0.0f) {}
            float *at(int x, int y) { return &px[(static_cast<size_t>(y) * w + x) * 4u]; }
            const float *at(int x, int y) const { return &px[(static_cast<size_t>(y) * w + x) * 4u]; }
        };

        std::mutex g_fontMutex;
        std::vector<uint32_t> g_font; // the font page as the game made it (before any patch)
        std::atomic<bool> g_fontReady{false};
        thread_local int t_state = 0; // state() as the texture being decoded was looked up with

        Img fromTexels(const uint32_t *src, int stride, int x0, int y0, int w, int h)
        {
            Img img(w, h);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    const uint32_t t = src[(y0 + y) * stride + x0 + x];
                    const float a = std::min(128u, t >> 24) / 128.0f;
                    float *p = img.at(x, y);
                    p[0] = (t & 0xFFu) / 255.0f * a;
                    p[1] = ((t >> 8) & 0xFFu) / 255.0f * a;
                    p[2] = ((t >> 16) & 0xFFu) / 255.0f * a;
                    p[3] = a;
                }
            return img;
        }

        Img rotateClockwise(const Img &s)
        {
            Img d(s.h, s.w);
            for (int y = 0; y < d.h; ++y)
                for (int x = 0; x < d.w; ++x)
                    std::memcpy(d.at(x, y), s.at(y, s.h - 1 - x), 4 * sizeof(float));
            return d;
        }

        // Rows / columns with nothing in them taken off (columns only, or both).
        Img trim(const Img &s, bool rows)
        {
            int x0 = s.w, x1 = -1, y0 = s.h, y1 = -1;
            for (int y = 0; y < s.h; ++y)
                for (int x = 0; x < s.w; ++x)
                    if (s.at(x, y)[3] > 0.01f)
                    {
                        x0 = std::min(x0, x), x1 = std::max(x1, x);
                        y0 = std::min(y0, y), y1 = std::max(y1, y);
                    }
            if (x1 < 0)
                return Img(0, s.h);
            if (!rows)
                y0 = 0, y1 = s.h - 1;
            Img d(x1 - x0 + 1, y1 - y0 + 1);
            for (int y = 0; y < d.h; ++y)
                std::memcpy(d.at(0, y), s.at(x0, y0 + y), static_cast<size_t>(d.w) * 4 * sizeof(float));
            return d;
        }

        // Source-over, premultiplied.
        void over(Img &d, const Img &s, int ox, int oy)
        {
            for (int y = 0; y < s.h; ++y)
                for (int x = 0; x < s.w; ++x)
                {
                    const int dx = ox + x, dy = oy + y;
                    if (dx < 0 || dy < 0 || dx >= d.w || dy >= d.h)
                        continue;
                    const float *sp = s.at(x, y);
                    float *dp = d.at(dx, dy);
                    for (int c = 0; c < 4; ++c)
                        dp[c] = sp[c] + dp[c] * (1.0f - sp[3]);
                }
        }

        // One glyph, kGlyphH rows, its baseline 32 rows down; empty when the font page isn't known yet.
        Img glyph(char ch)
        {
            if (ch == '\x03' || ch == '\x04') // up / down: the left / right arrow turned
            {
                const Img r = trim(rotateClockwise(trim(glyph(ch == '\x03' ? '\x01' : '\x02'), true)), true);
                Img d(r.w, kGlyphH);
                over(d, r, 0, 18 - r.h / 2); // centred on the capitals' middle (row 18)
                return d;
            }
            for (const FontGlyph &g : kFontGlyphs)
                if (g.ch == ch)
                    return g_font.empty() ? Img() : fromTexels(g_font.data(), 512, g.x, g.y, g.w, kGlyphH);
            for (const ExtraGlyph &g : kExtraGlyphs)
                if (g.ch == ch)
                    return fromTexels(g.texels, g.w, 0, 0, g.w, kGlyphH);
            return ch == '?' ? Img() : glyph('?');
        }

        // A key's label in the game's font: its glyphs side by side, outlines overlapping.
        Img text(const std::string &s)
        {
            std::vector<std::pair<Img, int>> parts; // glyph, advance
            int w = 2;
            for (const char ch : s)
            {
                if (ch == ' ')
                    parts.emplace_back(Img(6, kGlyphH), 6);
                else
                {
                    Img g = trim(glyph(ch), false);
                    const int advance = std::max(0, g.w - 2);
                    parts.emplace_back(std::move(g), advance);
                }
                w += parts.back().second;
            }
            Img d(w, kGlyphH);
            int x = 0;
            for (const auto &[img, advance] : parts)
            {
                over(d, img, x, 0);
                x += advance;
            }
            return d;
        }

        // Resampled to w x h (a tent filter as wide as the scale: area-like when shrinking).
        Img resize(const Img &s, int w, int h)
        {
            auto pass = [](const Img &src, int n, bool horizontal)
            {
                const int len = horizontal ? src.w : src.h;
                Img d = horizontal ? Img(n, src.h) : Img(src.w, n);
                const float scale = static_cast<float>(len) / n, r = std::max(1.0f, scale);
                const int other = horizontal ? src.h : src.w;
                for (int i = 0; i < n; ++i)
                {
                    const float c = (i + 0.5f) * scale - 0.5f;
                    const int a = static_cast<int>(std::floor(c - r)), b = static_cast<int>(std::ceil(c + r));
                    float wsum = 0;
                    std::vector<float> col(static_cast<size_t>(other) * 4u, 0.0f);
                    for (int k = std::max(0, a); k <= std::min(len - 1, b); ++k)
                    {
                        const float wt = std::max(0.0f, 1.0f - std::fabs(k - c) / r);
                        if (wt <= 0)
                            continue;
                        wsum += wt;
                        for (int o = 0; o < other; ++o)
                        {
                            const float *p = horizontal ? src.at(k, o) : src.at(o, k);
                            for (int ch = 0; ch < 4; ++ch)
                                col[o * 4 + ch] += p[ch] * wt;
                        }
                    }
                    for (int o = 0; o < other; ++o)
                    {
                        float *p = horizontal ? d.at(i, o) : d.at(o, i);
                        for (int ch = 0; ch < 4; ++ch)
                            p[ch] = wsum > 0 ? col[o * 4 + ch] / wsum : 0.0f;
                    }
                }
                return d;
            };
            if (s.w == 0 || s.h == 0 || w <= 0 || h <= 0)
                return Img(std::max(0, w), std::max(0, h));
            return pass(pass(s, w, true), h, false);
        }

        float smooth(float e0, float e1, float x)
        {
            const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        // Distance to a rounded rectangle (negative inside).
        float roundedBox(float px, float py, float x0, float y0, float x1, float y1, float r)
        {
            const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
            const float qx = std::fabs(px - cx) - ((x1 - x0) * 0.5f - r), qy = std::fabs(py - cy) - ((y1 - y0) * 0.5f - r);
            const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
            return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
        }

        struct Face
        {
            float x0, y0, x1, y1;
        };
        Face faceOf(int w, int h)
        {
            if (h < 20) // a small cap (the panel's labels and pad picture): as much face as it can have
                return {std::max(1.5f, 0.1f * w), 1.0f, w - std::max(1.5f, 0.1f * w), h - 2.0f};
            return {std::max(1.5f, 0.13f * w), std::max(1.0f, 0.07f * h), w - std::max(1.5f, 0.13f * w),
                    h - std::max(2.0f, 0.2f * h)};
        }

        // A blank key cap, w x h: black and glossy like the game's prompt buttons, a grey rim, the top face lit at
        // its upper left, the sides falling off into shadow towards the bottom.
        Img cap(int w, int h)
        {
            Img img(w, h);
            const float R = 0.28f * std::min(w, h);
            const Face f = faceOf(w, h);
            const float fr = R * 0.75f, fw = f.x1 - f.x0, fh = f.y1 - f.y0;
            const float hx = f.x0 + 0.3f * fw, hy = f.y0 + 0.25f * fh, hs = 0.38f * std::max(fw, fh);
            constexpr int S = 4; // supersampling
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    float acc[4] = {};
                    for (int sy = 0; sy < S; ++sy)
                        for (int sx = 0; sx < S; ++sx)
                        {
                            const float px = x + (sx + 0.5f) / S, py = y + (sy + 0.5f) / S;
                            const float d = roundedBox(px, py, 0.0f, 0.0f, float(w), float(h), R);
                            if (d > 0.0f)
                                continue;
                            const float v = py / h; // 0 top .. 1 bottom
                            // The sides: lit at the top, dark at the bottom, a little lighter at the rim.
                            float c = 0.27f * (1.0f - v) + 0.06f * v;
                            if (d > -1.2f)
                                c = c * 0.4f + (v < 0.5f ? 0.46f : 0.16f) * 0.6f;
                            const float fd = roundedBox(px, py, f.x0, f.y0, f.x1, f.y1, fr);
                            if (fd < 0.0f)
                            {
                                // The top face: near black, a soft highlight at its upper left, lighter towards
                                // its lower edge (the gloss of the prompt buttons).
                                const float dx = (px - hx) / hs, dy = (py - hy) / hs;
                                const float glow = 0.42f * std::exp(-(dx * dx + dy * dy) * 1.6f);
                                const float u = (py - f.y0) / fh;
                                c = 0.025f + glow + 0.06f * smooth(0.55f, 1.0f, u);
                                c *= smooth(0.0f, 0.9f, -fd) * 0.5f + 0.5f; // a dark seam around the face
                            }
                            acc[0] += c, acc[1] += c, acc[2] += c * 1.06f, acc[3] += 1.0f;
                        }
                    float *p = img.at(x, y);
                    const float a = acc[3] / (S * S);
                    for (int ch = 0; ch < 3; ++ch)
                        p[ch] = std::min(1.0f, acc[ch] / (S * S)); // premultiplied: the sum over covered samples
                    p[3] = a;
                }
            return img;
        }

        // The key cap for a PS2 button: the first key bound to it, lettered in the button's colour on the face.
        Img keyCap(int bit, int w, int h)
        {
            Img img = cap(w, h);
            const Img label = text(ps2host::input::keyLabel(ps2x_button_key(bit)));
            if (label.w <= 2)
                return img;
            const Face f = faceOf(w, h);
            const float fw = f.x1 - f.x0, fh = f.y1 - f.y0;
            // Capitals (29 of the glyph's 38 rows) 80% as tall as the face (92% on a small cap); long labels narrowed
            // to 62%, then smaller.
            float sy = fh * (h < 20 ? 0.92f : 0.8f) / 29.0f, sx = sy;
            const float maxW = fw * 0.96f;
            if (label.w * sx > maxW)
            {
                sx = maxW / label.w;
                sy = std::min(sy, sx / 0.62f);
            }
            Img l = resize(label, std::max(1, static_cast<int>(std::lround(label.w * sx))),
                           std::max(1, static_cast<int>(std::lround(kGlyphH * sy))));
            const Rgb c = buttonColour(bit);
            for (size_t i = 0; i < l.px.size(); i += 4)
            {
                l.px[i] *= c.r;
                l.px[i + 1] *= c.g;
                l.px[i + 2] *= c.b;
            }
            const float cx = (f.x0 + f.x1) * 0.5f, cy = (f.y0 + f.y1) * 0.5f;
            over(img, l, static_cast<int>(std::lround(cx - l.w * 0.5f)), static_cast<int>(std::lround(cy - 18.0f * sy)));
            return img;
        }

        // Source-over into a texture (RGBA, PS2 alpha 0..128), top left at (x0, y0).
        void blit(uint32_t *tex, const Img &s, int x0, int y0)
        {
            for (int y = 0; y < s.h; ++y)
                for (int x = 0; x < s.w; ++x)
                {
                    const int tx = x0 + x, ty = y0 + y;
                    if (tx < 0 || ty < 0 || tx >= 512 || ty >= 256)
                        continue;
                    const float *sp = s.at(x, y);
                    if (sp[3] <= 0.0f)
                        continue;
                    uint32_t &t = tex[ty * 512 + tx];
                    const float da = std::min(128u, t >> 24) / 128.0f;
                    const float d[3] = {(t & 0xFFu) / 255.0f * da, ((t >> 8) & 0xFFu) / 255.0f * da,
                                        ((t >> 16) & 0xFFu) / 255.0f * da};
                    const float oa = sp[3] + da * (1.0f - sp[3]);
                    uint32_t out = static_cast<uint32_t>(std::lround(oa * 128.0f)) << 24;
                    for (int c = 0; c < 3; ++c)
                    {
                        const float v = oa > 0 ? (sp[c] + d[c] * (1.0f - sp[3])) / oa : 0.0f;
                        out |= static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)) << (8 * c);
                    }
                    t = out;
                }
        }

        void drawCentred(uint32_t *tex, int bit, int w, int h, float cx, float cy)
        {
            blit(tex, keyCap(bit, w, h), static_cast<int>(std::lround(cx - w * 0.5f)), static_cast<int>(std::lround(cy - h * 0.5f)));
        }

        // The menu font's four prompt buttons (square, triangle, circle, cross; rows 122..159): key caps.
        void drawFont(uint32_t *tex)
        {
            struct Cell
            {
                int x0, x1, bit;
            };
            for (const Cell &c : {Cell{72, 109, kSquare}, Cell{110, 145, kTriangle}, Cell{146, 182, kCircle}, Cell{183, 219, kCross}})
            {
                for (int y = 122; y < 160; ++y)
                    std::memset(&tex[y * 512 + c.x0], 0, static_cast<size_t>(c.x1 - c.x0 + 1) * 4u);
                drawCentred(tex, c.bit, c.x1 - c.x0 - 1, 32, (c.x0 + c.x1 + 1) * 0.5f, 141.0f);
            }
        }

        // Options > Controller Options: key caps over the button list, the pad picture's face buttons and the
        // shoulder / stick labels' "L2" ("L2 button" -> [Q] button).
        void drawControllerOptions(uint32_t *tex)
        {
            struct At
            {
                int bit;
                float cx, cy;
            };
            for (const At &a : {At{kTriangle, 377, 131}, At{kCircle, 377, 160}, At{kCross, 377, 183}, At{kSquare, 377, 211}})
                drawCentred(tex, a.bit, 30, 30, a.cx, a.cy);
            for (const At &a : {At{kTriangle, 313.5f, 132}, At{kSquare, 287, 151}, At{kCircle, 334, 153}, At{kCross, 307, 169}})
                drawCentred(tex, a.bit, 17, 16, a.cx, a.cy);
            for (const ShoulderLabel &l : kShoulderLabels)
            {
                if (ps2x_button_key(l.bit) == 0)
                    continue; // no key on it: the label stays as it is
                const int x0 = l.x0 - 3, x1 = l.next - 3, y0 = l.y0 - 4, y1 = l.y1 + 3;
                blit(tex, keyCap(l.bit, x1 - x0 + 1, y1 - y0 + 1), x0, y0);
            }
        }
    }

    int state()
    {
        t_state = ps2x_keyboard_prompts() ? (g_fontReady.load(std::memory_order_acquire) ? 2 : 1) : 0;
        return t_state;
    }

    bool apply(uint64_t hash, uint32_t *pixels)
    {
        if (hash != kFontPage && hash != kControllerOptions)
            return false;
        std::lock_guard lock(g_fontMutex);
        if (hash == kFontPage)
        {
            g_font.assign(pixels, pixels + 512 * 256);
            g_fontReady.store(true, std::memory_order_release);
            if (t_state == 0)
                return false;
            drawFont(pixels);
            return true;
        }
        if (t_state != 2 || g_font.empty())
            return false;
        drawControllerOptions(pixels);
        return true;
    }
}
