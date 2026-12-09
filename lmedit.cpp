// lmedit.cpp - a small WYSIWYG editor for Linux Magazine article markup.
//
// The article format is plain ISO Latin 1 text with paragraph tags (@L:,
// @ZT:, @KT: ...) and inline tags (<I>..<I>, <C>..<C> ...). This editor
// shows the article roughly as it will look and writes the tags for you.
//
// Build:  make            (needs SDL2, SDL2_ttf, SDL2_image, fontconfig's fc-match)
// Run:    ./lmedit [article.txt]
// Press F1 in the editor for the keyboard shortcuts.
//
// Test helpers (no window needed):
//   ./lmedit --roundtrip in.txt out.txt         load and save again
//   ./lmedit --screenshot in.txt out.png [scroll] [width height]

#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <SDL2/SDL_ttf.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "lmedit_icon.h"

using u32 = std::u32string;

// ---------------------------------------------------------------------------
// Document model

enum BT {
    B_TOPIC, B_TITLE, B_TEASER, B_AUTHOR, B_SUBTITLE, B_BODY, B_CAPTION, B_IMAGE,
    B_LISTING, B_TABLE, B_BOXTITLE, B_TABLETITLE, B_INFOTITLE, B_BOXEND, B_INFOEND,
    B_COUNT
};
enum { S_ITALIC = 1, S_BOLD = 2, S_CODE = 4, S_URL = 8 };
enum Fam { SERIF, SANS, MONO };
enum { C_NONE, C_BOX, C_INFO, C_TABLE };

struct Ch { char32_t c; uint8_t s; };
using Text = std::vector<Ch>;
struct Block { BT type; Text text; };

struct BInfo {
    const char* name;
    const char* tag;
    Fam fam; int var; int size;   // var: 0 regular, 1 italic, 2 bold, 3 bold italic
    bool multiline;               // Enter adds a line inside the block (listings, tables)
    bool hasText;                 // false for the end-of-box markers
    bool markup;                  // inline <I> <B> <C> <U> allowed
    SDL_Color color;
    int before, after;            // spacing in pixels at zoom 1
};

static const BInfo BI[B_COUNT] = {
    {"Topic",       "D",  SANS,  2, 13, false, true,  true,  {176, 48, 32, 255},  0,  4},
    {"Title",       "T",  SANS,  2, 30, false, true,  true,  { 17, 17, 17, 255},  2, 10},
    {"Teaser",      "V",  SERIF, 2, 17, false, true,  true,  { 40, 40, 40, 255},  0,  8},
    {"Author",      "A",  SANS,  1, 14, false, true,  true,  { 90, 90, 90, 255},  0, 18},
    {"Subtitle",    "ZT", SANS,  2, 20, false, true,  true,  { 29, 79,145, 255}, 14,  6},
    {"Body",        "L",  SERIF, 0, 17, false, true,  true,  { 17, 17, 17, 255},  0,  9},
    {"Caption",     "B",  SANS,  1, 14, false, true,  true,  { 50, 50, 50, 255},  2, 16},
    {"Image",       "Bi", SANS,  0, 12, false, true,  false, {110,110,110, 255}, 10,  4},
    {"Code block",  "LI", MONO,  0, 14, true,  true,  false, { 32, 32, 32, 255},  2, 10},
    {"Table",       "TL", SANS,  0, 15, true,  true,  true,  { 17, 17, 17, 255},  0, 10},
    {"Box title",   "KT", SANS,  2, 17, false, true,  true,  { 20, 40, 70, 255}, 16,  6},
    {"Table title", "TT", SANS,  2, 16, false, true,  true,  { 30, 70, 30, 255}, 12,  6},
    {"Info title",  "IT", SANS,  2, 17, false, true,  true,  { 90, 70,  0, 255}, 16,  6},
    {"Box end",     "KE", SANS,  0, 11, false, false, false, {120,130,150, 255},  0, 16},
    {"Info end",    "IE", SANS,  0, 11, false, false, false, {150,130, 80, 255},  0, 16},
};
static bool isMulti(BT t) { return BI[t].multiline; }

struct Pos {
    int b = 0, i = 0;
    bool operator==(const Pos& o) const { return b == o.b && i == o.i; }
    bool operator!=(const Pos& o) const { return !(*this == o); }
};
static bool lessPos(Pos a, Pos b) { return a.b < b.b || (a.b == b.b && a.i < b.i); }

// ---------------------------------------------------------------------------
// Text helpers

static bool decodeUtf8(const std::string& in, u32& out) {
    out.clear();
    size_t i = 0, n = in.size();
    while (i < n) {
        unsigned char c = in[i];
        char32_t cp; int extra;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else return false;
        for (int k = 1; k <= extra; k++) {
            if (i + k >= n) return false;
            unsigned char d = in[i + k];
            if ((d & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (d & 0x3F);
        }
        if (extra == 1 && cp < 0x80) return false;
        out += cp;
        i += extra + 1;
    }
    return true;
}

static std::string toUtf8(const u32& s) {
    std::string o;
    for (char32_t c : s) {
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) { o += (char)(0xC0 | (c >> 6)); o += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) {
            o += (char)(0xE0 | (c >> 12)); o += (char)(0x80 | ((c >> 6) & 0x3F));
            o += (char)(0x80 | (c & 0x3F));
        } else {
            o += (char)(0xF0 | (c >> 18)); o += (char)(0x80 | ((c >> 12) & 0x3F));
            o += (char)(0x80 | ((c >> 6) & 0x3F)); o += (char)(0x80 | (c & 0x3F));
        }
    }
    return o;
}

static u32 fromUtf8Loose(const std::string& s) {
    u32 o;
    if (decodeUtf8(s, o)) return o;
    o.clear();
    for (unsigned char c : s) o += (char32_t)c;   // fall back to Latin 1
    return o;
}

// Map characters that ISO Latin 1 can't hold to plain equivalents.
static int g_replaced = 0;
static u32 toLatin1Safe(const u32& in) {
    u32 o;
    for (char32_t c : in) {
        if (c == U'\r') continue;
        if (c <= 0xFF) { o += c; continue; }
        switch (c) {
            case 0x2018: case 0x2019: case 0x201A: case 0x201B: case 0x2032: o += U'\''; break;
            case 0x201C: case 0x201D: case 0x201E: case 0x2033: o += U'"'; break;
            case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: o += U'-'; break;
            case 0x2026: o += U"..."; break;
            case 0x2022: o += U'*'; break;
            case 0x2192: o += U"->"; break;
            case 0x2190: o += U"<-"; break;
            case 0x2009: case 0x200A: case 0x202F: case 0x2002: case 0x2003: o += U' '; break;
            case 0x200B: case 0xFEFF: break;
            default: o += U'?'; g_replaced++; break;
        }
    }
    return o;
}

static u32 plainOf(const Text& t) { u32 s; for (auto& g : t) s += g.c; return s; }
static Text textOf(const u32& s, uint8_t st = 0) { Text t; for (char32_t c : s) t.push_back({c, st}); return t; }
static bool isAlpha(char32_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c <= 0xFF && c != 0xD7 && c != 0xF7); }
static bool isDigit(char32_t c) { return c >= '0' && c <= '9'; }
static bool isSpace(char32_t c) { return c == U' ' || c == U'\t' || c == U'\n'; }

// ---------------------------------------------------------------------------
// Reading and writing the markup

static Text parseInline(const u32& s, bool markup) {
    Text t; uint8_t st = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if (markup && s[i] == U'<' && i + 2 < s.size() && s[i + 2] == U'>') {
            char32_t m = s[i + 1];
            uint8_t bit = m == U'C' ? S_CODE : m == U'I' ? S_ITALIC : m == U'B' ? S_BOLD : m == U'U' ? S_URL : 0;
            if (bit) { st ^= bit; i += 2; continue; }
        }
        t.push_back({s[i], st});
    }
    return t;
}

static u32 serInline(const Text& t, bool markup) {
    static const uint8_t order[4] = {S_URL, S_BOLD, S_ITALIC, S_CODE};
    static const char32_t tagc[4] = {U'U', U'B', U'I', U'C'};
    u32 o; uint8_t st = 0;
    auto emit = [&](int k) { o += U'<'; o += tagc[k]; o += U'>'; };
    for (const Ch& g : t) {
        uint8_t s = markup ? g.s : 0;
        if (s != st) {
            for (int k = 3; k >= 0; k--) if ((st & order[k]) && !(s & order[k])) emit(k);
            for (int k = 0; k < 4; k++) if (!(st & order[k]) && (s & order[k])) emit(k);
            st = s;
        }
        o += g.c;
    }
    for (int k = 3; k >= 0; k--) if (st & order[k]) emit(k);
    return o;
}

static bool matchTag(const u32& line, u32& tag, u32& rest) {
    if (line.size() < 3 || line[0] != U'@') return false;
    size_t j = 1;
    while (j < line.size() && j < 4 && ((line[j] >= 'A' && line[j] <= 'Z') || (line[j] >= 'a' && line[j] <= 'z'))) j++;
    if (j > 1 && j < line.size() && line[j] == U':') {
        tag = line.substr(1, j - 1);
        rest = line.substr(j + 1);
        return true;
    }
    return false;
}

static bool isBlankLine(const u32& s) {
    for (char32_t c : s) if (!isSpace(c)) return false;
    return true;
}

static std::vector<Block> parseDoc(const u32& all) {
    struct Raw { BT t; u32 s; };
    std::vector<Raw> R;
    std::vector<u32> lines;
    { u32 cur; for (char32_t c : all) { if (c == U'\n') { lines.push_back(cur); cur.clear(); } else if (c != U'\r') cur += c; }
      if (!cur.empty()) lines.push_back(cur); }

    BT paraType = B_BODY;
    bool inPara = false, listMode = false;
    auto trimList = [&]() {
        if (!listMode || R.empty()) return;
        u32& s = R.back().s;
        for (;;) {
            size_t nl = s.rfind(U'\n');
            if (nl == u32::npos) break;
            if (isBlankLine(s.substr(nl + 1))) s.erase(nl); else break;
        }
    };
    for (const u32& line : lines) {
        u32 tag, rest;
        if (matchTag(line, tag, rest)) {
            static const std::map<u32, BT> tags = {
                {U"D", B_TOPIC}, {U"T", B_TITLE}, {U"V", B_TEASER}, {U"A", B_AUTHOR},
                {U"ZT", B_SUBTITLE}, {U"L", B_BODY}, {U"KL", B_BODY}, {U"IL", B_BODY},
                {U"B", B_CAPTION}, {U"Bi", B_IMAGE}, {U"LI", B_LISTING}, {U"TL", B_TABLE},
                {U"KT", B_BOXTITLE}, {U"TT", B_TABLETITLE}, {U"IT", B_INFOTITLE},
                {U"KE", B_BOXEND}, {U"IE", B_INFOEND}};
            auto it = tags.find(tag);
            if (it != tags.end()) {
                trimList();
                listMode = false; inPara = false;
                BT t = it->second;
                switch (t) {
                    case B_LISTING: case B_TABLE:
                        R.push_back({t, rest}); listMode = true; break;
                    case B_IMAGE:
                        R.push_back({t, rest}); paraType = B_BODY; break;
                    case B_BOXEND: case B_INFOEND:
                        R.push_back({t, U""}); paraType = B_BODY; break;
                    case B_BOXTITLE: case B_TABLETITLE: case B_INFOTITLE:
                        R.push_back({t, rest}); paraType = B_BODY; inPara = true; break;
                    default:
                        R.push_back({t, rest}); paraType = t; inPara = true; break;
                }
                continue;
            }
        }
        if (listMode) { R.back().s += U'\n'; R.back().s += line; }
        else if (isBlankLine(line)) inPara = false;
        else if (inPara) {
            u32& s = R.back().s;
            if (!s.empty() && s.back() != U' ') s += U' ';
            s += line;
        } else { R.push_back({paraType, line}); inPara = true; }
    }
    trimList();

    std::vector<Block> doc;
    for (auto& r : R) doc.push_back({r.t, parseInline(r.s, BI[r.t].markup)});
    return doc;
}

static std::vector<int> computeCtxFor(const std::vector<Block>& d) {
    std::vector<int> cv(d.size(), C_NONE);
    int st = C_NONE;
    for (size_t k = 0; k < d.size(); k++) {
        BT t = d[k].type;
        if (st == C_TABLE && t != B_TABLE) st = C_NONE;
        if (t == B_BOXTITLE) st = C_BOX;
        else if (t == B_INFOTITLE) st = C_INFO;
        else if (t == B_TABLETITLE) st = C_TABLE;
        cv[k] = st;
        if (t == B_BOXEND && st == C_BOX) st = C_NONE;
        if (t == B_INFOEND && st == C_INFO) st = C_NONE;
    }
    return cv;
}

static std::string tagOf(const Block& b, int ctx) {
    if (b.type == B_BODY) return ctx == C_BOX ? "KL" : ctx == C_INFO ? "IL" : "L";
    return BI[b.type].tag;
}

static u32 serializeDoc(const std::vector<Block>& d) {
    std::vector<int> cv = computeCtxFor(d);
    u32 out;
    std::string prevTag;
    BT prevType = B_COUNT;
    bool first = true;
    for (size_t k = 0; k < d.size(); k++) {
        const Block& b = d[k];
        if (b.text.empty() && (b.type == B_BODY || b.type == B_TOPIC || b.type == B_TITLE || b.type == B_TEASER ||
                               b.type == B_AUTHOR || b.type == B_SUBTITLE || b.type == B_CAPTION)) continue;
        std::string tag = tagOf(b, cv[k]);
        u32 body = (b.type == B_IMAGE || b.type == B_LISTING) ? plainOf(b.text) : serInline(b.text, BI[b.type].markup);
        if ((tag == "L" || tag == "KL") && tag == prevTag) {
            out += U"\n"; out += body; out += U"\n";
        } else {
            bool blank = b.type == B_TEASER || b.type == B_IMAGE || b.type == B_SUBTITLE ||
                         b.type == B_BOXTITLE || b.type == B_TABLETITLE || b.type == B_INFOTITLE ||
                         (b.type == B_BODY && prevType == B_AUTHOR);
            if (!first && blank) out += U"\n";
            out += U"@"; for (char c : tag) out += (char32_t)c; out += U":";
            out += body; out += U"\n";
        }
        prevTag = tag; prevType = b.type; first = false;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Editor state

static SDL_Window* win = nullptr;
static SDL_Renderer* ren = nullptr;
static int winW = 1150, winH = 900;
static float zoom = 1.0f;
static int tbH = 40;
static const int TB_ROW = 30;
static const int SB_H = 26;
static int colX = 100, colW = 720;

static std::vector<Block> doc;
static std::vector<int> ctxv;
static Pos cur, anc;
static int stickyX = -1;
static int scrollY = 0, docH = 0;
static bool layoutDirty = true, modified = false, running = true, showHelp = false, dragging = false;
static std::string filePath;
static std::string message; static Uint32 messageTime = 0;
static int pendingStyle = -1; static Pos pendingPos;

// Find bar, docked above the status bar while it is open.
static bool findOn = false;
static const int FB_H = 36;
static int botH() { return SB_H + (findOn ? FB_H : 0); }

static void setMsg(const std::string& m) { message = m; messageTime = SDL_GetTicks(); }

// ---------------------------------------------------------------------------
// Fonts and glyphs

static std::string fontFile[3][4];
static std::map<long long, int> fontIdx;
static std::vector<TTF_Font*> fontList;

static std::string runCmd(const std::string& cmd, int* status = nullptr) {
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) { if (status) *status = -1; return out; }
    char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int st = pclose(p);
    if (status) *status = st;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

static bool fileExists(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode); }

static void findFonts() {
    static const char* fams[3] = {"Times New Roman", "Arial", "Courier New"};
    static const char* styles[4] = {"Regular", "Italic", "Bold", "Bold Italic"};
    static const char* fallback[3][4] = {
        {"/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf", "/usr/share/fonts/truetype/liberation/LiberationSerif-Italic.ttf",
         "/usr/share/fonts/truetype/liberation/LiberationSerif-Bold.ttf", "/usr/share/fonts/truetype/liberation/LiberationSerif-BoldItalic.ttf"},
        {"/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-Italic.ttf",
         "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf", "/usr/share/fonts/truetype/liberation/LiberationSans-BoldItalic.ttf"},
        {"/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf", "/usr/share/fonts/truetype/liberation/LiberationMono-Italic.ttf",
         "/usr/share/fonts/truetype/liberation/LiberationMono-Bold.ttf", "/usr/share/fonts/truetype/liberation/LiberationMono-BoldItalic.ttf"}};
    for (int f = 0; f < 3; f++)
        for (int v = 0; v < 4; v++) {
            std::string p = runCmd(std::string("fc-match -f '%{file}' '") + fams[f] + ":style=" + styles[v] + "' 2>/dev/null");
            if (p.empty() || !fileExists(p)) p = fallback[f][v];
            fontFile[f][v] = p;
        }
}

static int getFont(int fam, int var, int px) {
    long long key = ((long long)fam << 40) | ((long long)var << 32) | (unsigned)px;
    auto it = fontIdx.find(key);
    if (it != fontIdx.end()) return it->second;
    TTF_Font* f = TTF_OpenFont(fontFile[fam][var].c_str(), px);
    if (!f) f = TTF_OpenFont(fontFile[fam][0].c_str(), px);
    if (!f) f = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", px);
    if (!f) { fprintf(stderr, "lmedit: cannot open any font (%s)\n", TTF_GetError()); exit(1); }
    TTF_SetFontKerning(f, 0);
    TTF_SetFontHinting(f, TTF_HINTING_LIGHT);
    int id = (int)fontList.size();
    fontList.push_back(f);
    fontIdx[key] = id;
    return id;
}

static std::unordered_map<uint64_t, int> advC;
static int adv(int fid, char32_t c) {
    uint64_t k = ((uint64_t)fid << 32) | c;
    auto it = advC.find(k);
    if (it != advC.end()) return it->second;
    TTF_Font* f = fontList[fid];
    int minx, maxx, miny, maxy, a = 0;
    if (!TTF_GlyphIsProvided32(f, c) || TTF_GlyphMetrics32(f, c, &minx, &maxx, &miny, &maxy, &a) != 0)
        TTF_GlyphMetrics32(f, '?', &minx, &maxx, &miny, &maxy, &a);
    advC[k] = a;
    return a;
}

// ox: SDL_ttf crops a glyph's surface at its leftmost ink, so a glyph that
// reaches left of its origin (italic f, p, j...) has to be drawn that far left.
struct GTex { SDL_Texture* t = nullptr; int w = 0, h = 0, ox = 0; };
static std::unordered_map<uint64_t, GTex> glyphC;
static void drawGlyph(int fid, char32_t c, int x, int y, SDL_Color col) {
    if (c == U' ' || c == U'\t' || c == U'\n' || c == 0xA0) return;
    uint64_t k = ((uint64_t)fid << 32) | c;
    auto it = glyphC.find(k);
    if (it == glyphC.end()) {
        GTex g;
        TTF_Font* f = fontList[fid];
        char32_t cc = TTF_GlyphIsProvided32(f, c) ? c : U'?';
        SDL_Surface* s = TTF_RenderGlyph32_Blended(f, cc, SDL_Color{255, 255, 255, 255});
        if (s) {
            g.t = SDL_CreateTextureFromSurface(ren, s);
            g.w = s->w; g.h = s->h;
            SDL_FreeSurface(s);
            int minx, maxx, miny, maxy, a;
            if (TTF_GlyphMetrics32(f, cc, &minx, &maxx, &miny, &maxy, &a) == 0) g.ox = std::min(0, minx);
        }
        it = glyphC.emplace(k, g).first;
    }
    if (!it->second.t) return;
    SDL_SetTextureColorMod(it->second.t, col.r, col.g, col.b);
    SDL_SetTextureAlphaMod(it->second.t, col.a);
    SDL_Rect d{x + it->second.ox, y, it->second.w, it->second.h};
    SDL_RenderCopy(ren, it->second.t, nullptr, &d);
}

static int strW(int fid, const u32& s) { int w = 0; for (char32_t c : s) w += adv(fid, c); return w; }
static int drawStr(int fid, const u32& s, int x, int y, SDL_Color col) {
    for (char32_t c : s) { drawGlyph(fid, c, x, y, col); x += adv(fid, c); }
    return x;
}
static u32 U(const std::string& s) { return fromUtf8Loose(s); }

static void fillRect(int x, int y, int w, int h, SDL_Color c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_Rect r{x, y, w, h};
    SDL_RenderFillRect(ren, &r);
}
static void drawRect(int x, int y, int w, int h, SDL_Color c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_Rect r{x, y, w, h};
    SDL_RenderDrawRect(ren, &r);
}

static int fpx(double size) { return std::max(6, (int)lround(size * zoom)); }  // font pixel size
static int sp(double v) { return (int)lround(v * zoom); }                    // spacing

struct BaseF { int fam, var; double size; };
static BaseF baseFont(const Block& b, int ctx) {
    const BInfo& I = BI[b.type];
    BaseF f{I.fam, I.var, (double)I.size};
    if (b.type == B_BODY && ctx == C_BOX) f = {SANS, 0, 15};
    if (b.type == B_BODY && ctx == C_INFO) f = {SANS, 0, 14};
    return f;
}
static int charFont(const BaseF& bf, uint8_t s) {
    int fam = bf.fam, var = bf.var; double size = bf.size;
    if (s & S_CODE) { fam = MONO; size *= 0.92; }
    if (s & S_ITALIC) var |= 1;
    if (s & S_BOLD) var |= 2;
    return getFont(fam, var, fpx(size));
}

// ---------------------------------------------------------------------------
// Images

struct Img { SDL_Texture* t = nullptr; int w = 0, h = 0; bool tried = false; };
static std::map<std::string, Img> imgC;

static std::string docDir() {
    std::string base;
    if (filePath.empty()) { char b[4096]; base = getcwd(b, sizeof b) ? b : "."; return base; }
    size_t sl = filePath.rfind('/');
    if (sl == std::string::npos) { char b[4096]; return getcwd(b, sizeof b) ? b : "."; }
    return sl == 0 ? "/" : filePath.substr(0, sl);
}
static std::string imagePath(const std::string& name) { return name.empty() || name[0] == '/' ? name : docDir() + "/" + name; }

static Img* getImage(const std::string& name) {
    if (name.empty()) return nullptr;
    std::string p = imagePath(name);
    Img& im = imgC[p];
    if (!im.tried) {
        im.tried = true;
        SDL_Surface* s = IMG_Load(p.c_str());
        if (s) {
            im.w = s->w; im.h = s->h;
            SDL_Surface* c = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ARGB8888, 0);
            SDL_FreeSurface(s);
            if (c && c->w > 2048) {
                int nw = 2048, nh = std::max(1, c->h * 2048 / c->w);
                SDL_Surface* d = SDL_CreateRGBSurfaceWithFormat(0, nw, nh, 32, SDL_PIXELFORMAT_ARGB8888);
                SDL_SetSurfaceBlendMode(c, SDL_BLENDMODE_NONE);
                SDL_BlitScaled(c, nullptr, d, nullptr);
                SDL_FreeSurface(c);
                c = d;
            }
            if (c) { im.t = SDL_CreateTextureFromSurface(ren, c); SDL_FreeSurface(c); }
        }
    }
    return im.t ? &im : nullptr;
}

// ---------------------------------------------------------------------------
// Layout

struct Line { int start, end, y; };
struct Lay {
    int y = 0, h = 0, top = 0;
    int x0 = 0, w = 0, lineH = 0, asc = 0;
    int bgTop = 0, bgBot = 0, codeTop = 0, codeBot = 0;
    int imgY = 0, imgW = 0, imgH = 0;
    std::vector<int> x;
    std::vector<Line> lines;
    BaseF bf{0, 0, 0};
};
static std::vector<Lay> lay;

static void wrapBlock(const Block& B, Lay& L) {
    const Text& t = B.text;
    int n = (int)t.size();
    L.x.assign(n + 1, 0);
    L.lines.clear();
    bool isTable = B.type == B_TABLE;
    std::vector<int> stops;
    if (isTable) {
        std::vector<int> w; int col = 0, cw = 0;
        for (int i = 0; i <= n; i++) {
            char32_t c = i < n ? t[i].c : U'\n';
            if (c == U'\t' || c == U'\n') {
                if ((int)w.size() <= col) w.resize(col + 1, 0);
                w[col] = std::max(w[col], cw);
                cw = 0;
                col = c == U'\t' ? col + 1 : 0;
            } else cw += adv(charFont(L.bf, t[i].s), c);
        }
        stops.push_back(0);
        for (int v : w) stops.push_back(stops.back() + v + sp(20));
    }
    int baseFid = charFont(L.bf, 0);
    int tabW = adv(baseFid, U' ') * 4;
    int start = 0, curx = 0, lastBreak = -1, col = 0;
    auto push = [&](int s, int e) { L.lines.push_back({s, e, (int)L.lines.size() * L.lineH}); };
    for (int i = 0; i < n; i++) {
        char32_t c = t[i].c;
        if (c == U'\n') { L.x[i] = curx; push(start, i); start = i + 1; curx = 0; lastBreak = -1; col = 0; continue; }
        int a;
        if (c == U'\t') {
            if (isTable && col + 1 < (int)stops.size()) a = std::max(4, stops[col + 1] - curx);
            else { a = tabW - (curx % std::max(1, tabW)); if (a < 2) a += tabW; }
            col++;
        } else a = adv(charFont(L.bf, t[i].s), c);
        if (curx + a > L.w && i > start && c != U' ') {
            if (lastBreak > start) {
                int brk = lastBreak;
                push(start, brk);
                int sh = brk < i ? L.x[brk] : curx;
                for (int j = brk; j < i; j++) L.x[j] -= sh;
                curx -= sh;
                start = brk;
            } else { push(start, i); start = i; curx = 0; }
            lastBreak = -1;
        }
        L.x[i] = curx;
        curx += a;
        if (c == U' ') lastBreak = i + 1;
    }
    L.x[n] = curx;
    push(start, n);
}

static void computeToolbar();

// Document map (left panel)
static bool mapOn = true;
static const int MAP_W = 240, MAP_ROW = 24, MAP_HEAD = 32;
static int mapScroll = 0, mapHover = -1;
static int mapW() { return mapOn ? MAP_W : 0; }

static void layoutAll() {
    if (ren) SDL_GetRendererOutputSize(ren, &winW, &winH);
    computeToolbar();
    int left = mapW(), avail = winW - left - 15;   // 15 = scrollbar
    colW = std::min(sp(720), avail - 190);
    if (colW < 240) colW = 240;
    colX = left + std::max(90, (avail - colW) / 2);
    if (doc.empty()) doc.push_back({B_BODY, {}});
    ctxv = computeCtxFor(doc);
    lay.resize(doc.size());
    int y = sp(28);
    for (size_t k = 0; k < doc.size(); k++) {
        Block& B = doc[k];
        Lay& L = lay[k];
        const BInfo& I = BI[B.type];
        int ctx = ctxv[k];
        L.y = y;
        L.bf = baseFont(B, ctx);
        TTF_Font* f = fontList[charFont(L.bf, 0)];
        L.lineH = TTF_FontLineSkip(f);
        L.asc = TTF_FontAscent(f);
        int pad = ctx != C_NONE ? sp(14) : 0;
        int lpad = B.type == B_LISTING ? sp(8) : 0;
        L.x0 = colX + pad + lpad;
        L.w = std::max(60, colW - 2 * pad - 2 * lpad);
        int before = sp(I.before), after = sp(I.after);
        bool isTitle = B.type == B_BOXTITLE || B.type == B_INFOTITLE || B.type == B_TABLETITLE;
        int innerTop = isTitle ? sp(10) : B.type == B_LISTING ? sp(6) : 0;
        int innerBot = B.type == B_LISTING ? sp(6) : 0;
        L.top = y + before + innerTop;
        if (I.hasText) wrapBlock(B, L);
        else { L.x.assign(1, 0); L.lines.assign(1, Line{0, 0, 0}); }
        int textH = I.hasText ? (int)L.lines.size() * L.lineH : sp(16);
        if (!I.hasText) L.lineH = textH;
        int contentH = textH;
        if (B.type == B_IMAGE) {
            Img* im = getImage(toUtf8(plainOf(B.text)));
            if (im) {
                int dw = std::min(L.w, (int)(im->w * zoom));
                int dh = (int)((long long)dw * im->h / std::max(1, im->w));
                int maxH = sp(520);
                if (dh > maxH) { dh = maxH; dw = (int)((long long)dh * im->w / std::max(1, im->h)); }
                L.imgW = dw; L.imgH = dh;
            } else { L.imgW = L.w; L.imgH = sp(80); }
            L.imgY = L.top + textH + sp(4);
            contentH = textH + sp(4) + L.imgH;
        }
        L.h = before + innerTop + contentH + innerBot + after;
        L.bgTop = isTitle ? y + before : y;
        L.bgBot = (B.type == B_BOXEND || B.type == B_INFOEND) ? y + L.h - after : y + L.h;
        L.codeTop = L.top - innerTop;
        L.codeBot = L.top + textH + innerBot;
        y += L.h;
    }
    docH = y + sp(200);
    layoutDirty = false;
}

static int viewH() { return winH - tbH - botH(); }
static void clampScroll() {
    int maxS = std::max(0, docH - viewH());
    scrollY = std::max(0, std::min(scrollY, maxS));
}
static int toScreenY(int dy) { return tbH + dy - scrollY; }

// Vertical scrollbar on the right edge
static const int SCROLL_W = 15;
static bool sbDrag = false, sbHover = false;
static int sbDragOff = 0;
static SDL_Rect sbTrack() { return SDL_Rect{winW - SCROLL_W, tbH, SCROLL_W, std::max(1, viewH())}; }
static bool sbThumb(SDL_Rect& r) {
    int vh = viewH();
    if (docH <= vh) return false;
    SDL_Rect tr = sbTrack();
    int th = std::max(32, (int)((long long)tr.h * vh / docH));
    th = std::min(th, tr.h);
    int maxS = docH - vh;
    int ty = tr.y + (int)((long long)(tr.h - th) * scrollY / std::max(1, maxS));
    r = SDL_Rect{tr.x + 3, ty, SCROLL_W - 6, th};
    return true;
}
static void sbScrollToThumbY(int thumbTop) {
    SDL_Rect tr = sbTrack(), th;
    if (!sbThumb(th)) return;
    int range = tr.h - th.h;
    if (range <= 0) return;
    scrollY = (int)((long long)(thumbTop - tr.y) * (docH - viewH()) / range);
    clampScroll();
}

static int blen(int b) { return (int)doc[b].text.size(); }

static int lineOf(int b, int i) {
    Lay& L = lay[b];
    int nl = (int)L.lines.size();
    for (int k = 0; k < nl; k++) {
        const Line& ln = L.lines[k];
        if (i >= ln.start && (i < ln.end || (i == ln.end && (k == nl - 1 || (ln.end < blen(b) && doc[b].text[ln.end].c == U'\n')))))
            return k;
    }
    return nl - 1;
}

static int indexAtX(int b, int k, int ax) {
    Lay& L = lay[b];
    const Line& ln = L.lines[k];
    int n = blen(b);
    bool lastLine = k == (int)L.lines.size() - 1;
    int last = ln.end;
    if (!lastLine && !(ln.end < n && doc[b].text[ln.end].c == U'\n')) last = std::max(ln.start, ln.end - 1);
    int best = ln.start, bd = INT_MAX;
    for (int i = ln.start; i <= last && i <= n; i++) {
        int d = std::abs(L.x0 + L.x[i] - ax);
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}

static Pos hitTest(int sx, int sy) {
    int dy = sy - tbH + scrollY;
    int b = 0, nb = (int)doc.size();
    while (b < nb - 1 && dy >= lay[b].y + lay[b].h) b++;
    Lay& L = lay[b];
    int k = dy < L.top ? 0 : (dy - L.top) / std::max(1, L.lineH);
    k = std::max(0, std::min(k, (int)L.lines.size() - 1));
    return {b, indexAtX(b, k, sx)};
}

static void ensureVisible() {
    if (layoutDirty || lay.size() != doc.size()) layoutAll();
    Lay& L = lay[cur.b];
    int k = lineOf(cur.b, cur.i);
    int cy = L.top + L.lines[k].y;
    if (cy < scrollY + sp(10)) scrollY = cy - sp(30);
    if (cy + L.lineH > scrollY + viewH() - sp(10)) scrollY = cy + L.lineH - viewH() + sp(30);
    clampScroll();
}

// ---------------------------------------------------------------------------
// Undo

struct Snap { std::vector<Block> d; Pos c, a; };
static std::vector<Snap> undoS, redoS;
enum { EK_NONE, EK_TYPE, EK_BACK, EK_OTHER };
static int lastEdit = EK_NONE;
static Pos lastEditPos;

static void changed() { modified = true; layoutDirty = true; }
static void pushUndo(int kind) {
    if (!((kind == EK_TYPE || kind == EK_BACK) && kind == lastEdit && cur == lastEditPos && cur == anc)) {
        undoS.push_back({doc, cur, anc});
        if (undoS.size() > 120) undoS.erase(undoS.begin());
    }
    redoS.clear();
    lastEdit = kind;
    changed();
}
static void clampCursor() {
    if (doc.empty()) doc.push_back({B_BODY, {}});
    auto fix = [](Pos& p) {
        p.b = std::max(0, std::min(p.b, (int)doc.size() - 1));
        p.i = std::max(0, std::min(p.i, blen(p.b)));
    };
    fix(cur); fix(anc);
}
static void undo() {
    if (undoS.empty()) { setMsg("Nothing to undo"); return; }
    redoS.push_back({doc, cur, anc});
    doc = undoS.back().d; cur = undoS.back().c; anc = undoS.back().a;
    undoS.pop_back();
    lastEdit = EK_NONE; changed(); clampCursor();
}
static void redo() {
    if (redoS.empty()) { setMsg("Nothing to redo"); return; }
    undoS.push_back({doc, cur, anc});
    doc = redoS.back().d; cur = redoS.back().c; anc = redoS.back().a;
    redoS.pop_back();
    lastEdit = EK_NONE; changed(); clampCursor();
}

// ---------------------------------------------------------------------------
// Editing operations

static void sanitizeFor(BT t, Text& x) {
    for (auto& g : x) {
        if (!BI[t].markup) g.s = 0;
        if (!isMulti(t) && g.c == U'\n') g.c = U' ';
        if (t != B_TABLE && t != B_LISTING && g.c == U'\t') g.c = U' ';
    }
}

static bool startsWord(const Text& t, const u32& w) {
    if (t.size() < w.size()) return false;
    for (size_t k = 0; k < w.size(); k++) if (t[k].c != w[k]) return false;
    return true;
}

static bool mergeable(const Block& b) { return BI[b.type].hasText && b.type != B_IMAGE; }

static void ensureTextBlock() {
    if (BI[doc[cur.b].type].hasText) return;
    doc.insert(doc.begin() + cur.b + 1, Block{B_BODY, {}});
    cur = anc = {cur.b + 1, 0};
}

static void deleteSelection() {
    if (cur == anc) return;
    Pos s = lessPos(cur, anc) ? cur : anc, e = lessPos(cur, anc) ? anc : cur;
    if (s.b == e.b) {
        Text& t = doc[s.b].text;
        t.erase(t.begin() + s.i, t.begin() + e.i);
    } else {
        Text tail(doc[e.b].text.begin() + e.i, doc[e.b].text.end());
        doc[s.b].text.resize(s.i);
        if (mergeable(doc[s.b]) && mergeable(doc[e.b])) {
            sanitizeFor(doc[s.b].type, tail);
            doc[s.b].text.insert(doc[s.b].text.end(), tail.begin(), tail.end());
            doc.erase(doc.begin() + s.b + 1, doc.begin() + e.b + 1);
        } else {
            doc[e.b].text = tail;
            doc.erase(doc.begin() + s.b + 1, doc.begin() + e.b);
        }
    }
    cur = anc = s;
    pendingStyle = -1;
}

static BT nextType(BT t) {
    switch (t) {
        case B_TOPIC: return B_TITLE;
        case B_TITLE: return B_TEASER;
        case B_TEASER: return B_AUTHOR;
        case B_TABLETITLE: return B_TABLE;
        default: return B_BODY;
    }
}

static void splitBlock() {
    Block& B = doc[cur.b];
    if (cur.i == (int)B.text.size() && cur.b + 1 < (int)doc.size() && doc[cur.b + 1].text.empty() &&
        doc[cur.b + 1].type == nextType(B.type) && B.type != B_BODY) {
        cur = anc = {cur.b + 1, 0};   // fill in the template's next placeholder
        return;
    }
    Text tail(B.text.begin() + cur.i, B.text.end());
    B.text.resize(cur.i);
    BT nt = tail.empty() ? nextType(B.type) : B.type;
    if (B.type == B_LISTING || B.type == B_TABLE) nt = B.type;
    doc.insert(doc.begin() + cur.b + 1, Block{nt, tail});
    cur = anc = {cur.b + 1, 0};
}

static void insertGlyphs(const Text& t) {
    ensureTextBlock();
    for (const Ch& g : t) {
        Block& B = doc[cur.b];
        if (g.c == U'\n' && !isMulti(B.type)) { splitBlock(); continue; }
        Ch h = g;
        if (!BI[B.type].markup) h.s = 0;
        if (h.c == U'\t' && B.type != B_TABLE && B.type != B_LISTING) h.c = U' ';
        B.text.insert(B.text.begin() + cur.i, h);
        cur.i++;
    }
    anc = cur;
}

static uint8_t typingStyle() {
    if (pendingStyle >= 0 && pendingPos == cur) return (uint8_t)pendingStyle;
    const Block& B = doc[cur.b];
    if (!BI[B.type].markup) return 0;
    if (cur.i > 0 && cur.i <= (int)B.text.size()) return B.text[cur.i - 1].s;
    return 0;
}

static void typeText(const u32& in) {
    u32 s = toLatin1Safe(in);
    if (s.empty()) return;
    uint8_t st = typingStyle();
    bool hadSel = cur != anc;
    pushUndo(hadSel ? EK_OTHER : EK_TYPE);
    deleteSelection();
    insertGlyphs(textOf(s, st));
    if (st) { pendingStyle = st; pendingPos = cur; }
    lastEditPos = cur;
}

static void insertRich(const std::vector<Block>& frag) {
    if (frag.empty()) return;
    ensureTextBlock();
    if (frag.size() == 1) {
        Text t = frag[0].text;
        sanitizeFor(doc[cur.b].type, t);
        if (isMulti(doc[cur.b].type) && !isMulti(frag[0].type)) {}  // keep as is
        insertGlyphs(t);
        return;
    }
    Block& B = doc[cur.b];
    Text tail(B.text.begin() + cur.i, B.text.end());
    B.text.resize(cur.i);
    Text t0 = frag[0].text;
    sanitizeFor(B.type, t0);
    B.text.insert(B.text.end(), t0.begin(), t0.end());
    int at = cur.b + 1;
    for (size_t k = 1; k < frag.size(); k++) {
        Block nb = frag[k];
        if (k + 1 == frag.size()) {
            if (BI[nb.type].hasText) {
                int ci = (int)nb.text.size();
                sanitizeFor(nb.type, tail);
                nb.text.insert(nb.text.end(), tail.begin(), tail.end());
                doc.insert(doc.begin() + at, nb);
                cur = {at, ci};
            } else {
                doc.insert(doc.begin() + at, nb);
                at++;
                doc.insert(doc.begin() + at, Block{B_BODY, tail});
                cur = {at, 0};
            }
        } else doc.insert(doc.begin() + at, nb);
        at++;
    }
    anc = cur;
}

// Insert whole paragraphs (pasted tagged text): split the current paragraph
// at the cursor and put the new blocks in between.
static void insertBlocks(const std::vector<Block>& frag) {
    if (frag.empty()) return;
    ensureTextBlock();
    int b = cur.b;
    Block& B = doc[b];
    Text tail(B.text.begin() + cur.i, B.text.end());
    B.text.resize(cur.i);
    BT tailType = B.type;
    int at = b + 1;
    if (B.text.empty() && mergeable(B)) { doc.erase(doc.begin() + b); at = b; }
    doc.insert(doc.begin() + at, frag.begin(), frag.end());
    int last = at + (int)frag.size() - 1;
    if (!tail.empty()) doc.insert(doc.begin() + last + 1, Block{tailType, tail});
    cur = anc = {last, blen(last)};
}

static bool looksLikeMarkup(const u32& s) {
    size_t i = 0;
    while (i < s.size()) {
        size_t e = s.find(U'\n', i);
        if (e == u32::npos) e = s.size();
        u32 tag, rest;
        if (matchTag(s.substr(i, e - i), tag, rest)) return true;
        i = e + 1;
    }
    return false;
}

static std::vector<Block> richClip;
static std::string plainClip;

static void copySelection() {
    if (cur == anc) return;
    Pos s = lessPos(cur, anc) ? cur : anc, e = lessPos(cur, anc) ? anc : cur;
    std::vector<Block> frag;
    u32 plain;
    for (int b = s.b; b <= e.b; b++) {
        int a = b == s.b ? s.i : 0, z = b == e.b ? e.i : blen(b);
        Block nb{doc[b].type, Text(doc[b].text.begin() + a, doc[b].text.begin() + z)};
        frag.push_back(nb);
        if (b > s.b) plain += U"\n\n";
        plain += plainOf(nb.text);
    }
    richClip = frag;
    plainClip = toUtf8(plain);
    SDL_SetClipboardText(plainClip.c_str());
}

static void paste() {
    char* c = SDL_GetClipboardText();
    std::string s = c ? c : "";
    if (c) SDL_free(c);
    if (s.empty()) return;
    pushUndo(EK_OTHER);
    deleteSelection();
    if (s == plainClip && !richClip.empty()) { insertRich(richClip); return; }
    u32 u = toLatin1Safe(fromUtf8Loose(s));
    if (looksLikeMarkup(u)) { insertBlocks(parseDoc(u)); return; }
    ensureTextBlock();
    if (isMulti(doc[cur.b].type)) { insertGlyphs(textOf(u)); return; }
    // Plain prose: blank lines separate paragraphs, single newlines are spaces.
    std::vector<Block> frag;
    u32 para;
    size_t i = 0;
    bool any = false;
    while (i <= u.size()) {
        size_t e = u.find(U'\n', i);
        if (e == u32::npos) e = u.size();
        u32 line = u.substr(i, e - i);
        if (isBlankLine(line)) {
            if (any) { frag.push_back({B_BODY, textOf(para)}); para.clear(); any = false; }
        } else {
            if (any) para += U' ';
            para += line;
            any = true;
        }
        i = e + 1;
    }
    if (any) frag.push_back({B_BODY, textOf(para)});
    insertRich(frag);
}

static void toggleStyle(uint8_t bit) {
    if (cur == anc) {
        pendingStyle = typingStyle() ^ bit;
        pendingPos = cur;
        return;
    }
    Pos s = lessPos(cur, anc) ? cur : anc, e = lessPos(cur, anc) ? anc : cur;
    bool all = true;
    for (int b = s.b; b <= e.b; b++) {
        if (!BI[doc[b].type].markup) continue;
        int a = b == s.b ? s.i : 0, z = b == e.b ? e.i : blen(b);
        for (int i = a; i < z; i++) if (!(doc[b].text[i].s & bit)) all = false;
    }
    pushUndo(EK_OTHER);
    for (int b = s.b; b <= e.b; b++) {
        if (!BI[doc[b].type].markup) continue;
        int a = b == s.b ? s.i : 0, z = b == e.b ? e.i : blen(b);
        for (int i = a; i < z; i++) {
            if (all) doc[b].text[i].s &= ~bit; else doc[b].text[i].s |= bit;
        }
    }
}

static bool convertible(BT t) {
    return t == B_TOPIC || t == B_TITLE || t == B_TEASER || t == B_AUTHOR || t == B_SUBTITLE ||
           t == B_BODY || t == B_CAPTION || t == B_LISTING || t == B_TABLE;
}

static void setParaType(BT t) {
    int bs = std::min(cur.b, anc.b), be = std::max(cur.b, anc.b);
    pushUndo(EK_OTHER);
    for (int b = be; b >= bs; b--) {
        Block& B = doc[b];
        if (!convertible(B.type) || B.type == t) continue;
        if (isMulti(B.type) && !isMulti(t)) {
            std::vector<Text> pieces(1);
            for (auto& g : B.text) { if (g.c == U'\n') pieces.emplace_back(); else pieces.back().push_back(g); }
            std::vector<Block> nbs;
            for (auto& p : pieces) { Text q = p; sanitizeFor(t, q); nbs.push_back({t, q}); }
            auto mapPos = [&](Pos& p) {
                if (p.b > b) p.b += (int)nbs.size() - 1;
                else if (p.b == b) {
                    int off = 0;
                    for (size_t k = 0; k < pieces.size(); k++) {
                        int len = (int)pieces[k].size();
                        if (p.i <= off + len) { p.b = b + (int)k; p.i -= off; return; }
                        off += len + 1;
                    }
                    p.b = b + (int)pieces.size() - 1; p.i = (int)pieces.back().size();
                }
            };
            mapPos(cur); mapPos(anc);
            doc.erase(doc.begin() + b);
            doc.insert(doc.begin() + b, nbs.begin(), nbs.end());
        } else {
            B.type = t;
            sanitizeFor(t, B.text);
        }
    }
    clampCursor();
}

// Where a new body paragraph goes when leaving block b: after it, or after
// the end of a listing box when b is the code inside one.
static int leaveIndex(int b) {
    std::vector<int> cv = computeCtxFor(doc);
    if (doc[b].type == B_LISTING && cv[b] == C_BOX) {
        int t = b;
        while (t >= 0 && doc[t].type != B_BOXTITLE) t--;
        if (t >= 0 && startsWord(doc[t].text, U"Listing"))
            for (int k = b + 1; k < (int)doc.size(); k++) if (doc[k].type == B_BOXEND) return k + 1;
    }
    return b + 1;
}
static void openBodyAt(int idx) {
    if (idx < (int)doc.size() && doc[idx].type == B_BODY && doc[idx].text.empty()) { cur = anc = {idx, 0}; return; }
    doc.insert(doc.begin() + idx, Block{B_BODY, {}});
    cur = anc = {idx, 0};
}

static void doEnter() {
    {   // Enter at the end of a box or table title jumps into the box
        BT t = doc[cur.b].type;
        if (cur == anc && (t == B_BOXTITLE || t == B_INFOTITLE || t == B_TABLETITLE) &&
            cur.i == blen(cur.b) && cur.b + 1 < (int)doc.size()) {
            BT nt = doc[cur.b + 1].type;
            if (nt == B_BODY || nt == B_LISTING || nt == B_TABLE) { cur = anc = {cur.b + 1, 0}; return; }
        }
    }
    pushUndo(EK_OTHER);
    deleteSelection();
    Block& B = doc[cur.b];
    if (!BI[B.type].hasText || B.type == B_IMAGE) {
        if (B.type == B_IMAGE && cur.b + 1 < (int)doc.size() && doc[cur.b + 1].type == B_CAPTION) {
            cur = anc = {cur.b + 1, blen(cur.b + 1)};
            return;
        }
        doc.insert(doc.begin() + cur.b + 1, Block{B.type == B_IMAGE ? B_CAPTION : B_BODY, {}});
        cur = anc = {cur.b + 1, 0};
        return;
    }
    if (isMulti(B.type)) {
        int n = (int)B.text.size();
        if (cur.i == n && n > 0 && B.text.back().c == U'\n') {
            B.text.pop_back();
            openBodyAt(leaveIndex(cur.b));
        } else insertGlyphs(Text{{U'\n', 0}});
        return;
    }
    splitBlock();
}

static void leaveBlock() {
    pushUndo(EK_OTHER);
    openBodyAt(leaveIndex(cur.b));
}

static void doBackspace() {
    if (cur != anc) { pushUndo(EK_OTHER); deleteSelection(); return; }
    Block& B = doc[cur.b];
    if (cur.i > 0) {
        pushUndo(EK_BACK);
        B.text.erase(B.text.begin() + cur.i - 1);
        cur.i--; anc = cur; lastEditPos = cur;
        return;
    }
    if (!BI[B.type].hasText) {
        pushUndo(EK_OTHER);
        doc.erase(doc.begin() + cur.b);
        if (cur.b > 0) { cur.b--; cur.i = blen(cur.b); } else cur.i = 0;
    } else if (cur.b > 0) {
        Block& P = doc[cur.b - 1];
        if (mergeable(P) && mergeable(B)) {
            pushUndo(EK_OTHER);
            int pl = (int)P.text.size();
            Text t = B.text;
            sanitizeFor(P.type, t);
            P.text.insert(P.text.end(), t.begin(), t.end());
            doc.erase(doc.begin() + cur.b);
            cur = {cur.b - 1, pl};
        } else if (B.text.empty()) {
            pushUndo(EK_OTHER);
            doc.erase(doc.begin() + cur.b);
            cur = {cur.b - 1, blen(cur.b - 1)};
        } else cur = {cur.b - 1, blen(cur.b - 1)};
    } else if (B.type != B_BODY && B.text.empty()) {
        pushUndo(EK_OTHER);
        B.type = B_BODY;
    }
    anc = cur;
    clampCursor();
}

static void doDelete() {
    if (cur != anc) { pushUndo(EK_OTHER); deleteSelection(); return; }
    Block& B = doc[cur.b];
    if (cur.i < (int)B.text.size()) {
        pushUndo(EK_OTHER);
        B.text.erase(B.text.begin() + cur.i);
        return;
    }
    if (!BI[B.type].hasText) {
        pushUndo(EK_OTHER);
        doc.erase(doc.begin() + cur.b);
        cur.i = 0;
    } else if (cur.b + 1 < (int)doc.size()) {
        Block& N = doc[cur.b + 1];
        if (mergeable(N) && mergeable(B)) {
            pushUndo(EK_OTHER);
            Text t = N.text;
            sanitizeFor(B.type, t);
            B.text.insert(B.text.end(), t.begin(), t.end());
            doc.erase(doc.begin() + cur.b + 1);
        } else if (!BI[N.type].hasText) {
            pushUndo(EK_OTHER);
            doc.erase(doc.begin() + cur.b + 1);
        }
    }
    anc = cur;
    clampCursor();
}

// Where to put a new figure, box or table: after the current block, but
// never inside an existing box or table.
static int structInsertIndex() {
    if (layoutDirty) layoutAll();
    int b = cur.b, n = (int)doc.size(), c = ctxv[b];
    if (c == C_BOX) { for (int k = b; k < n; k++) if (doc[k].type == B_BOXEND) return k + 1; return n; }
    if (c == C_INFO) { for (int k = b; k < n; k++) if (doc[k].type == B_INFOEND) return k + 1; return n; }
    if (c == C_TABLE) { int k = b + 1; while (k < n && doc[k].type == B_TABLE) k++; return k; }
    return b + 1;
}

static int countBefore(int idx, std::function<bool(const Block&)> pred) {
    int c = 0;
    for (int k = 0; k < idx && k < (int)doc.size(); k++) if (pred(doc[k])) c++;
    return c;
}


static void insertStructure(std::vector<Block> blocks, int cursorBlock, bool cursorAtEnd = true) {
    pushUndo(EK_OTHER);
    int idx = structInsertIndex();
    // Reuse an empty body paragraph the cursor sits in.
    if (doc[cur.b].type == B_BODY && doc[cur.b].text.empty() && ctxv[cur.b] == C_NONE) {
        idx = cur.b;
        doc.erase(doc.begin() + cur.b);
    }
    doc.insert(doc.begin() + idx, blocks.begin(), blocks.end());
    cur.b = idx + cursorBlock;
    cur.i = cursorAtEnd ? blen(cur.b) : 0;
    anc = cur;
    changed();
}

static void insertFigure(const std::string& file) {
    int idx = structInsertIndex();
    int n = countBefore(idx, [](const Block& b) { return b.type == B_IMAGE; }) + 1;
    insertStructure({{B_IMAGE, textOf(U(file))}, {B_CAPTION, textOf(U("Figure " + std::to_string(n) + ": "))}}, 1);
    setMsg("Figure " + std::to_string(n) + " inserted. Refer to it in the text as \"Figure " + std::to_string(n) + "\".");
}
static void insertListingBox() {
    int idx = structInsertIndex();
    int n = countBefore(idx, [](const Block& b) { return b.type == B_BOXTITLE && startsWord(b.text, U"Listing"); }) + 1;
    insertStructure({{B_BOXTITLE, textOf(U("Listing " + std::to_string(n) + ": "))}, {B_LISTING, {}}, {B_BOXEND, {}}}, 0);
}
static void insertBoxout() {
    insertStructure({{B_BOXTITLE, {}}, {B_BODY, {}}, {B_BOXEND, {}}}, 0);
}
static void insertTable() {
    int idx = structInsertIndex();
    int n = countBefore(idx, [](const Block& b) { return b.type == B_TABLETITLE; }) + 1;
    insertStructure({{B_TABLETITLE, textOf(U("Table " + std::to_string(n) + ": "))},
                     {B_TABLE, textOf(U"Column 1\tColumn 2\nValue\tValue")}}, 0);
    setMsg("Table rows are lines; press Tab between columns.");
}
static void insertInfo() {
    for (auto& b : doc) if (b.type == B_INFOTITLE && plainOf(b.text) == U"Info") { setMsg("There is already an Info box"); return; }
    int nrefs = 0;
    insertStructure({{B_INFOTITLE, textOf(U"Info")}, {B_BODY, textOf(U("[" + std::to_string(nrefs + 1) + "] "))}, {B_INFOEND, {}}}, 1);
}
static void insertAuthorBox() {
    insertStructure({{B_INFOTITLE, textOf(U"The Author")}, {B_BODY, {}}, {B_INFOEND, {}}}, 1);
}

// Renumber "Figure N", "Listing N" and "Table N" in order of appearance,
// fixing the captions and every reference in the text.
static int renumberKind(const u32& word, std::function<bool(const Block&)> isTitle, bool apply, int& dangling, std::string& example) {
    auto numAt = [&](const Text& t, size_t i, size_t& ds, size_t& de, int& num) {
        if (i + word.size() + 1 >= t.size()) return false;
        if (i > 0 && isAlpha(t[i - 1].c)) return false;
        for (size_t k = 0; k < word.size(); k++) if (t[i + k].c != word[k]) return false;
        size_t j = i + word.size();
        if (t[j].c != U' ') return false;
        j++;
        ds = j;
        while (j < t.size() && isDigit(t[j].c)) j++;
        if (j == ds) return false;
        de = j;
        num = 0;
        for (size_t k = ds; k < de; k++) num = num * 10 + (t[k].c - '0');
        return true;
    };
    std::map<int, int> m;
    int cnt = 0;
    for (auto& b : doc) {
        size_t ds, de; int num;
        if (isTitle(b) && numAt(b.text, 0, ds, de, num)) { cnt++; if (!m.count(num)) m[num] = cnt; }
    }
    if (!cnt) return 0;
    auto setNum = [](Text& t, size_t ds, size_t de, int v) {
        uint8_t st = t[ds].s;
        t.erase(t.begin() + ds, t.begin() + de);
        std::string s = std::to_string(v);
        Text d; for (char c : s) d.push_back({(char32_t)c, st});
        t.insert(t.begin() + ds, d.begin(), d.end());
        return ds + d.size();
    };
    int idx = 0;
    for (auto& b : doc) {
        if (b.type == B_LISTING || b.type == B_IMAGE) continue;
        size_t i = 0, ds, de; int num;
        if (isTitle(b) && numAt(b.text, 0, ds, de, num)) { idx++; i = apply ? setNum(b.text, ds, de, idx) : de; }
        for (; i < b.text.size(); i++) {
            if (numAt(b.text, i, ds, de, num)) {
                auto it = m.find(num);
                if (it == m.end()) {
                    if (!dangling++) example = toUtf8(word) + " " + std::to_string(num);
                    i = de - 1;
                } else i = (apply ? setNum(b.text, ds, de, it->second) : de) - 1;
            }
        }
    }
    return cnt;
}

static void renumber() {
    auto isFig = [](const Block& b) { return b.type == B_CAPTION; };
    auto isList = [](const Block& b) { return b.type == B_BOXTITLE; };
    auto isTab = [](const Block& b) { return b.type == B_TABLETITLE; };
    int dangling = 0;
    std::string example;
    // Dry run first: a reference to a number with no caption would end up
    // pointing at the wrong figure after renumbering.
    renumberKind(U"Figure", isFig, false, dangling, example);
    renumberKind(U"Listing", isList, false, dangling, example);
    renumberKind(U"Table", isTab, false, dangling, example);
    if (dangling) {
        setMsg("Not renumbered: " + std::to_string(dangling) + " reference(s) to numbers without a caption, e.g. \"" + example +
               "\". Fix or remove them first.");
        return;
    }
    pushUndo(EK_OTHER);
    int f = renumberKind(U"Figure", isFig, true, dangling, example);
    int l = renumberKind(U"Listing", isList, true, dangling, example);
    int t = renumberKind(U"Table", isTab, true, dangling, example);
    setMsg("Renumbered " + std::to_string(f) + " figures, " + std::to_string(l) + " listings, " + std::to_string(t) + " tables");
}

static int wordCount() {
    int n = 0;
    for (auto& b : doc) {
        if (b.type == B_IMAGE) continue;
        bool in = false;
        for (auto& g : b.text) { bool sp = isSpace(g.c); if (!sp && !in) n++; in = !sp; }
    }
    return n;
}

// ---------------------------------------------------------------------------
// Find and replace

static int findFocus = 0;               // 0 the document, 1 the find field, 2 the replace field
static u32 fField[3];                   // [1] find text, [2] replacement
static int fCaret[3];
static bool fAll[3];                    // whole field selected: typing replaces it
static bool findCase = false, findWord = false;

static char32_t foldCase(char32_t c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7)) return c + 32;
    return c;
}
static bool searchable(const Block& b) { return BI[b.type].hasText && b.type != B_IMAGE; }
static bool wordChar(char32_t c) { return isAlpha(c) || isDigit(c) || c == U'_'; }
static u32 findNeedle() { return toLatin1Safe(fField[1]); }

static bool matchAt(const Text& t, int i, const u32& nd) {
    int n = (int)nd.size();
    if (n == 0 || i + n > (int)t.size()) return false;
    for (int k = 0; k < n; k++) {
        char32_t a = t[i + k].c, b = nd[k];
        if (findCase ? a != b : foldCase(a) != foldCase(b)) return false;
    }
    if (findWord) {
        if (i > 0 && wordChar(t[i - 1].c) && wordChar(nd[0])) return false;
        if (i + n < (int)t.size() && wordChar(t[i + n].c) && wordChar(nd[n - 1])) return false;
    }
    return true;
}

// All matches in document order, as start positions; matches don't overlap.
static std::vector<Pos> findAll() {
    std::vector<Pos> v;
    u32 nd = findNeedle();
    if (nd.empty()) return v;
    for (int b = 0; b < (int)doc.size(); b++) {
        if (!searchable(doc[b])) continue;
        const Text& t = doc[b].text;
        for (int i = 0; i + (int)nd.size() <= (int)t.size(); i++)
            if (matchAt(t, i, nd)) { v.push_back({b, i}); i += (int)nd.size() - 1; }
    }
    return v;
}

// Index of the match that is the current selection, or -1.
static int currentMatch(const std::vector<Pos>& m) {
    if (cur == anc) return -1;
    Pos s = lessPos(cur, anc) ? cur : anc, e = lessPos(cur, anc) ? anc : cur;
    int n = (int)findNeedle().size();
    if (s.b != e.b || e.i - s.i != n) return -1;
    for (int k = 0; k < (int)m.size(); k++) if (m[k] == s) return k;
    return -1;
}

static void selectMatch(Pos p) {
    anc = p;
    cur = {p.b, p.i + (int)findNeedle().size()};
    stickyX = -1; lastEdit = EK_NONE; pendingStyle = -1;
    ensureVisible();
}

// Select the next (dir 1) or previous (dir -1) match. With fromStart the
// search starts at the selection's start, so the selection itself can match
// (used while typing in the find field).
static bool findStep(int dir, bool fromStart = false) {
    if (findNeedle().empty()) return false;
    if (layoutDirty) layoutAll();
    std::vector<Pos> m = findAll();
    if (m.empty()) { setMsg("Not found: " + toUtf8(fField[1])); return false; }
    Pos s = lessPos(cur, anc) ? cur : anc, e = lessPos(cur, anc) ? anc : cur;
    int pick = -1;
    if (dir > 0) {
        Pos from = fromStart ? s : (cur == anc ? cur : (currentMatch(m) >= 0 ? Pos{s.b, s.i + 1} : e));
        for (int k = 0; k < (int)m.size(); k++) if (!lessPos(m[k], from)) { pick = k; break; }
        if (pick < 0) { pick = 0; setMsg("Search wrapped to the beginning"); }
    } else {
        for (int k = (int)m.size() - 1; k >= 0; k--) if (lessPos(m[k], s)) { pick = k; break; }
        if (pick < 0) { pick = (int)m.size() - 1; setMsg("Search wrapped to the end"); }
    }
    selectMatch(m[pick]);
    return true;
}

static Text replacementFor(const Block& b, int at) {
    uint8_t st = BI[b.type].markup && at < (int)b.text.size() ? b.text[at].s : 0;
    Text r = textOf(toLatin1Safe(fField[2]), st);
    sanitizeFor(b.type, r);
    return r;
}

static void replaceOne() {
    if (findNeedle().empty()) return;
    if (layoutDirty) layoutAll();
    std::vector<Pos> m = findAll();
    int k = currentMatch(m);
    if (k < 0) { findStep(1); return; }   // first show what would be replaced
    Pos p = m[k];
    Block& B = doc[p.b];
    Text r = replacementFor(B, p.i);
    pushUndo(EK_OTHER);
    B.text.erase(B.text.begin() + p.i, B.text.begin() + p.i + (int)findNeedle().size());
    B.text.insert(B.text.begin() + p.i, r.begin(), r.end());
    changed();
    layoutAll();
    cur = anc = {p.b, p.i + (int)r.size()};
    if (!findStep(1, true)) ensureVisible();
}

static void replaceAll() {
    std::vector<Pos> m = findAll();
    if (m.empty()) { setMsg("Not found: " + toUtf8(fField[1])); return; }
    pushUndo(EK_OTHER);
    int n = (int)findNeedle().size();
    for (int k = (int)m.size() - 1; k >= 0; k--) {   // back to front keeps earlier positions valid
        Block& B = doc[m[k].b];
        Text r = replacementFor(B, m[k].i);
        B.text.erase(B.text.begin() + m[k].i, B.text.begin() + m[k].i + n);
        B.text.insert(B.text.begin() + m[k].i, r.begin(), r.end());
    }
    changed();
    layoutAll();
    anc = cur = lessPos(cur, anc) ? cur : anc;
    clampCursor();
    ensureVisible();
    setMsg("Replaced " + std::to_string(m.size()) + (m.size() == 1 ? " occurrence" : " occurrences"));
}

// Ctrl+F (field 1) or Ctrl+H (field 2): open the bar; a selection inside one
// paragraph becomes the text to find.
static void openFind(int field) {
    if (findFocus == 0 && cur != anc) {
        Pos s = lessPos(cur, anc) ? cur : anc, e = lessPos(cur, anc) ? anc : cur;
        if (s.b == e.b) {
            u32 t;
            for (int i = s.i; i < e.i; i++) t += doc[s.b].text[i].c;
            if (t.find(U'\n') == u32::npos) fField[1] = t;
        }
    }
    findOn = true;
    findFocus = field;
    for (int f = 1; f <= 2; f++) { fCaret[f] = (int)fField[f].size(); fAll[f] = !fField[f].empty(); }
    layoutDirty = true;
}

static void closeFind() { findOn = false; findFocus = 0; layoutDirty = true; }

static void fieldInsert(const u32& in) {
    u32& t = fField[findFocus];
    int& c = fCaret[findFocus];
    if (fAll[findFocus]) { t.clear(); c = 0; fAll[findFocus] = false; }
    u32 s;
    for (char32_t ch : in) if (ch != U'\n' && ch != U'\r') s += ch == U'\t' ? U' ' : ch;
    t.insert(c, s);
    c += (int)s.size();
    if (findFocus == 1) findStep(1, true);
}

// Keys while a find bar field has the focus; false = not handled here.
static bool fieldKey(SDL_Keycode k, bool ctrl, bool shift) {
    u32& t = fField[findFocus];
    int& c = fCaret[findFocus];
    c = std::max(0, std::min(c, (int)t.size()));
    bool edited = false;
    switch (k) {
        case SDLK_ESCAPE: closeFind(); return true;
        case SDLK_TAB: findFocus = findFocus == 1 ? 2 : 1; fAll[findFocus] = !fField[findFocus].empty(); return true;
        case SDLK_RETURN: case SDLK_KP_ENTER:
            if (findFocus == 2 && ctrl) replaceAll();
            else if (findFocus == 2 && !shift) replaceOne();
            else findStep(shift ? -1 : 1);
            return true;
        case SDLK_UP: findStep(-1); return true;
        case SDLK_DOWN: findStep(1); return true;
        case SDLK_LEFT: if (fAll[findFocus]) c = 0; else if (c > 0) c--; fAll[findFocus] = false; return true;
        case SDLK_RIGHT: if (fAll[findFocus]) c = (int)t.size(); else if (c < (int)t.size()) c++; fAll[findFocus] = false; return true;
        case SDLK_HOME: c = 0; fAll[findFocus] = false; return true;
        case SDLK_END: c = (int)t.size(); fAll[findFocus] = false; return true;
        case SDLK_BACKSPACE:
            if (fAll[findFocus]) { t.clear(); c = 0; }
            else if (ctrl) { t.erase(0, c); c = 0; }
            else if (c > 0) { t.erase(c - 1, 1); c--; }
            fAll[findFocus] = false; edited = true; break;
        case SDLK_DELETE:
            if (fAll[findFocus]) { t.clear(); c = 0; }
            else if (c < (int)t.size()) t.erase(c, 1);
            fAll[findFocus] = false; edited = true; break;
        default:
            if (!ctrl) return SDLK_SPACE <= k && k < 127;   // printable keys arrive as text input
            if (k == SDLK_a) { fAll[findFocus] = !t.empty(); return true; }
            if (k == SDLK_u) { t.clear(); c = 0; fAll[findFocus] = false; edited = true; break; }
            if (k == SDLK_v) {
                if (char* clip = SDL_GetClipboardText()) { fieldInsert(fromUtf8Loose(clip)); SDL_free(clip); }
                return true;
            }
            if (k == SDLK_c && fAll[findFocus]) { SDL_SetClipboardText(toUtf8(t).c_str()); return true; }
            if (k == SDLK_x) {   // never cut from the article while typing here
                if (fAll[findFocus]) { SDL_SetClipboardText(toUtf8(t).c_str()); t.clear(); c = 0; fAll[findFocus] = false; edited = true; break; }
                return true;
            }
            return false;
    }
    if (edited && findFocus == 1 && !t.empty()) findStep(1, true);
    return true;
}

// ---------------------------------------------------------------------------
// Files

static void newTemplate() {
    doc = {{B_TOPIC, {}}, {B_TITLE, {}}, {B_TEASER, {}}, {B_AUTHOR, {}}, {B_BODY, {}}};
}

static void updateTitle() {
    if (!win) return;
    std::string name = filePath.empty() ? "untitled" : filePath.substr(filePath.rfind('/') + 1);
    SDL_SetWindowTitle(win, (name + (modified ? " *" : "") + " - lmedit").c_str());
}

static bool loadFile(const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) { setMsg("Cannot open " + p + ": " + strerror(errno)); return false; }
    std::string bytes;
    char buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
    fclose(f);
    u32 text;
    bool utf8 = decodeUtf8(bytes, text);
    bool ascii = std::all_of(bytes.begin(), bytes.end(), [](char c) { return (unsigned char)c < 0x80; });
    if (!utf8) { text.clear(); for (unsigned char c : bytes) text += (char32_t)c; }
    g_replaced = 0;
    text = toLatin1Safe(text);
    doc = parseDoc(text);
    if (doc.empty()) newTemplate();
    filePath = p;
    if (filePath[0] != '/') { char b[4096]; if (getcwd(b, sizeof b)) filePath = std::string(b) + "/" + filePath; }
    cur = anc = {0, 0};
    undoS.clear(); redoS.clear();
    modified = false; layoutDirty = true; scrollY = 0;
    std::string enc = ascii ? "ASCII" : utf8 ? "UTF-8, will be saved as Latin 1" : "Latin 1";
    setMsg("Opened " + p + " (" + enc + ")" + (g_replaced ? ", " + std::to_string(g_replaced) + " characters replaced by '?'" : ""));
    updateTitle();
    return true;
}

static std::string validate() {
    std::vector<std::string> w;
    bool inBox = false, inInfo = false;
    u32 allText;
    for (size_t k = 0; k < doc.size(); k++) {
        const Block& b = doc[k];
        if (b.type != B_CAPTION && b.type != B_LISTING) { allText += plainOf(b.text); allText += U' '; }
        switch (b.type) {
            case B_BOXTITLE: if (inBox) w.push_back("a box is not closed"); inBox = true; break;
            case B_BOXEND: if (!inBox) w.push_back("box end without a box title"); inBox = false; break;
            case B_INFOTITLE: if (inInfo) w.push_back("an info box is not closed"); inInfo = true; break;
            case B_INFOEND: if (!inInfo) w.push_back("info end without a title"); inInfo = false; break;
            case B_IMAGE: {
                std::string name = toUtf8(plainOf(b.text));
                if (name.empty()) w.push_back("image without a file name");
                else if (!fileExists(imagePath(name))) w.push_back("missing image " + name);
                if (k + 1 >= doc.size() || doc[k + 1].type != B_CAPTION) w.push_back("image " + name + " has no caption");
                break;
            }
            default: break;
        }
    }
    if (inBox) w.push_back("a box is not closed");
    if (inInfo) w.push_back("an info box is not closed");
    for (auto& b : doc) {
        if (b.type != B_CAPTION && b.type != B_BOXTITLE && b.type != B_TABLETITLE) continue;
        u32 t = plainOf(b.text);
        for (const u32& word : {u32(U"Figure "), u32(U"Listing "), u32(U"Table ")}) {
            if (t.compare(0, word.size(), word) != 0) continue;
            size_t j = word.size();
            while (j < t.size() && isDigit(t[j])) j++;
            u32 ref = t.substr(0, j);
            size_t pos = 0; bool found = false;
            while ((pos = allText.find(ref, pos)) != u32::npos) {
                size_t after = pos + ref.size();
                if (after >= allText.size() || !isDigit(allText[after])) { found = true; break; }
                pos = after;
            }
            if (!found) w.push_back(toUtf8(ref) + " is not referenced in the text");
        }
    }
    if (w.empty()) return "";
    std::string s = std::to_string(w.size()) + " warning" + (w.size() > 1 ? "s" : "") + ": ";
    for (size_t k = 0; k < w.size(); k++) { if (k) s += "; "; s += w[k]; }
    return s;
}

static bool saveFile(std::string p) {
    if (p.find('.', p.rfind('/') == std::string::npos ? 0 : p.rfind('/')) == std::string::npos) p += ".txt";
    u32 s = serializeDoc(doc);
    std::string bytes;
    bytes.reserve(s.size());
    for (char32_t c : s) bytes += c <= 0xFF ? (char)(unsigned char)c : '?';
    std::string tmp = p + ".lmedit-tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) { setMsg("Cannot write " + p + ": " + strerror(errno)); return false; }
    bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp.c_str(), p.c_str()) != 0) { setMsg("Cannot write " + p); unlink(tmp.c_str()); return false; }
    if (filePath != p) imgC.clear();
    filePath = p;
    modified = false;
    std::string v = validate();
    setMsg("Saved " + p.substr(p.rfind('/') + 1) + " (Latin 1, " + std::to_string(wordCount()) + " words)" + (v.empty() ? "" : ". " + v));
    updateTitle();
    return true;
}

// ---------------------------------------------------------------------------
// Dialogs

static bool haveZenity = false;
static bool promptOn = false;
static std::string promptLabel, promptText;
static std::function<void(const std::string&)> promptCb;

static std::string shq(const std::string& s) {
    std::string r = "'";
    for (char c : s) { if (c == '\'') r += "'\\''"; else r += c; }
    return r + "'";
}

static void startPrompt(const std::string& label, const std::string& init, std::function<void(const std::string&)> cb) {
    promptOn = true; promptLabel = label; promptText = init; promptCb = cb;
}

enum FD { FD_OPEN, FD_SAVE, FD_IMAGE };
static void askFile(FD kind, std::function<void(const std::string&)> cb) {
    std::string title = kind == FD_OPEN ? "Open article" : kind == FD_SAVE ? "Save article as" : "Insert image";
    std::string start = (kind == FD_SAVE && !filePath.empty()) ? filePath : docDir() + "/";
    if (haveZenity) {
        std::string a = "zenity --file-selection --title=" + shq(title) + " --filename=" + shq(start);
        if (kind == FD_SAVE) a += " --save --confirm-overwrite";
        if (kind == FD_IMAGE) a += " --file-filter=" + shq("Images | *.png *.PNG *.jpg *.jpeg *.gif *.tif *.tiff *.svg *.eps *.pdf");
        else a += " --file-filter=" + shq("Articles | *.txt *.linmag");
        a += " --file-filter=" + shq("All files | *") + " 2>/dev/null";
        int st = 0;
        std::string out = runCmd(a, &st);
        if (st == 0 && !out.empty()) cb(out);
    } else startPrompt(title + ": ", start, cb);
}

static std::string relativeToDoc(const std::string& p) {
    std::string d = docDir() + "/";
    if (p.compare(0, d.size(), d) == 0) return p.substr(d.size());
    return p;
}

// true = go ahead, false = cancel
static bool confirmDiscard() {
    if (!modified) return true;
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Cancel"},
        {0, 1, "Discard"},
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 2, "Save"},
    };
    SDL_MessageBoxData data{SDL_MESSAGEBOX_WARNING, win, "Unsaved changes",
                            "The article has unsaved changes. Save them first?", 3, buttons, nullptr};
    int choice = 0;
    if (SDL_ShowMessageBox(&data, &choice) != 0) return false;
    if (choice == 1) return true;
    if (choice == 2) {
        if (!filePath.empty()) return saveFile(filePath);
        if (haveZenity) { askFile(FD_SAVE, [](const std::string& p) { saveFile(p); }); return !modified; }
        setMsg("Save the article first (Ctrl+Shift+S)");
    }
    return false;
}

// ---------------------------------------------------------------------------
// Commands and toolbar

enum Cmd {
    CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_SAVEAS, CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE,
    CMD_BOLD, CMD_ITALIC, CMD_CODE, CMD_URL,
    CMD_P_BODY, CMD_P_SUB, CMD_P_TITLE, CMD_P_TEASER, CMD_P_TOPIC, CMD_P_AUTHOR, CMD_P_CAPTION, CMD_P_LISTING, CMD_P_TABLE,
    CMD_INS_FIG, CMD_INS_LBOX, CMD_INS_BOX, CMD_INS_TABLE, CMD_INS_INFO, CMD_INS_AUTHOR,
    CMD_RENUMBER, CMD_HELP, CMD_SEP, CMD_STYLE, CMD_MAP, CMD_FIND
};

// Toolbar: standard freedesktop icon names (first one found wins), a text
// label used when no icon theme provides any of them, and the tooltip.
struct TbDef { Cmd cmd; const char* icons; const char* label; const char* tip; };
static const TbDef TB[] = {
    {CMD_NEW,    "document-new",                      "New",   "New article  (Ctrl+N)"},
    {CMD_OPEN,   "document-open",                     "Open",  "Open an article  (Ctrl+O)"},
    {CMD_SAVE,   "document-save",                     "Save",  "Save  (Ctrl+S)"},
    {CMD_SAVEAS, "document-save-as",                  "Save as", "Save as  (Ctrl+Shift+S)"},
    {CMD_SEP, "", "", ""},
    {CMD_UNDO,   "edit-undo",                         "Undo",  "Undo  (Ctrl+Z)"},
    {CMD_REDO,   "edit-redo",                         "Redo",  "Redo  (Ctrl+Y)"},
    {CMD_SEP, "", "", ""},
    {CMD_CUT,    "edit-cut",                          "Cut",   "Cut  (Ctrl+X)"},
    {CMD_COPY,   "edit-copy",                         "Copy",  "Copy  (Ctrl+C)"},
    {CMD_PASTE,  "edit-paste",                        "Paste", "Paste  (Ctrl+V); text with @XX: tags is pasted as formatted paragraphs"},
    {CMD_FIND,   "edit-find-replace|edit-find",       "Find",  "Find and replace  (Ctrl+F, Ctrl+H)"},
    {CMD_SEP, "", "", ""},
    {CMD_STYLE,  "",                                  "",      "Paragraph style  (Ctrl+0 ... Ctrl+8)"},
    {CMD_SEP, "", "", ""},
    {CMD_BOLD,   "format-text-bold",                  "B",     "Bold <B>  (Ctrl+B)"},
    {CMD_ITALIC, "format-text-italic",                "I",     "Italic <I>  (Ctrl+I)"},
    {CMD_CODE,   "format-text-code|code-context",     "Code",  "Code, commands and file names <C>  (Ctrl+E)"},
    {CMD_URL,    "insert-link",                       "URL",   "Web address <U>  (Ctrl+U)"},
    {CMD_SEP, "", "", ""},
    {CMD_INS_FIG,    "insert-image",                  "Figure",  "Insert a figure: image and numbered caption"},
    {CMD_INS_LBOX,   "text-x-script|code-context",    "Listing", "Insert a numbered listing box"},
    {CMD_INS_BOX,    "insert-text-frame|insert-text", "Box",     "Insert a boxout"},
    {CMD_INS_TABLE,  "insert-table|x-office-spreadsheet", "Table", "Insert a numbered table"},
    {CMD_INS_INFO,   "dialog-information|help-about", "Info",    "Insert the Info box (references)"},
    {CMD_INS_AUTHOR, "user-identity|im-user|avatar-default|contact-new", "Author", "Insert the author box"},
    {CMD_SEP, "", "", ""},
    {CMD_MAP,      "view-list-tree|sidebar-expand-left", "Map", "Show or hide the document map  (F9)"},
    {CMD_RENUMBER, "format-list-ordered|view-sort-ascending", "1 2 3", "Renumber figures, listings and tables  (Ctrl+R)"},
    {CMD_HELP,     "help-contents|help-browser",      "?",     "Keyboard shortcuts  (F1)"},
};
static const int NTB = sizeof TB / sizeof TB[0];

// Paragraph styles offered in the drop-down list.
struct StyleDef { BT type; const char* name; const char* keys; };
static const StyleDef STYLES[] = {
    {B_BODY, "Body text", "Ctrl+0"}, {B_TITLE, "Title", "Ctrl+1"}, {B_SUBTITLE, "Subtitle", "Ctrl+2"},
    {B_TEASER, "Teaser", "Ctrl+3"}, {B_TOPIC, "Topic line", "Ctrl+4"}, {B_AUTHOR, "Author", "Ctrl+5"},
    {B_CAPTION, "Figure caption", "Ctrl+6"}, {B_LISTING, "Code lines", "Ctrl+7"}, {B_TABLE, "Table rows", "Ctrl+8"},
};
static const int NSTYLES = sizeof STYLES / sizeof STYLES[0];

struct Btn { int def; SDL_Rect r; };
static std::vector<Btn> btns;
static std::vector<int> seps;          // x positions of separators
static int hoverBtn = -1;
static Uint32 hoverSince = 0;
static bool tipHidden = false;
static bool comboOpen = false;
static int comboHover = -1;
static SDL_Rect comboRect{0, 0, 0, 0};
static const int TB_BTN = 30;

static int uiFont(int var = 0) { return getFont(SANS, var, 13); }

// ---- icons ----

static std::string readFile(const std::string& p) {
    std::string s;
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return s;
    char buf[8192]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

static std::string userIconTheme() {
    const char* home = getenv("HOME");
    if (!home) return "";
    for (const char* rel : {"/.config/gtk-3.0/settings.ini", "/.config/gtk-4.0/settings.ini"}) {
        std::string s = readFile(std::string(home) + rel);
        size_t k = s.find("gtk-icon-theme-name");
        if (k == std::string::npos) continue;
        size_t eq = s.find('=', k), nl = s.find('\n', k);
        if (eq == std::string::npos || (nl != std::string::npos && eq > nl)) continue;
        std::string v = s.substr(eq + 1, nl == std::string::npos ? std::string::npos : nl - eq - 1);
        v.erase(0, v.find_first_not_of(" \t\"")); v.erase(v.find_last_not_of(" \t\"\r") + 1);
        if (!v.empty()) return v;
    }
    return "";
}

static std::string findIcon(const std::string& names) {
    static std::vector<std::string> themes, roots;
    if (themes.empty()) {
        std::string u = userIconTheme();
        if (const char* e = getenv("LMEDIT_ICON_THEME")) u = e;
        if (!u.empty()) themes.push_back(u);
        for (const char* t : {"breeze", "oxygen", "Adwaita", "gnome", "mate", "elementary-xfce", "Humanity", "HighContrast", "hicolor"})
            if (u != t) themes.push_back(t);
        if (const char* h = getenv("HOME")) { roots.push_back(std::string(h) + "/.local/share/icons"); roots.push_back(std::string(h) + "/.icons"); }
        roots.push_back("/usr/share/icons");
    }
    std::vector<std::string> list;
    size_t a = 0;
    while (a <= names.size()) {
        size_t b = names.find('|', a);
        if (b == std::string::npos) b = names.size();
        if (b > a) list.push_back(names.substr(a, b - a));
        a = b + 1;
    }
    static const char* ctxs[] = {"actions", "status", "mimetypes", "apps", "places", "categories"};
    for (const std::string& th : themes)
        for (const std::string& n : list)
            for (const std::string& root : roots)
                for (int sz : {22, 24})
                    for (const char* c : ctxs) {
                        std::string d = root + "/" + th + "/", s = std::to_string(sz), ss = s + "x" + s;
                        for (const std::string& p : {d + c + "/" + s + "/" + n + ".svg", d + c + "/" + s + "/" + n + ".png",
                                                     d + ss + "/" + c + "/" + n + ".png", d + ss + "/" + c + "/" + n + ".svg",
                                                     d + "base/" + ss + "/" + c + "/" + n + ".png"})
                            if (fileExists(p)) return p;
                    }
    return "";
}

// Breeze-style SVGs colour their shapes with "currentColor" and a small CSS
// block; SDL_image's SVG loader ignores CSS, so put the colours in directly.
static std::string recolorSvg(std::string s) {
    std::map<std::string, std::string> cls;
    size_t k = 0;
    while ((k = s.find(".ColorScheme-", k)) != std::string::npos) {
        size_t nameEnd = s.find_first_of(" {", k);
        size_t col = s.find("color:", k), brace = s.find('}', k);
        if (nameEnd == std::string::npos || col == std::string::npos || brace == std::string::npos || col > brace) { k++; continue; }
        size_t vs = col + 6;
        while (vs < s.size() && s[vs] == ' ') vs++;
        size_t ve = s.find_first_of(";} \n", vs);
        cls[s.substr(k + 1, nameEnd - k - 1)] = s.substr(vs, ve - vs);
        k = brace;
    }
    std::string def = cls.count("ColorScheme-Text") ? cls["ColorScheme-Text"] : "#232629";
    std::string out;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t lt = s.find('<', pos);
        if (lt == std::string::npos) { out += s.substr(pos); break; }
        size_t gt = s.find('>', lt);
        if (gt == std::string::npos) { out += s.substr(pos); break; }
        out += s.substr(pos, lt - pos);
        std::string tag = s.substr(lt, gt - lt + 1);
        if (tag.find("currentColor") != std::string::npos) {
            std::string c = def;
            size_t ci = tag.find("class=\"");
            if (ci != std::string::npos) {
                size_t ce = tag.find('"', ci + 7);
                std::string cn = tag.substr(ci + 7, ce - ci - 7);
                if (cls.count(cn)) c = cls[cn];
            }
            size_t r;
            while ((r = tag.find("currentColor")) != std::string::npos) tag.replace(r, 12, c);
        }
        out += tag;
        pos = gt + 1;
    }
    return out;
}

struct Icon { SDL_Texture* t = nullptr; int w = 0, h = 0; };
static std::map<std::string, Icon> iconC;
static Icon* getIcon(const char* names) {
    if (!names || !*names || !ren) return nullptr;
    auto it = iconC.find(names);
    if (it == iconC.end()) {
        Icon ic;
        std::string p = findIcon(names);
        SDL_Surface* s = nullptr;
        if (!p.empty()) {
            if (p.size() > 4 && p.compare(p.size() - 4, 4, ".svg") == 0) {
                std::string svg = recolorSvg(readFile(p));
                SDL_RWops* rw = SDL_RWFromConstMem(svg.data(), (int)svg.size());
                s = IMG_LoadSVG_RW(rw);
                SDL_RWclose(rw);
            } else s = IMG_Load(p.c_str());
        }
        if (s) {
            ic.t = SDL_CreateTextureFromSurface(ren, s);
            ic.w = s->w; ic.h = s->h;
            SDL_SetTextureBlendMode(ic.t, SDL_BLENDMODE_BLEND);
            SDL_FreeSurface(s);
        }
        it = iconC.emplace(names, ic).first;
    }
    return it->second.t ? &it->second : nullptr;
}

static void computeToolbar() {
    btns.clear(); seps.clear();
    int x = 6, y = 4;
    for (int k = 0; k < NTB; k++) {
        if (TB[k].cmd == CMD_SEP) { seps.push_back(x + 3); x += 9; continue; }
        int w = TB_BTN;
        if (TB[k].cmd == CMD_STYLE) w = 180;
        else if (!getIcon(TB[k].icons)) w = std::max(TB_BTN, strW(uiFont(), U(TB[k].label)) + 14);
        if (x + w > winW - 6) { x = 6; y += TB_BTN + 4; }
        btns.push_back({k, SDL_Rect{x, y, w, TB_BTN}});
        if (TB[k].cmd == CMD_STYLE) comboRect = btns.back().r;
        x += w + 2;
    }
    tbH = y + TB_BTN + 5;
}

static void doSaveAs() { askFile(FD_SAVE, [](const std::string& p) { saveFile(p); }); }

static void runCommand(Cmd c) {
    if (layoutDirty) layoutAll();
    switch (c) {
        case CMD_NEW:
            if (confirmDiscard()) {
                newTemplate(); filePath.clear(); cur = anc = {0, 0};
                undoS.clear(); redoS.clear(); modified = false; layoutDirty = true; scrollY = 0; updateTitle();
            }
            break;
        case CMD_OPEN: if (confirmDiscard()) askFile(FD_OPEN, [](const std::string& p) { loadFile(p); }); break;
        case CMD_SAVE: if (filePath.empty()) doSaveAs(); else saveFile(filePath); break;
        case CMD_SAVEAS: doSaveAs(); break;
        case CMD_UNDO: undo(); break;
        case CMD_CUT: if (cur != anc) { copySelection(); pushUndo(EK_OTHER); deleteSelection(); } break;
        case CMD_COPY: if (cur != anc) { copySelection(); setMsg("Copied"); } break;
        case CMD_PASTE: paste(); layoutAll(); clampCursor(); break;
        case CMD_STYLE: comboOpen = !comboOpen; comboHover = -1; break;
        case CMD_REDO: redo(); break;
        case CMD_BOLD: toggleStyle(S_BOLD); break;
        case CMD_ITALIC: toggleStyle(S_ITALIC); break;
        case CMD_CODE: toggleStyle(S_CODE); break;
        case CMD_URL: toggleStyle(S_URL); break;
        case CMD_P_BODY: setParaType(B_BODY); break;
        case CMD_P_SUB: setParaType(B_SUBTITLE); break;
        case CMD_P_TITLE: setParaType(B_TITLE); break;
        case CMD_P_TEASER: setParaType(B_TEASER); break;
        case CMD_P_TOPIC: setParaType(B_TOPIC); break;
        case CMD_P_AUTHOR: setParaType(B_AUTHOR); break;
        case CMD_P_CAPTION: setParaType(B_CAPTION); break;
        case CMD_P_LISTING: setParaType(B_LISTING); break;
        case CMD_P_TABLE: setParaType(B_TABLE); break;
        case CMD_INS_FIG:
            askFile(FD_IMAGE, [](const std::string& p) { insertFigure(relativeToDoc(p)); ensureVisible(); });
            break;
        case CMD_INS_LBOX: insertListingBox(); break;
        case CMD_INS_BOX: insertBoxout(); break;
        case CMD_INS_TABLE: insertTable(); break;
        case CMD_INS_INFO: insertInfo(); break;
        case CMD_INS_AUTHOR: insertAuthorBox(); break;
        case CMD_RENUMBER: renumber(); break;
        case CMD_HELP: showHelp = !showHelp; break;
        case CMD_MAP: mapOn = !mapOn; layoutDirty = true; layoutAll(); break;
        case CMD_FIND: if (findOn && findFocus) closeFind(); else openFind(1); break;
        default: break;
    }
    updateTitle();
    if (layoutDirty) layoutAll();
    clampCursor();
    ensureVisible();
}

// ---------------------------------------------------------------------------
// Drawing

static const SDL_Color COL_DESK{208, 212, 218, 255}, COL_PAGE{255, 255, 255, 255};
static const SDL_Color COL_BOX{228, 236, 246, 255}, COL_INFO{251, 246, 220, 255}, COL_TABLE{236, 246, 234, 255};
static const SDL_Color COL_CODEBG{240, 240, 240, 255}, COL_SEL{181, 213, 255, 255};
static const SDL_Color COL_URL{26, 95, 208, 255}, COL_CODE{122, 42, 0, 255}, COL_CODESPAN{241, 236, 228, 255};
static const SDL_Color COL_GUTTER{150, 160, 170, 255}, COL_HINT{185, 185, 185, 255};

static void drawDocument() {
    fillRect(0, 0, winW, winH, COL_DESK);
    int pageL = colX - sp(36), pageR = colX + colW + sp(36);
    fillRect(pageL, toScreenY(0), pageR - pageL, docH, COL_PAGE);

    Pos s = lessPos(cur, anc) ? cur : anc, e = lessPos(cur, anc) ? anc : cur;
    bool sel = cur != anc;
    std::vector<Pos> fm;
    if (findOn) fm = findAll();
    int fmLen = (int)findNeedle().size();
    int gfont = getFont(SANS, 0, 11);

    for (size_t k = 0; k < doc.size(); k++) {
        Lay& L = lay[k];
        if (toScreenY(L.y + L.h) < tbH || toScreenY(L.y) > winH) continue;
        Block& B = doc[k];
        const BInfo& I = BI[B.type];
        int ctx = ctxv[k];

        if (ctx != C_NONE) {
            SDL_Color c = ctx == C_BOX ? COL_BOX : ctx == C_INFO ? COL_INFO : COL_TABLE;
            fillRect(colX, toScreenY(L.bgTop), colW, L.bgBot - L.bgTop, c);
        }
        if (B.type == B_LISTING) {
            int lp = sp(8);
            fillRect(L.x0 - lp, toScreenY(L.codeTop), L.w + 2 * lp, L.codeBot - L.codeTop,
                     ctx == C_BOX ? SDL_Color{246, 248, 251, 255} : COL_CODEBG);
        }

        // Tag in the left margin
        u32 tag = U("@" + tagOf(B, ctx) + ":");
        drawStr(gfont, tag, colX - sp(36) - 8 - strW(gfont, tag), toScreenY(L.top), COL_GUTTER);

        // Find matches
        for (auto it = std::lower_bound(fm.begin(), fm.end(), Pos{(int)k, 0}, lessPos); it != fm.end() && it->b == (int)k; ++it)
            for (const Line& ln : L.lines) {
                int ls = std::max(it->i, ln.start), le = std::min(it->i + fmLen, ln.end);
                if (ls < le) fillRect(L.x0 + L.x[ls], toScreenY(L.top + ln.y), L.x[le] - L.x[ls], L.lineH, SDL_Color{255, 226, 110, 255});
            }

        // Selection
        if (sel && (int)k >= s.b && (int)k <= e.b) {
            int a = (int)k == s.b ? s.i : 0, z = (int)k == e.b ? e.i : blen((int)k);
            for (size_t li = 0; li < L.lines.size(); li++) {
                const Line& ln = L.lines[li];
                int ly = toScreenY(L.top + ln.y);
                int ls = std::max(a, ln.start), le = std::min(z, ln.end);
                if (ls < le) fillRect(L.x0 + L.x[ls], ly, L.x[le] - L.x[ls], L.lineH, COL_SEL);
                if ((int)k < e.b && li + 1 == L.lines.size()) fillRect(L.x0 + L.x[ln.end], ly, sp(6), L.lineH, COL_SEL);
            }
        }

        if (!I.hasText) {
            u32 label = B.type == B_BOXEND ? U"end of box" : U"end of info box";
            int f = getFont(SANS, 1, fpx(11));
            drawStr(f, label, colX + colW - sp(14) - strW(f, label), toScreenY(L.top), I.color);
            continue;
        }

        if (B.text.empty()) {
            int f = getFont(SANS, 1, fpx(std::min(14.0, L.bf.size)));
            std::string hint = B.type == B_IMAGE ? "(image file name)" : "(" + std::string(I.name) + ")";
            drawStr(f, U(hint), L.x0, toScreenY(L.top) + (L.asc - TTF_FontAscent(fontList[f])), COL_HINT);
        }

        SDL_Color base = I.color;
        for (auto& ln : L.lines) {
            int ly = toScreenY(L.top + ln.y);
            if (ly > winH || ly + L.lineH < tbH) continue;
            for (int i = ln.start; i < ln.end; i++) {
                const Ch& g = B.text[i];
                if (g.c == U'\n') continue;
                int fid = charFont(L.bf, g.s);
                int x = L.x0 + L.x[i];
                int y = ly + (L.asc - TTF_FontAscent(fontList[fid]));
                SDL_Color col = base;
                if (g.s & S_CODE) {
                    fillRect(x, ly + sp(2), adv(fid, g.c), L.lineH - sp(3), COL_CODESPAN);
                    col = COL_CODE;
                }
                if (g.s & S_URL) {
                    col = COL_URL;
                    fillRect(x, ly + L.asc + 2, adv(fid, g.c), 1, COL_URL);
                }
                drawGlyph(fid, g.c, x, y, col);
            }
        }

        if (B.type == B_IMAGE) {
            Img* im = getImage(toUtf8(plainOf(B.text)));
            int ix = L.x0 + (L.w - L.imgW) / 2, iy = toScreenY(L.imgY);
            if (im) { SDL_Rect d{ix, iy, L.imgW, L.imgH}; SDL_RenderCopy(ren, im->t, nullptr, &d); }
            else {
                fillRect(ix, iy, L.imgW, L.imgH, SDL_Color{244, 244, 244, 255});
                drawRect(ix, iy, L.imgW, L.imgH, SDL_Color{190, 190, 190, 255});
                int f = getFont(SANS, 1, fpx(13));
                u32 m = B.text.empty() ? U"No image file yet: type its name above" : U"Image not found";
                drawStr(f, m, ix + (L.imgW - strW(f, m)) / 2, iy + L.imgH / 2 - sp(8), SDL_Color{150, 150, 150, 255});
            }
        }
    }

    // Caret
    if (!promptOn && !(findOn && findFocus)) {
        Lay& L = lay[cur.b];
        int k = lineOf(cur.b, cur.i);
        int x = L.x0 + L.x[std::min(cur.i, (int)L.x.size() - 1)];
        int y = toScreenY(L.top + L.lines[k].y);
        if (y + L.lineH > tbH && y < winH - botH()) fillRect(x - 1, y, 2, L.lineH, SDL_Color{0, 0, 0, 255});
    }
}

static uint8_t styleAtCursor() {
    uint8_t st = typingStyle();
    if (cur != anc) {
        Pos s = lessPos(cur, anc) ? cur : anc;
        if (s.i < blen(s.b)) st = doc[s.b].text[s.i].s;
    }
    return st;
}

static bool cmdEnabled(Cmd c) {
    switch (c) {
        case CMD_UNDO: return !undoS.empty();
        case CMD_REDO: return !redoS.empty();
        case CMD_CUT: case CMD_COPY: return cur != anc;
        default: return true;
    }
}

static void drawDownArrow(int cx, int cy, SDL_Color c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    for (int k = 0; k < 4; k++) SDL_RenderDrawLine(ren, cx - 3 + k, cy - 1 + k, cx + 3 - k, cy - 1 + k);
}

static const char* styleName(BT t) {
    for (int k = 0; k < NSTYLES; k++) if (STYLES[k].type == t) return STYLES[k].name;
    return BI[t].name;
}

static void drawToolbar() {
    fillRect(0, 0, winW, tbH, SDL_Color{239, 240, 241, 255});
    fillRect(0, tbH - 1, winW, 1, SDL_Color{188, 192, 198, 255});
    for (int x : seps) fillRect(x, 8, 1, TB_BTN - 8, SDL_Color{200, 203, 208, 255});
    uint8_t st = styleAtCursor();
    for (size_t k = 0; k < btns.size(); k++) {
        const TbDef& d = TB[btns[k].def];
        SDL_Rect r = btns[k].r;
        bool hover = (int)k == hoverBtn;
        if (d.cmd == CMD_STYLE) {
            fillRect(r.x, r.y + 2, r.w, r.h - 4, SDL_Color{252, 252, 252, 255});
            drawRect(r.x, r.y + 2, r.w, r.h - 4, hover || comboOpen ? SDL_Color{61, 174, 233, 255} : SDL_Color{178, 182, 188, 255});
            int f = uiFont();
            u32 name = U(styleName(doc[cur.b].type));
            drawStr(f, name, r.x + 8, r.y + (r.h - TTF_FontHeight(fontList[f])) / 2, SDL_Color{30, 30, 30, 255});
            drawDownArrow(r.x + r.w - 12, r.y + r.h / 2, SDL_Color{60, 60, 60, 255});
            continue;
        }
        bool enabled = cmdEnabled(d.cmd);
        bool active = (d.cmd == CMD_BOLD && (st & S_BOLD)) || (d.cmd == CMD_ITALIC && (st & S_ITALIC)) ||
                      (d.cmd == CMD_CODE && (st & S_CODE)) || (d.cmd == CMD_URL && (st & S_URL)) ||
                      (d.cmd == CMD_HELP && showHelp) || (d.cmd == CMD_MAP && mapOn) || (d.cmd == CMD_FIND && findOn);
        if (active) {
            fillRect(r.x, r.y, r.w, r.h, SDL_Color{205, 226, 244, 255});
            drawRect(r.x, r.y, r.w, r.h, SDL_Color{120, 170, 215, 255});
        } else if (hover && enabled) {
            fillRect(r.x, r.y, r.w, r.h, SDL_Color{226, 234, 242, 255});
            drawRect(r.x, r.y, r.w, r.h, SDL_Color{170, 190, 210, 255});
        }
        Icon* ic = getIcon(d.icons);
        if (ic) {
            int iw = std::min(22, ic->w), ih = std::min(22, ic->h);
            SDL_SetTextureAlphaMod(ic->t, enabled ? 255 : 80);
            SDL_Rect dst{r.x + (r.w - iw) / 2, r.y + (r.h - ih) / 2, iw, ih};
            SDL_RenderCopy(ren, ic->t, nullptr, &dst);
        } else {
            int fid = d.cmd == CMD_BOLD ? uiFont(2) : d.cmd == CMD_ITALIC ? uiFont(1) : uiFont();
            u32 lab = U(d.label);
            drawStr(fid, lab, r.x + (r.w - strW(fid, lab)) / 2, r.y + (r.h - TTF_FontHeight(fontList[fid])) / 2,
                    enabled ? SDL_Color{30, 30, 30, 255} : SDL_Color{160, 160, 160, 255});
        }
    }
}

static SDL_Rect comboItemRect(int k) {
    return SDL_Rect{comboRect.x, comboRect.y + comboRect.h - 1 + k * 26, std::max(comboRect.w, 260), 26};
}

static void drawComboList() {
    if (!comboOpen) return;
    SDL_Rect first = comboItemRect(0);
    int h = NSTYLES * 26;
    fillRect(first.x + 3, first.y + 3, first.w, h, SDL_Color{0, 0, 0, 50});
    fillRect(first.x, first.y, first.w, h, SDL_Color{252, 252, 252, 255});
    drawRect(first.x, first.y, first.w, h, SDL_Color{150, 155, 160, 255});
    int f = uiFont(), fd = getFont(SANS, 0, 12);
    for (int k = 0; k < NSTYLES; k++) {
        SDL_Rect r = comboItemRect(k);
        bool curType = STYLES[k].type == doc[cur.b].type;
        if (k == comboHover) fillRect(r.x + 1, r.y, r.w - 2, r.h, SDL_Color{61, 174, 233, 255});
        else if (curType) fillRect(r.x + 1, r.y, r.w - 2, r.h, SDL_Color{218, 233, 246, 255});
        SDL_Color fg = k == comboHover ? SDL_Color{255, 255, 255, 255} : SDL_Color{30, 30, 30, 255};
        SDL_Color dim = k == comboHover ? SDL_Color{230, 240, 250, 255} : SDL_Color{130, 135, 140, 255};
        int ty = r.y + (r.h - TTF_FontHeight(fontList[f])) / 2;
        drawStr(curType ? uiFont(2) : f, U(STYLES[k].name), r.x + 10, ty, fg);
        u32 right = U(std::string("@") + BI[STYLES[k].type].tag + ":   " + STYLES[k].keys);
        drawStr(fd, right, r.x + r.w - 10 - strW(fd, right), ty + 1, dim);
    }
}

static void drawTooltip() {
    if (hoverBtn < 0 || hoverBtn >= (int)btns.size() || comboOpen || tipHidden) return;
    if (SDL_GetTicks() - hoverSince < 500) return;
    const TbDef& d = TB[btns[hoverBtn].def];
    int f = uiFont();
    u32 tip = U(d.tip);
    SDL_Rect r = btns[hoverBtn].r;
    int w = strW(f, tip) + 14, h = 24;
    int tx = std::max(4, std::min(r.x, winW - w - 4)), ty = r.y + r.h + 6;
    fillRect(tx + 2, ty + 2, w, h, SDL_Color{0, 0, 0, 45});
    fillRect(tx, ty, w, h, SDL_Color{255, 255, 255, 255});
    drawRect(tx, ty, w, h, SDL_Color{150, 155, 160, 255});
    drawStr(f, tip, tx + 7, ty + (h - TTF_FontHeight(fontList[f])) / 2, SDL_Color{35, 38, 41, 255});
}

// Find bar: [find field] [prev] [next] [Aa] [Word]   [replace field] [Replace] [Replace all]   count   [x]
enum { FB_FIND, FB_PREV, FB_NEXT, FB_CASE, FB_WORD, FB_REPL, FB_ONE, FB_ALL, FB_CLOSE, FB_N };
static const char* FB_TIP[FB_N] = {
    "Text to find  (Ctrl+F)", "Previous match  (Shift+Enter, Shift+F3)", "Next match  (Enter, F3)",
    "Match upper and lower case exactly", "Whole words only", "Replace with  (Ctrl+H)",
    "Replace this match and go to the next  (Enter in the replace field)",
    "Replace every match in the article  (Ctrl+Enter in the replace field)", "Close  (Esc)"};
static int findHover = -1;
static Uint32 findHoverSince = 0;

static void findBarRects(SDL_Rect r[FB_N]) {
    int y = winH - botH() + 5, h = FB_H - 10;
    int f = uiFont();
    int wOne = strW(f, U"Replace") + 20, wAll = strW(f, U"Replace all") + 20, wTog = strW(f, U"Word") + 16;
    int fixed = 10 + 3 * 2 + 28 * 2 + wTog * 2 + 24 + 4 + wOne + wAll + 100 + 30;
    int fw = std::max(110, std::min(300, (winW - fixed) / 2));
    int x = 10;
    r[FB_FIND] = {x, y, fw, h}; x += fw + 4;
    r[FB_PREV] = {x, y, 28, h}; x += 30;
    r[FB_NEXT] = {x, y, 28, h}; x += 34;
    r[FB_CASE] = {x, y, wTog, h}; x += wTog + 2;
    r[FB_WORD] = {x, y, wTog, h}; x += wTog + 24;
    r[FB_REPL] = {x, y, fw, h}; x += fw + 4;
    r[FB_ONE] = {x, y, wOne, h}; x += wOne + 2;
    r[FB_ALL] = {x, y, wAll, h};
    r[FB_CLOSE] = {winW - 34, y, 26, h};
}

static int findBarHit(int x, int y) {
    if (!findOn) return -1;
    SDL_Rect r[FB_N];
    findBarRects(r);
    SDL_Point p{x, y};
    for (int k = 0; k < FB_N; k++) if (SDL_PointInRect(&p, &r[k])) return k;
    return -1;
}

static int fieldScroll(int fid, int field, int w) {
    int cx = strW(fid, fField[field].substr(0, fCaret[field]));
    return std::max(0, cx - (w - 14));
}

// Caret position for a click at x inside a field.
static void fieldClick(int field, int x) {
    SDL_Rect r[FB_N];
    findBarRects(r);
    SDL_Rect fr = r[field == 1 ? FB_FIND : FB_REPL];
    int f = uiFont();
    int ox = fr.x + 6 - (findFocus == field ? fieldScroll(f, field, fr.w) : 0);
    const u32& t = fField[field];
    int best = 0, bd = INT_MAX, px = ox;
    for (int i = 0; i <= (int)t.size(); i++) {
        if (std::abs(px - x) < bd) { bd = std::abs(px - x); best = i; }
        if (i < (int)t.size()) px += adv(f, t[i]);
    }
    findFocus = field; fCaret[field] = best; fAll[field] = false;
}

static void drawFindBar() {
    if (!findOn) return;
    int top = winH - botH();
    fillRect(0, top, winW, FB_H, SDL_Color{239, 240, 241, 255});
    fillRect(0, top, winW, 1, SDL_Color{188, 192, 198, 255});
    SDL_Rect r[FB_N];
    findBarRects(r);
    int f = uiFont(), fb = uiFont(2);
    int th = TTF_FontHeight(fontList[f]);
    std::vector<Pos> m = findAll();
    bool none = !findNeedle().empty() && m.empty();

    for (int field = 1; field <= 2; field++) {
        SDL_Rect fr = r[field == 1 ? FB_FIND : FB_REPL];
        bool foc = findFocus == field;
        fillRect(fr.x, fr.y, fr.w, fr.h, field == 1 && none ? SDL_Color{255, 232, 232, 255} : SDL_Color{255, 255, 255, 255});
        drawRect(fr.x, fr.y, fr.w, fr.h, foc ? SDL_Color{61, 174, 233, 255} : SDL_Color{178, 182, 188, 255});
        int ty = fr.y + (fr.h - th) / 2;
        const u32& t = fField[field];
        if (t.empty()) {
            drawStr(f, field == 1 ? U"Find" : U"Replace with", fr.x + 6, ty, COL_HINT);
            if (foc) fillRect(fr.x + 6, fr.y + 4, 1, fr.h - 8, SDL_Color{0, 0, 0, 255});
            continue;
        }
        SDL_Rect clip{fr.x + 2, fr.y + 1, fr.w - 4, fr.h - 2};
        SDL_RenderSetClipRect(ren, &clip);
        int ox = fr.x + 6 - (foc ? fieldScroll(f, field, fr.w) : 0);
        if (foc && fAll[field]) fillRect(ox, fr.y + 4, strW(f, t), fr.h - 8, COL_SEL);
        drawStr(f, t, ox, ty, SDL_Color{30, 30, 30, 255});
        if (foc && !fAll[field]) fillRect(ox + strW(f, t.substr(0, fCaret[field])), fr.y + 4, 1, fr.h - 8, SDL_Color{0, 0, 0, 255});
        SDL_RenderSetClipRect(ren, nullptr);
    }

    static const char* icons[FB_N] = {"", "go-up|go-previous", "go-down|go-next", "", "", "", "", "", "window-close|dialog-close|edit-delete"};
    static const char* labels[FB_N] = {"", "<", ">", "Aa", "Word", "", "Replace", "Replace all", "x"};
    for (int k = 0; k < FB_N; k++) {
        if (k == FB_FIND || k == FB_REPL) continue;
        bool active = (k == FB_CASE && findCase) || (k == FB_WORD && findWord);
        bool enabled = !((k == FB_PREV || k == FB_NEXT || k == FB_ONE || k == FB_ALL) && m.empty());
        bool button = k == FB_ONE || k == FB_ALL;
        if (active) {
            fillRect(r[k].x, r[k].y, r[k].w, r[k].h, SDL_Color{205, 226, 244, 255});
            drawRect(r[k].x, r[k].y, r[k].w, r[k].h, SDL_Color{120, 170, 215, 255});
        } else if (k == findHover && enabled) {
            fillRect(r[k].x, r[k].y, r[k].w, r[k].h, SDL_Color{226, 234, 242, 255});
            drawRect(r[k].x, r[k].y, r[k].w, r[k].h, SDL_Color{170, 190, 210, 255});
        } else if (button) {
            fillRect(r[k].x, r[k].y, r[k].w, r[k].h, SDL_Color{250, 250, 250, 255});
            drawRect(r[k].x, r[k].y, r[k].w, r[k].h, SDL_Color{190, 194, 200, 255});
        }
        Icon* ic = *icons[k] ? getIcon(icons[k]) : nullptr;
        if (ic) {
            int iw = std::min(18, ic->w), ih = std::min(18, ic->h);
            SDL_SetTextureAlphaMod(ic->t, enabled ? 255 : 80);
            SDL_Rect d{r[k].x + (r[k].w - iw) / 2, r[k].y + (r[k].h - ih) / 2, iw, ih};
            SDL_RenderCopy(ren, ic->t, nullptr, &d);
        } else {
            int fid = k == FB_CASE || k == FB_WORD ? fb : f;
            u32 lab = U(labels[k]);
            drawStr(fid, lab, r[k].x + (r[k].w - strW(fid, lab)) / 2, r[k].y + (r[k].h - th) / 2,
                    enabled ? SDL_Color{30, 30, 30, 255} : SDL_Color{160, 160, 160, 255});
        }
    }

    std::string count;
    if (!findNeedle().empty()) {
        int k = currentMatch(m);
        if (m.empty()) count = "No matches";
        else if (k >= 0) count = std::to_string(k + 1) + " of " + std::to_string(m.size());
        else count = std::to_string(m.size()) + (m.size() == 1 ? " match" : " matches");
    }
    int cx = r[FB_ALL].x + r[FB_ALL].w + 14;
    if (cx + strW(f, U(count)) < r[FB_CLOSE].x - 6)
        drawStr(f, U(count), cx, r[FB_ALL].y + (r[FB_ALL].h - th) / 2, none ? SDL_Color{190, 40, 40, 255} : SDL_Color{80, 86, 94, 255});
}

static void drawFindTip() {
    if (findHover < 0 || SDL_GetTicks() - findHoverSince < 500) return;
    SDL_Rect r[FB_N];
    findBarRects(r);
    int f = uiFont();
    u32 tip = U(FB_TIP[findHover]);
    int w = strW(f, tip) + 14, h = 24;
    int tx = std::max(4, std::min(r[findHover].x, winW - w - 4)), ty = r[findHover].y - h - 8;
    fillRect(tx + 2, ty + 2, w, h, SDL_Color{0, 0, 0, 45});
    fillRect(tx, ty, w, h, SDL_Color{255, 255, 255, 255});
    drawRect(tx, ty, w, h, SDL_Color{150, 155, 160, 255});
    drawStr(f, tip, tx + 7, ty + (h - TTF_FontHeight(fontList[f])) / 2, SDL_Color{35, 38, 41, 255});
}

static void findBarClick(int k, int x) {
    switch (k) {
        case FB_FIND: fieldClick(1, x); break;
        case FB_REPL: fieldClick(2, x); break;
        case FB_PREV: findStep(-1); break;
        case FB_NEXT: findStep(1); break;
        case FB_CASE: findCase = !findCase; break;
        case FB_WORD: findWord = !findWord; break;
        case FB_ONE: replaceOne(); break;
        case FB_ALL: replaceAll(); break;
        case FB_CLOSE: closeFind(); break;
    }
    updateTitle();
}

static void drawStatus() {
    int y = winH - SB_H;
    fillRect(0, y, winW, SB_H, SDL_Color{43, 47, 54, 255});
    int f = uiFont(), fb = uiFont(2);
    int ty = y + (SB_H - TTF_FontHeight(fontList[f])) / 2;
    SDL_Color fg{225, 228, 232, 255}, dim{150, 156, 165, 255};
    if (promptOn) {
        int x = drawStr(fb, U(promptLabel), 10, ty, fg);
        x = drawStr(f, U(promptText), x + 6, ty, fg);
        fillRect(x + 1, y + 5, 2, SB_H - 10, fg);
        return;
    }
    std::string name = filePath.empty() ? "untitled" : filePath.substr(filePath.rfind('/') + 1);
    int x = drawStr(fb, U(name + (modified ? " *" : "")), 10, ty, fg);
    std::string where = "@" + tagOf(doc[cur.b], ctxv[cur.b]) + ": " + BI[doc[cur.b].type].name;
    if (ctxv[cur.b] == C_BOX) where += " (in box)";
    if (ctxv[cur.b] == C_INFO) where += " (in info box)";
    x = drawStr(f, U("   " + where), x, ty, dim);
    std::string right = std::to_string(wordCount()) + " words   F1 help";
    int rw = strW(f, U(right));
    drawStr(f, U(right), winW - rw - 10, ty, dim);
    if (!message.empty() && SDL_GetTicks() - messageTime < 12000) {
        u32 m = U(message);
        int avail = winW - rw - 30 - (x + 20);
        while (!m.empty() && strW(f, m) > avail) m.pop_back();
        drawStr(f, m, x + 20, ty, SDL_Color{255, 214, 120, 255});
    }
}

static void drawHelp() {
    static const char* lines[] = {
        "Keyboard shortcuts",
        "",
        "Ctrl+N / O / S, Ctrl+Shift+S\tNew, open, save, save as",
        "Ctrl+Z, Ctrl+Y\tUndo, redo",
        "Ctrl+X / C / V, Ctrl+A\tCut, copy, paste, select all",
        "Ctrl+B / I / E / U\tBold <B>, italic <I>, code <C>, URL <U>",
        "Ctrl+0\tBody text  @L:  (@KL: in a box, @IL: in an info box)",
        "Ctrl+1 / 2 / 3\tTitle @T:, subtitle @ZT:, teaser @V:",
        "Ctrl+4 / 5 / 6\tTopic @D:, author @A:, caption @B:",
        "Ctrl+7 / 8\tCode lines @LI:, table rows @TL:",
        "Enter\tNew paragraph; a new line in code and tables",
        "Enter on an empty last line\tLeave a code block or table",
        "Ctrl+Enter\tNew body paragraph after this block",
        "Tab\tNext column in a table",
        "Backspace on a box end\tRemove the end marker",
        "Ctrl+F, Ctrl+H\tFind, find and replace",
        "F3, Shift+F3\tNext, previous match",
        "Enter / Ctrl+Enter in Replace\tReplace this match / replace all",
        "Ctrl+R\tRenumber figures, listings and tables",
        "F9\tShow or hide the document map",
        "Ctrl+Plus / Minus / wheel\tZoom",
        "F1 or Esc\tClose this help",
        "",
        "Pasting text with @XX: tags inserts it as formatted article text.",
        "Files are saved as ISO Latin 1; curly quotes and dashes are converted.",
    };
    int f = uiFont(), fb = uiFont(2);
    int n = sizeof lines / sizeof lines[0];
    int lh = 22, w = 640, h = n * lh + 30;
    int x = (winW - w) / 2, y = std::max(tbH + 10, (winH - h) / 2);
    fillRect(x + 4, y + 4, w, h, SDL_Color{0, 0, 0, 60});
    fillRect(x, y, w, h, SDL_Color{255, 255, 255, 255});
    drawRect(x, y, w, h, SDL_Color{120, 130, 140, 255});
    for (int k = 0; k < n; k++) {
        std::string s = lines[k];
        size_t t = s.find('\t');
        int ly = y + 15 + k * lh;
        if (k == 0) { drawStr(fb, U(s), x + 20, ly, SDL_Color{20, 20, 20, 255}); continue; }
        if (t == std::string::npos) drawStr(f, U(s), x + 20, ly, SDL_Color{60, 60, 60, 255});
        else {
            drawStr(fb, U(s.substr(0, t)), x + 20, ly, SDL_Color{29, 79, 145, 255});
            drawStr(f, U(s.substr(t + 1)), x + 250, ly, SDL_Color{30, 30, 30, 255});
        }
    }
}

struct MapEntry { int b; int level; };
static std::vector<MapEntry> mapEntries() {
    std::vector<MapEntry> v;
    for (int k = 0; k < (int)doc.size(); k++) {
        BT t = doc[k].type;
        if (t == B_TITLE) v.push_back({k, 0});
        else if (t == B_SUBTITLE) v.push_back({k, 1});
        else if (t == B_INFOTITLE) v.push_back({k, 0});
        else if (t == B_BOXTITLE) {
            u32 s = plainOf(doc[k].text);
            bool listing = s.compare(0, 7, U"Listing") == 0;
            v.push_back({k, listing ? 2 : 0});
        }
        else if (t == B_TABLETITLE) v.push_back({k, 2});
    }
    return v;
}
static int mapViewH() { return winH - botH() - tbH - MAP_HEAD; }
static void clampMapScroll(int n) {
    mapScroll = std::max(0, std::min(mapScroll, n * MAP_ROW - mapViewH() + 8));
}
static int mapIndexAt(int x, int y, int n) {
    if (!mapOn || x >= MAP_W || y < tbH + MAP_HEAD || y >= winH - botH()) return -1;
    int i = (y - tbH - MAP_HEAD + mapScroll) / MAP_ROW;
    return i < n ? i : -1;
}

static void drawMap() {
    if (!mapOn) return;
    std::vector<MapEntry> E = mapEntries();
    int top = tbH, bottom = winH - botH();
    fillRect(0, top, MAP_W, bottom - top, SDL_Color{246, 247, 248, 255});
    fillRect(MAP_W - 1, top, 1, bottom - top, SDL_Color{200, 204, 209, 255});
    int fb = uiFont(2), f = uiFont(), fs = getFont(SANS, 0, 12);
    drawStr(fb, U"Document map", 12, top + 9, SDL_Color{35, 38, 41, 255});
    fillRect(8, top + MAP_HEAD - 4, MAP_W - 16, 1, SDL_Color{215, 218, 222, 255});
    if (E.empty()) { drawStr(fs, U"No headings yet", 12, top + MAP_HEAD + 6, SDL_Color{150, 150, 150, 255}); return; }

    // The current section: the last heading at or above the top of the view.
    int curE = 0;
    for (int k = 0; k < (int)E.size(); k++) if (lay[E[k].b].y <= scrollY + sp(40)) curE = k;
    // Keep it visible in the map unless the mouse is in the map.
    if (mapHover < 0) {
        int cy = curE * MAP_ROW;
        if (cy < mapScroll) mapScroll = cy;
        if (cy + MAP_ROW > mapScroll + mapViewH()) mapScroll = cy + MAP_ROW - mapViewH();
    }
    clampMapScroll((int)E.size());

    SDL_Rect clip{0, top + MAP_HEAD, MAP_W - 1, bottom - top - MAP_HEAD};
    SDL_RenderSetClipRect(ren, &clip);
    for (int k = 0; k < (int)E.size(); k++) {
        int y = top + MAP_HEAD + k * MAP_ROW - mapScroll;
        if (y + MAP_ROW < top + MAP_HEAD || y > bottom) continue;
        const MapEntry& m = E[k];
        if (k == curE) {
            fillRect(0, y, MAP_W - 1, MAP_ROW, SDL_Color{218, 233, 246, 255});
            fillRect(0, y, 3, MAP_ROW, SDL_Color{61, 174, 233, 255});
        } else if (k == mapHover) fillRect(0, y, MAP_W - 1, MAP_ROW, SDL_Color{232, 236, 241, 255});
        int fid = m.level == 0 ? fb : m.level == 1 ? f : fs;
        SDL_Color col = m.level == 0 ? SDL_Color{17, 17, 17, 255} : m.level == 1 ? SDL_Color{29, 79, 145, 255} : SDL_Color{95, 100, 106, 255};
        int x = 12 + m.level * 12;
        u32 s = plainOf(doc[m.b].text);
        for (auto& c : s) if (c == U'\n' || c == U'\t') c = U' ';
        if (s.empty()) s = U"(untitled)";
        int avail = MAP_W - x - 10;
        if (strW(fid, s) > avail) {
            while (!s.empty() && strW(fid, s + U"...") > avail) s.pop_back();
            s += U"...";
        }
        drawStr(fid, s, x, y + (MAP_ROW - TTF_FontHeight(fontList[fid])) / 2, col);
    }
    SDL_RenderSetClipRect(ren, nullptr);
}

static void render() {
    if (layoutDirty || lay.size() != doc.size()) layoutAll();
    clampScroll();
    drawDocument();
    drawMap();
    {   // scrollbar
        SDL_Rect tr = sbTrack(), th;
        fillRect(tr.x, tr.y, tr.w, tr.h, SDL_Color{232, 234, 237, 255});
        fillRect(tr.x, tr.y, 1, tr.h, SDL_Color{200, 204, 209, 255});
        if (sbThumb(th)) {
            SDL_Color c = sbDrag ? SDL_Color{61, 174, 233, 255} : sbHover ? SDL_Color{140, 146, 153, 255} : SDL_Color{176, 181, 187, 255};
            fillRect(th.x, th.y + 1, th.w, th.h - 2, c);
            fillRect(th.x + 1, th.y, th.w - 2, th.h, c);   // slightly rounded ends
        }
    }
    drawToolbar();
    drawFindBar();
    drawStatus();
    if (showHelp) drawHelp();
    drawComboList();
    drawTooltip();
    drawFindTip();
    SDL_RenderPresent(ren);
}

// ---------------------------------------------------------------------------
// Input

static void setZoom(float z) {
    z = std::max(0.6f, std::min(2.5f, z));
    if (z == zoom) return;
    zoom = z;
    layoutDirty = true;
    layoutAll();
    ensureVisible();
    setMsg("Zoom " + std::to_string((int)lround(zoom * 100)) + "%");
}

static void moveWord(int dir) {
    const Text& t = doc[cur.b].text;
    int n = (int)t.size();
    if (dir < 0) {
        if (cur.i == 0) { if (cur.b > 0) { cur.b--; cur.i = blen(cur.b); } return; }
        int i = cur.i;
        while (i > 0 && isSpace(t[i - 1].c)) i--;
        while (i > 0 && !isSpace(t[i - 1].c)) i--;
        cur.i = i;
    } else {
        if (cur.i >= n) { if (cur.b + 1 < (int)doc.size()) { cur.b++; cur.i = 0; } return; }
        int i = cur.i;
        while (i < n && !isSpace(t[i].c)) i++;
        while (i < n && isSpace(t[i].c)) i++;
        cur.i = i;
    }
}

static void moveVert(int dir) {
    Lay& L = lay[cur.b];
    int k = lineOf(cur.b, cur.i);
    int ax = stickyX >= 0 ? stickyX : L.x0 + L.x[cur.i];
    int nb = cur.b, nk = k + dir;
    if (nk < 0) {
        if (nb == 0) { cur.i = 0; return; }
        nb--; nk = (int)lay[nb].lines.size() - 1;
    } else if (nk >= (int)L.lines.size()) {
        if (nb == (int)doc.size() - 1) { cur.i = blen(nb); return; }
        nb++; nk = 0;
    }
    cur.b = nb;
    cur.i = indexAtX(nb, nk, ax);
    stickyX = ax;
}

static void selectWordAt(Pos p) {
    const Text& t = doc[p.b].text;
    int a = p.i, z = p.i, n = (int)t.size();
    auto wordc = [](char32_t c) { return isAlpha(c) || isDigit(c) || c == U'_' || c == U'-'; };
    while (a > 0 && wordc(t[a - 1].c)) a--;
    while (z < n && wordc(t[z].c)) z++;
    anc = {p.b, a}; cur = {p.b, z};
}

static void handleKey(const SDL_Keysym& ks) {
    if (layoutDirty) layoutAll();
    bool ctrl = ks.mod & KMOD_CTRL, shift = ks.mod & KMOD_SHIFT;
    SDL_Keycode k = ks.sym;

    if (promptOn) {
        if (k == SDLK_RETURN || k == SDLK_KP_ENTER) { promptOn = false; auto cb = promptCb; std::string t = promptText; if (!t.empty()) cb(t); layoutAll(); }
        else if (k == SDLK_ESCAPE) promptOn = false;
        else if (ctrl && (k == SDLK_a || k == SDLK_u)) promptText.clear();
        else if (k == SDLK_BACKSPACE && !promptText.empty()) {
            u32 u = fromUtf8Loose(promptText); u.pop_back(); promptText = toUtf8(u);
        }
        return;
    }
    if (comboOpen) {
        if (k == SDLK_ESCAPE) comboOpen = false;
        else if (k == SDLK_DOWN) comboHover = std::min(NSTYLES - 1, comboHover + 1);
        else if (k == SDLK_UP) comboHover = std::max(0, comboHover - 1);
        else if ((k == SDLK_RETURN || k == SDLK_KP_ENTER) && comboHover >= 0) {
            comboOpen = false; setParaType(STYLES[comboHover].type); ensureVisible();
        }
        return;
    }
    if (showHelp && (k == SDLK_ESCAPE || k == SDLK_F1)) { showHelp = false; return; }
    if (findOn && findFocus && fieldKey(k, ctrl, shift)) { updateTitle(); return; }
    if (k == SDLK_F3) {
        if (findNeedle().empty()) openFind(1); else findStep(shift ? -1 : 1);
        return;
    }

    bool moved = false, vertical = false;
    if (ctrl) {
        switch (k) {
            case SDLK_n: runCommand(CMD_NEW); return;
            case SDLK_f: openFind(1); return;
            case SDLK_h: openFind(2); return;
            case SDLK_o: runCommand(CMD_OPEN); return;
            case SDLK_s: runCommand(shift ? CMD_SAVEAS : CMD_SAVE); return;
            case SDLK_q: if (confirmDiscard()) running = false; return;
            case SDLK_z: runCommand(shift ? CMD_REDO : CMD_UNDO); return;
            case SDLK_y: runCommand(CMD_REDO); return;
            case SDLK_b: runCommand(CMD_BOLD); return;
            case SDLK_i: runCommand(CMD_ITALIC); return;
            case SDLK_e: runCommand(CMD_CODE); return;
            case SDLK_u: runCommand(CMD_URL); return;
            case SDLK_r: runCommand(CMD_RENUMBER); return;
            case SDLK_0: case SDLK_KP_0: runCommand(CMD_P_BODY); return;
            case SDLK_1: runCommand(CMD_P_TITLE); return;
            case SDLK_2: runCommand(CMD_P_SUB); return;
            case SDLK_3: runCommand(CMD_P_TEASER); return;
            case SDLK_4: runCommand(CMD_P_TOPIC); return;
            case SDLK_5: runCommand(CMD_P_AUTHOR); return;
            case SDLK_6: runCommand(CMD_P_CAPTION); return;
            case SDLK_7: runCommand(CMD_P_LISTING); return;
            case SDLK_8: runCommand(CMD_P_TABLE); return;
            case SDLK_a: anc = {0, 0}; cur = {(int)doc.size() - 1, blen((int)doc.size() - 1)}; return;
            case SDLK_c: copySelection(); setMsg("Copied"); return;
            case SDLK_x: if (cur != anc) { copySelection(); pushUndo(EK_OTHER); deleteSelection(); } ensureVisible(); return;
            case SDLK_v: paste(); layoutAll(); clampCursor(); ensureVisible(); updateTitle(); return;
            case SDLK_EQUALS: case SDLK_PLUS: case SDLK_KP_PLUS: setZoom(zoom * 1.1f); return;
            case SDLK_MINUS: case SDLK_KP_MINUS: setZoom(zoom / 1.1f); return;
            default: break;
        }
    }

    switch (k) {
        case SDLK_LEFT:
            if (cur != anc && !shift) { cur = lessPos(cur, anc) ? cur : anc; }
            else if (ctrl) moveWord(-1);
            else if (cur.i > 0) cur.i--;
            else if (cur.b > 0) { cur.b--; cur.i = blen(cur.b); }
            moved = true; break;
        case SDLK_RIGHT:
            if (cur != anc && !shift) { cur = lessPos(cur, anc) ? anc : cur; }
            else if (ctrl) moveWord(1);
            else if (cur.i < blen(cur.b)) cur.i++;
            else if (cur.b + 1 < (int)doc.size()) { cur.b++; cur.i = 0; }
            moved = true; break;
        case SDLK_UP: moveVert(-1); moved = vertical = true; break;
        case SDLK_DOWN: moveVert(1); moved = vertical = true; break;
        case SDLK_HOME:
            if (ctrl) cur = {0, 0};
            else cur.i = lay[cur.b].lines[lineOf(cur.b, cur.i)].start;
            moved = true; break;
        case SDLK_END:
            if (ctrl) cur = {(int)doc.size() - 1, blen((int)doc.size() - 1)};
            else {
                int ln = lineOf(cur.b, cur.i);
                const Line& l = lay[cur.b].lines[ln];
                bool last = ln == (int)lay[cur.b].lines.size() - 1;
                bool nl = l.end < blen(cur.b) && doc[cur.b].text[l.end].c == U'\n';
                cur.i = (last || nl) ? l.end : std::max(l.start, l.end - 1);
            }
            moved = true; break;
        case SDLK_PAGEUP: case SDLK_PAGEDOWN: {
            Lay& L = lay[cur.b];
            int ax = stickyX >= 0 ? stickyX : L.x0 + L.x[cur.i];
            int cy = toScreenY(L.top + L.lines[lineOf(cur.b, cur.i)].y) + L.lineH / 2;
            int d = (k == SDLK_PAGEUP ? -1 : 1) * (viewH() - 40);
            scrollY += d; clampScroll();
            cur = hitTest(ax, std::max(tbH + 2, std::min(winH - botH() - 2, cy)));
            stickyX = ax;
            moved = vertical = true; break;
        }
        case SDLK_RETURN: case SDLK_KP_ENTER:
            if (ctrl) leaveBlock(); else doEnter();
            break;
        case SDLK_BACKSPACE: doBackspace(); break;
        case SDLK_DELETE: doDelete(); break;
        case SDLK_TAB: {
            BT t = doc[cur.b].type;
            if (t == B_TABLE) typeText(U"\t");
            else if (t == B_LISTING) typeText(U"    ");
            break;
        }
        case SDLK_ESCAPE: if (findOn) closeFind(); else anc = cur; showHelp = false; break;
        case SDLK_F1: showHelp = !showHelp; break;
        case SDLK_F9: runCommand(CMD_MAP); return;
        default: return;
    }
    if (moved) {
        if (!shift) anc = cur;
        lastEdit = EK_NONE;
        pendingStyle = -1;
    }
    if (!vertical) stickyX = -1;
    clampCursor();
    updateTitle();
    ensureVisible();
}

// I-beam over the page (where a click places the caret), arrow everywhere else.
static void updateMouseCursor() {
    static SDL_Cursor *arrow = nullptr, *beam = nullptr, *shown = nullptr;
    if (!arrow) { arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_ARROW); beam = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_IBEAM); }
    int mx, my;
    SDL_GetMouseState(&mx, &my);
    bool overText = false;
    if (dragging) overText = true;
    else if (!showHelp && !sbDrag && my >= tbH && my < winH - botH() && !(mapOn && mx < MAP_W) && mx < winW - SCROLL_W) {
        int pageL = colX - sp(36), pageR = colX + colW + sp(36);
        overText = mx >= pageL && mx < pageR && my >= toScreenY(0) && my < toScreenY(docH);
        if (comboOpen) {
            SDL_Point p{mx, my};
            for (int k = 0; k < NSTYLES && overText; k++) { SDL_Rect r = comboItemRect(k); if (SDL_PointInRect(&p, &r)) overText = false; }
        }
    }
    int fh = findBarHit(mx, my);
    if (fh == FB_FIND || fh == FB_REPL) overText = true;
    SDL_Cursor* want = overText ? beam : arrow;
    if (want && want != shown) { SDL_SetCursor(want); shown = want; }
}

static void handleEventInner(const SDL_Event& e);
static void handleEvent(const SDL_Event& e) {
    handleEventInner(e);
    if (e.type == SDL_MOUSEMOTION || e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_MOUSEBUTTONUP ||
        e.type == SDL_MOUSEWHEEL || e.type == SDL_WINDOWEVENT || e.type == SDL_KEYDOWN)
        updateMouseCursor();
}

static void handleEventInner(const SDL_Event& e) {
    switch (e.type) {
        case SDL_QUIT:
            if (confirmDiscard()) running = false;
            break;
        case SDL_WINDOWEVENT:
            if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) layoutDirty = true;
            if (e.window.event == SDL_WINDOWEVENT_LEAVE) { hoverBtn = -1; mapHover = -1; findHover = -1; }
            break;
        case SDL_MOUSEWHEEL:
            if (SDL_GetModState() & KMOD_CTRL) setZoom(e.wheel.y > 0 ? zoom * 1.1f : zoom / 1.1f);
            else {
                int mx, my; SDL_GetMouseState(&mx, &my);
                if (mapOn && mx < MAP_W) { mapScroll -= e.wheel.y * MAP_ROW * 2; clampMapScroll((int)mapEntries().size()); }
                else { scrollY -= e.wheel.y * sp(60); clampScroll(); }
            }
            break;
        case SDL_MOUSEBUTTONDOWN:
            if (e.button.button != SDL_BUTTON_LEFT) break;
            if (layoutDirty) layoutAll();
            tipHidden = true;
            if (comboOpen) {
                SDL_Point p{e.button.x, e.button.y};
                comboOpen = false;
                for (int k = 0; k < NSTYLES; k++) {
                    SDL_Rect r = comboItemRect(k);
                    if (SDL_PointInRect(&p, &r)) { setParaType(STYLES[k].type); ensureVisible(); break; }
                }
                break;   // a click outside the open list just closes it
            }
            if (showHelp) { showHelp = false; break; }
            if (e.button.y < tbH) {
                for (auto& b : btns) {
                    SDL_Point p{e.button.x, e.button.y};
                    if (SDL_PointInRect(&p, &b.r) && cmdEnabled(TB[b.def].cmd)) { runCommand(TB[b.def].cmd); break; }
                }
                break;
            }
            if (int k = findBarHit(e.button.x, e.button.y); k >= 0) { findBarClick(k, e.button.x); break; }
            if (e.button.y >= winH - botH()) break;
            findFocus = 0;
            if (mapOn && e.button.x < MAP_W) {
                std::vector<MapEntry> E = mapEntries();
                int i = mapIndexAt(e.button.x, e.button.y, (int)E.size());
                if (i >= 0) {
                    int b = E[i].b;
                    cur = anc = {b, blen(b)};
                    stickyX = -1; lastEdit = EK_NONE; pendingStyle = -1;
                    scrollY = lay[b].y - sp(8);
                    clampScroll();
                }
                break;
            }
            if (e.button.x >= winW - SCROLL_W) {
                SDL_Rect th;
                if (!sbThumb(th)) break;
                if (e.button.y >= th.y && e.button.y < th.y + th.h) { sbDrag = true; sbDragOff = e.button.y - th.y; }
                else { scrollY += (e.button.y < th.y ? -1 : 1) * (viewH() - sp(40)); clampScroll(); }
                break;
            }
            {
                Pos p = hitTest(e.button.x, e.button.y);
                if (e.button.clicks == 2) selectWordAt(p);
                else if (e.button.clicks >= 3) { anc = {p.b, 0}; cur = {p.b, blen(p.b)}; }
                else {
                    cur = p;
                    if (!(SDL_GetModState() & KMOD_SHIFT)) anc = p;
                    dragging = true;
                }
                stickyX = -1; lastEdit = EK_NONE; pendingStyle = -1;
            }
            break;
        case SDL_MOUSEBUTTONUP:
            if (e.button.button == SDL_BUTTON_LEFT) sbDrag = false;
            if (e.button.button == SDL_BUTTON_LEFT) dragging = false;
            break;
        case SDL_MOUSEMOTION: {
            {
                int prev = hoverBtn;
                hoverBtn = -1;
                SDL_Point p{e.motion.x, e.motion.y};
                if (e.motion.y < tbH && !dragging)
                    for (size_t k = 0; k < btns.size(); k++) if (SDL_PointInRect(&p, &btns[k].r)) hoverBtn = (int)k;
                if (hoverBtn != prev) { hoverSince = SDL_GetTicks(); tipHidden = false; }
                comboHover = -1;
                if (comboOpen)
                    for (int k = 0; k < NSTYLES; k++) { SDL_Rect r = comboItemRect(k); if (SDL_PointInRect(&p, &r)) comboHover = k; }
            }
            {
                int fh = dragging || sbDrag ? -1 : findBarHit(e.motion.x, e.motion.y);
                if (fh != findHover) { findHover = fh; findHoverSince = SDL_GetTicks(); }
            }
            mapHover = dragging || sbDrag ? -1 : mapIndexAt(e.motion.x, e.motion.y, (int)mapEntries().size());
            sbHover = e.motion.x >= winW - SCROLL_W && e.motion.y >= tbH && e.motion.y < winH - botH();
            if (sbDrag) { sbScrollToThumbY(e.motion.y - sbDragOff); break; }
            if (dragging) {
                if (layoutDirty) layoutAll();
                int y = e.motion.y;
                if (y < tbH) { scrollY -= sp(20); clampScroll(); y = tbH + 1; }
                if (y > winH - botH()) { scrollY += sp(20); clampScroll(); y = winH - botH() - 1; }
                cur = hitTest(e.motion.x, y);
            }
            break;
        }
        case SDL_KEYDOWN: handleKey(e.key.keysym); break;
        case SDL_TEXTINPUT:
            if (promptOn) { promptText += e.text.text; break; }
            if (showHelp) break;
            if (SDL_GetModState() & (KMOD_CTRL | KMOD_GUI)) break;
            if (findOn && findFocus) { fieldInsert(fromUtf8Loose(e.text.text)); break; }
            if (layoutDirty) layoutAll();
            typeText(fromUtf8Loose(e.text.text));
            stickyX = -1;
            updateTitle();
            ensureVisible();
            break;
        default: break;
    }
}

// ---------------------------------------------------------------------------

static int roundtrip(const char* in, const char* out) {
    if (!loadFile(in)) { fprintf(stderr, "%s\n", message.c_str()); return 1; }
    if (!saveFile(out)) { fprintf(stderr, "%s\n", message.c_str()); return 1; }
    printf("%s\n", message.c_str());
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--roundtrip") return roundtrip(argv[2], argv[3]);

    bool shot = argc >= 4 && std::string(argv[1]) == "--screenshot";
    if (shot) setenv("SDL_VIDEODRIVER", "dummy", 1);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    // Draw in software by default: creating an OpenGL context fails with a
    // fatal X error on some displays, and a text editor doesn't need the GPU.
    // LMEDIT_GPU=1 switches hardware rendering back on.
    bool gpu = getenv("LMEDIT_GPU") && !shot;
    if (!gpu) {
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
        SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
    }
    if (SDL_Init(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
    if (TTF_Init() != 0) { fprintf(stderr, "TTF_Init: %s\n", TTF_GetError()); return 1; }
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG | IMG_INIT_TIF);
    findFonts();
    haveZenity = !getenv("LMEDIT_NO_ZENITY") && system("command -v zenity >/dev/null 2>&1") == 0;

    if (shot && argc >= 7) { winW = atoi(argv[5]); winH = atoi(argv[6]); }
    win = SDL_CreateWindow("lmedit", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, winW, winH,
                           SDL_WINDOW_RESIZABLE | (shot ? SDL_WINDOW_HIDDEN : 0));
    if (!win) { fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError()); return 1; }
    {   // window icon: the pen, rendered from the built-in SVG
        SDL_RWops* rw = SDL_RWFromConstMem(ICON_SVG, (int)sizeof ICON_SVG - 1);
        if (SDL_Surface* ic = IMG_LoadSVG_RW(rw)) { SDL_SetWindowIcon(win, ic); SDL_FreeSurface(ic); }
        SDL_RWclose(rw);
    }
    ren = SDL_CreateRenderer(win, -1, gpu ? SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC : SDL_RENDERER_SOFTWARE);
    if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) { fprintf(stderr, "SDL_CreateRenderer: %s\n", SDL_GetError()); return 1; }
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);

    if (shot) {
        if (!loadFile(argv[2])) { fprintf(stderr, "%s\n", message.c_str()); return 1; }
        layoutAll();
        if (argc >= 5) scrollY = atoi(argv[4]);
        render();
        SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, winW, winH, 32, SDL_PIXELFORMAT_ARGB8888);
        SDL_RenderReadPixels(ren, nullptr, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch);
        IMG_SavePNG(s, argv[3]);
        SDL_FreeSurface(s);
        printf("doc height %d\n", docH);
        return 0;
    }

    if (argc >= 2) { if (!loadFile(argv[1])) { newTemplate(); filePath = argv[1]; } }
    else newTemplate();
    if (filePath.empty()) setMsg("New article. Press F1 for the keyboard shortcuts.");
    updateTitle();
    SDL_StartTextInput();

    while (running) {
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, (hoverBtn >= 0 && !tipHidden) || findHover >= 0 ? 100 : 1000)) {
            handleEvent(e);
            while (running && SDL_PollEvent(&e)) handleEvent(e);
        }
        if (running) render();
    }
    TTF_Quit();
    IMG_Quit();
    SDL_Quit();
    return 0;
}
