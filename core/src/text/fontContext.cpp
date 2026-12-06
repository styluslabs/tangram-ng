#include "text/fontContext.h"

#include "log.h"
#include "platform.h"

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <locale>
#include <memory>

#ifdef FONTCONTEXT_STB
#include "fontstash.h"
#ifdef FONS_WPATH
#include <codecvt>
#endif
#else
#include "alfons/alfons.h"
#include "alfons/atlas.h"
#include "alfons/font.h"
#include "alfons/fontManager.h"
#include "alfons/inputSource.h"
#include "alfons/lineLayout.h"
#include "alfons/textBatch.h"
#include "alfons/textShaper.h"
#include "unicode/brkiter.h"
#include "unicode/locid.h"
#include "unicode/schriter.h"
#include "unicode/unistr.h"
#include <unordered_map>
#define SDF_IMPLEMENTATION
#include "sdf.h"
#endif

#define SDF_WIDTH 6

namespace Tangram {

// Alignments to lay out wrapped text for: explicit alignment plus those implied by anchor fallbacks
static std::array<bool, 3> textAlignments(const TextStyle::Parameters& _params) {
    std::array<bool, 3> alignments = {};
    if (_params.align != TextLabelProperty::Align::none) {
        alignments[int(_params.align)] = true;
    }
    for (int i = 0; i < _params.labelOptions.anchors.count; i++) {
        auto anchor = _params.labelOptions.anchors[i];
        TextLabelProperty::Align alignment = TextLabelProperty::alignFromAnchor(anchor);
        if (alignment != TextLabelProperty::Align::none) {
            alignments[int(alignment)] = true;
        }
    }
    return alignments;
}

#ifdef FONTCONTEXT_STB

// fontstash + stb_truetype backend
// - Getting rid of harfbuzz-icu-freetype saves about 3 MB in Release build (8.4 -> 5.6 MB)
// - Tangram-ES previously did use fontstash, see 1d5983905871d0ed393f4d2e33104d76edcbf922
// - harfbuzz backend uses 3 discrete raster sizes and picks the one closest to requested size, with
//  fontScale = requested/actual size; we use a single raster size for SDF glyphs and fontScale = 1

// implemented by the app (or platforms/common/user_fns.cpp) to customize SDF glyph rendering
FONScontext* userCreateFontstash(FONSparams* params, int atlasFontPx);

constexpr int atlasFontPx = 32;  // should be roughly 2x max font size (em size) used

// UTF-8 <-> code points for text transform; returns false for invalid UTF-8
static bool decodeUtf8(const std::string& _str, std::u32string& _out) {
    _out.clear();
    for (size_t ii = 0; ii < _str.size();) {
        uint8_t c = _str[ii];
        int len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (!len || ii + len > _str.size()) { return false; }
        char32_t cp = len == 1 ? c : c & (0x7F >> len);
        for (int jj = 1; jj < len; ++jj) {
            uint8_t cc = _str[ii + jj];
            if ((cc >> 6) != 0x2) { return false; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        _out.push_back(cp);
        ii += len;
    }
    return true;
}

static std::string encodeUtf8(const std::u32string& _str) {
    std::string out;
    out.reserve(_str.size());
    for (char32_t cp : _str) {
        if (cp < 0x80) { out.push_back(char(cp)); }
        else if (cp < 0x800) {
            out.push_back(char(0xC0 | (cp >> 6)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(char(0xE0 | (cp >> 12)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(char(0xF0 | (cp >> 18)));
            out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(char(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

static const std::locale& userLocale() {
    static const std::locale loc = []() {
        try { return std::locale(""); } catch (...) { return std::locale::classic(); }
    }();
    return loc;
}

// case mapping with the user's locale; code points not representable as wchar_t are left unchanged
static void applyTextTransform(TextLabelProperty::Transform _transform, std::string& _string) {
    if (_transform == TextLabelProperty::Transform::none) { return; }
    std::u32string str;
    if (!decodeUtf8(_string, str)) { return; }
    const std::locale& loc = userLocale();
    auto map = [&](char32_t c, bool upper) -> char32_t {
        if (c > char32_t(WCHAR_MAX)) { return c; }
        return upper ? std::toupper(wchar_t(c), loc) : std::tolower(wchar_t(c), loc);
    };
    switch (_transform) {
    case TextLabelProperty::Transform::capitalize: {
        bool wasSpace = true;
        for (auto& c : str) {
            if (wasSpace) { c = map(c, true); }
            wasSpace = c <= char32_t(WCHAR_MAX) && std::isspace(wchar_t(c), loc);
        }
        break;
    }
    case TextLabelProperty::Transform::lowercase:
        for (auto& c : str) { c = map(c, false); }
        break;
    case TextLabelProperty::Transform::uppercase:
        for (auto& c : str) { c = map(c, true); }
        break;
    default:
        break;
    }
    _string = encodeUtf8(str);
}

struct FontContext::Backend {
    FontContext& ctx;
    FONScontext* fons = nullptr;
    std::vector<std::vector<char>> sources;
    int numFallbacks = 0;

    Backend(FontContext& _ctx);
    ~Backend();
    int loadFontSource(const std::string& _name, const FontSourceHandle& _source);
    bool addFallbackFont(const FontSourceHandle& _source);

    // caller must hold m_fontMutex
    void addFont(const FontDescription& _ft, std::vector<char>&& _source);

    FontHandle getFont(const std::string& _family, const std::string& _style,
                       const std::string& _weight, float _size);

    // caller must hold m_fontMutex; locks m_textureMutex
    int addTexture();

    // copy dirty region of fontstash atlas to GlyphTextures; caller must hold both mutexes
    void flushTextTexture();
    void updateTextures(RenderState& rs);
    void releaseFonts();
    void initState(FONSstate& _state, const TextStyle::Parameters& _params);

    bool layoutLine(const TextStyle::Parameters& _params, float x, float y,
                    const char* start, const char* end, std::vector<GlyphQuad>& _quads);

    int layoutMultiline(const TextStyle::Parameters& _params, const std::string& _text,
                        TextLabelProperty::Align _align, std::vector<GlyphQuad>& _quads);

    // caller must hold m_fontMutex; _size and _offset (to center glyphs around 0,0) are set if quads added
    bool layoutText(TextStyle::Parameters& _params, std::vector<GlyphQuad>& _quads,
                    glm::vec2& _size, glm::vec2& _offset, TextRange& _textRanges);

    // caller must hold m_textureMutex
    void clearUnusedAtlases() {}
};

FontContext::Backend::Backend(FontContext& _ctx) : ctx(_ctx) {
    FONSparams params;
    memset(&params, 0, sizeof(FONSparams));
    params.flags = FONS_SDF | FONS_ZERO_TOPLEFT;  //FONS_DELAY_LOAD;
    params.sdfPadding = SDF_WIDTH * 2;  // assumes pixel scale = 2
    params.sdfPixelDist = 128.0f/SDF_WIDTH/2;  // assumes pixel scale = 2
    params.atlasBlockHeight = GlyphTexture::size;
    params.notDefCodePt = 0xFE56;  // small '?' - default notdef glyph is too prominent
    fons = userCreateFontstash(&params, atlasFontPx);
    fonsResetAtlas(fons, GlyphTexture::size, GlyphTexture::size, atlasFontPx);
    ctx.m_textures.push_back(std::make_unique<GlyphTexture>());
}

FontContext::Backend::~Backend() {
    fonsDeleteInternal(fons);
}

int FontContext::Backend::loadFontSource(const std::string& _name, const FontSourceHandle& _source) {
    if (_source.tag == FontSourceHandle::FontPath) {
#ifdef FONS_WPATH
        static std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>, wchar_t> cv;
        return fonsAddFont(fons, _name.c_str(), (char*)cv.from_bytes(_source.fontPath.string()).data());
#else
        return fonsAddFont(fons, _name.c_str(), _source.fontPath.string().c_str());
#endif
    }
    if (_source.tag == FontSourceHandle::FontLoader) {
        auto fontData = _source.fontLoader();
        if (fontData.size() > 0) {
            int font = fonsAddFontMem(fons, _name.c_str(), (unsigned char*)fontData.data(), fontData.size(), 0);
            sources.push_back(std::move(fontData));
            return font;
        }
    }
    // use FontSourceHandle::FontLoader for macOS/iOS (FontName not supported) - see appleFontFace.mm
    return -1;
}

bool FontContext::Backend::addFallbackFont(const FontSourceHandle& _source) {
    std::string name = numFallbacks ? "default-" + std::to_string(numFallbacks) : "default_400_regular";
    int fontid = loadFontSource(name, _source);
    if (fontid < 0) {
        LOGW("Error loading fallback font %s", _source.fontPath.string().c_str());
        return false;
    }
    fonsAddFallbackFont(fons, -1, fontid);  // add as global fallback
    ++numFallbacks;
    return true;
}

void FontContext::Backend::addFont(const FontDescription& _ft, std::vector<char>&& _source) {
    int font = fonsAddFontMem(fons, _ft.alias.c_str(), (unsigned char*)_source.data(), _source.size(), 0);
    if (font < 0) { LOGW("Error adding font %s", _ft.alias.c_str()); }
    // keep data since fontstash does not copy it
    sources.push_back(std::move(_source));
}

FontHandle FontContext::Backend::getFont(const std::string& _family, const std::string& _style,
                                         const std::string& _weight, float _size) {
    {
        std::lock_guard<std::mutex> lock(ctx.m_fontMutex);

        std::string alias = FontDescription::Alias(_family, _style, _weight);
        int font = fonsGetFontByName(fons, alias.c_str());
        if (font >= 0) { return font + 1; }

        auto systemFontHandle = ctx.m_platform.systemFont(_family, _weight, _style);
        font = loadFontSource(alias, systemFontHandle);
        if (font >= 0) { return font + 1; }
    }
    if (_family != "default") { return getFont("default", _style, _weight, _size); }
    if (_weight != "normal" && _weight != "400") { return getFont("default", _style, "400", _size); }
    if (_style != "regular") { return getFont("default", "regular", "400", _size); }
    return 0;
}

int FontContext::Backend::addTexture() {
    std::lock_guard<std::mutex> lock(ctx.m_textureMutex);
    if (ctx.m_textures.size() == max_textures) {
        LOGE("Way too many glyph textures!");
        return -1;
    }
    // flushTextTexture() not necessary since we are just expanding texture
    int iw = GlyphTexture::size, ih = GlyphTexture::size;
    ctx.m_textures.push_back(std::make_unique<GlyphTexture>());
    fonsGetAtlasSize(fons, &iw, &ih, NULL);
    fonsExpandAtlas(fons, iw, ih + GlyphTexture::size);
    return ctx.m_textures.size() - 1;
}

void FontContext::Backend::flushTextTexture() {
    if (ctx.m_textures.empty()) { return; }
    int dirty[4];
    if (!fonsValidateTexture(fons, dirty)) { return; }
    int iw, ih;
    auto fonsData = (const unsigned char*)fonsGetTextureData(fons, &iw, &ih);
    int y0 = dirty[1], y1 = dirty[3];
    int blockh = GlyphTexture::size;
    int firsttex = y0/blockh, lasttex = (y1 - 1)/blockh;
    for (int texidx = firsttex; texidx <= lasttex; ++texidx) {
        int y0tex = std::max(0, y0 - blockh*texidx);
        int y1tex = std::min(y1 - blockh*texidx, blockh);
        unsigned char* texData = ctx.m_textures[texidx]->buffer();
        unsigned char* dst = &texData[iw*y0tex];
        const unsigned char* src = &fonsData[iw*y0tex + iw*blockh*texidx];
        std::memcpy(dst, src, iw*(y1tex - y0tex));
        ctx.m_textures[texidx]->setRowsDirty(y0tex, (y1tex - y0tex));
    }
}

void FontContext::Backend::updateTextures(RenderState& rs) {
    std::lock_guard<std::mutex> fontlock(ctx.m_fontMutex);  // needed for flushTextTexture()
    std::lock_guard<std::mutex> texlock(ctx.m_textureMutex);
    flushTextTexture();
    for (auto& gt : ctx.m_textures) { gt->bind(rs, 0); }
}

void FontContext::Backend::releaseFonts() {
    std::lock_guard<std::mutex> fontlock(ctx.m_fontMutex);
    std::lock_guard<std::mutex> texlock(ctx.m_textureMutex);
    fonsResetAtlas(fons, GlyphTexture::size, GlyphTexture::size, atlasFontPx);
    ctx.m_textures.clear();
    ctx.m_textures.push_back(std::make_unique<GlyphTexture>());
    ctx.m_atlasRefCount = {{0}};
}

void FontContext::Backend::initState(FONSstate& _state, const TextStyle::Parameters& _params) {
    fonsInitState(fons, &_state);
    fonsSetFont(&_state, _params.font - 1);
    fonsSetSize(&_state, fonsEmSizeToSize(&_state, _params.fontSize));
}

bool FontContext::Backend::layoutLine(const TextStyle::Parameters& _params, float x, float y,
                                      const char* start, const char* end, std::vector<GlyphQuad>& _quads) {
    if (start == end) { return false; }
    FONSstate state;
    FONStextIter iter, prevIter;
    FONSquad q;
    const float pos_scale = TextVertex::position_scale;

    int iw, ih;
    initState(state, _params);
    fonsSetBlur(&state, _params.strokeWidth);  // pads quads by strokeWidth

    fonsGetAtlasSize(fons, &iw, &ih, NULL);
    fonsTextIterInit(&state, &iter, x, y, start, end, FONS_GLYPH_BITMAP_REQUIRED);
    prevIter = iter;
    while (fonsTextIterNext(&state, &iter, &q)) {
        if (iter.prevGlyphIndex == -1) { // can not retrieve glyph?
            if (addTexture() < 0) { break; }
            fonsGetAtlasSize(fons, &iw, &ih, NULL);
            iter = prevIter;
            fonsTextIterNext(&state, &iter, &q); // try again
            if (iter.prevGlyphIndex == -1) { break; } // still can not find glyph?
        }
        prevIter = iter;

        // tangram uses integers for position (coord * pos_scale) and tex coords (pixels)!
        int x0 = int(q.x0 * pos_scale + 0.5f), y0 = int(q.y0 * pos_scale + 0.5f);
        int x1 = int(q.x1 * pos_scale + 0.5f), y1 = int(q.y1 * pos_scale + 0.5f);
        int texidx = int(q.t1*(ih/GlyphTexture::size));
        int s0 = int(q.s0 * iw), t0 = int(q.t0 * ih) - texidx*GlyphTexture::size;
        int s1 = int(q.s1 * iw), t1 = int(q.t1 * ih) - texidx*GlyphTexture::size;
        _quads.push_back({size_t(texidx),
                {{{x0, y0}, {s0, t0}},
                 {{x0, y1}, {s0, t1}},
                 {{x1, y0}, {s1, t0}},
                 {{x1, y1}, {s1, t1}}}});
    }
    return true;
}

int FontContext::Backend::layoutMultiline(const TextStyle::Parameters& _params, const std::string& _text,
                                          TextLabelProperty::Align _align, std::vector<GlyphQuad>& _quads) {
    FONSstate state;
    std::vector<FONStextRow> rows(_params.maxLines > 0 ? _params.maxLines : 10);
    const char* start = _text.c_str();
    const char* end = start + _text.size();
    initState(state, _params);
    // pass negative integer for line width to use max chars instead of max width
    float maxChars = std::min(1U << 24, _params.maxLineWidth);
    size_t nrows = fonsBreakLines(&state, start, end, -maxChars, rows.data(), rows.size());
    if (!nrows) { return 0; }
    rows.resize(nrows);

    float maxRowWidth = 0;
    for (auto& row : rows) {
        maxRowWidth = std::max(maxRowWidth, row.width);
    }

    float x = 0, y = 0;
    for (size_t ii = 0; ii < nrows; ++ii) {
        if (_align == TextLabelProperty::Align::right) {
            x = maxRowWidth - rows[ii].width;
        } else if (_align == TextLabelProperty::Align::center) {
            x = maxRowWidth*0.5f - rows[ii].width*0.5f;
        } else {
            x = 0;
        }

        if (ii == nrows - 1 && rows[ii].end < end) {
            std::string lastRow(rows[ii].start, rows[ii].end);
            lastRow.append("\xE2\x80\xA6");  // U+2026 ellipsis (UTF-8)
            layoutLine(_params, x, y, lastRow.c_str(), lastRow.c_str() + lastRow.size(), _quads);
            break;
        }

        layoutLine(_params, x, y, rows[ii].start, rows[ii].end, _quads);
        // -miny is ascent above baseline; should we also add rows[ii].maxy?
        if (ii < nrows - 1) { y += -rows[ii+1].miny + _params.lineSpacing; }
    }
    return nrows;
}

bool FontContext::Backend::layoutText(TextStyle::Parameters& _params, std::vector<GlyphQuad>& _quads,
                                      glm::vec2& _size, glm::vec2& _offset, TextRange& _textRanges) {

    std::string text = _params.text;
    applyTextTransform(_params.transform, text);
    _params.fontScale = 1.f;
    _params.hasComplexShaping = false;  // no shaping support

    size_t quadsStart = _quads.size();
    if (_params.wordWrap) {
        auto alignments = textAlignments(_params);
        // draw for each alternative alignment
        for (size_t i = 0; i < 3; i++) {
            int rangeStart = _quads.size();
            if (!alignments[i]) {
                _textRanges[i] = Range(rangeStart, 0);
                continue;
            }
            int numLines = layoutMultiline(_params, text, TextLabelProperty::Align(i), _quads);
            int rangeEnd = _quads.size();
            _textRanges[i] = Range(rangeStart, rangeEnd - rangeStart);
            // For single line text alignments are the same
            if (i == 0 && numLines == 1) {
                _textRanges[1] = Range(rangeEnd, 0);
                _textRanges[2] = Range(rangeEnd, 0);
                break;
            }
        }
    } else {
        layoutLine(_params, 0, 0, text.c_str(), NULL, _quads);
        int rangeEnd = _quads.size();
        _textRanges[0] = Range(quadsStart, rangeEnd - quadsStart);
        _textRanges[1] = Range(rangeEnd, 0);
        _textRanges[2] = Range(rangeEnd, 0);
    }

    if (quadsStart == _quads.size()) { return false; }  // no glyphs

    isect2d::AABB<glm::vec2> aabb;
    for (auto it = _quads.begin() + quadsStart; it != _quads.end(); ++it) {
        aabb.include(it->quad[0].pos.x, it->quad[0].pos.y);
        aabb.include(it->quad[3].pos.x, it->quad[3].pos.y);  // 4th vertex is opposite 1st (!)
    }
    float width = aabb.max.x - aabb.min.x;
    float height = aabb.max.y - aabb.min.y;
    _size = glm::vec2(width/TextVertex::position_scale, height/TextVertex::position_scale);
    _offset = glm::vec2(aabb.min.x + width/2, aabb.min.y + height/2);
    return true;
}

#else  // harfbuzz-icu-freetype backend via alfons

#define MIN_LINE_WIDTH 4

class TextWrapper {
public:
    float getShapeRangeWidth(const alfons::LineLayout& _line);

    void clearWraps() { m_lineWraps.clear(); }

    /* Wrap an Alfons line layout, and draw the glyph quads to the TextBatch.
     * _batch the text batch on which the mesh callback and atlas callback would be triggered
     * _line the alfons LineLayout containing the glyph shapes and their related codepoints
     * _maxWidth the maximum line width
     * _alignment align text (center, left, right)
     * _metrics out: text extents
     */
    int draw(alfons::TextBatch& _batch, float _maxWidth, const alfons::LineLayout& _line,
             TextLabelProperty::Align _alignment, float _lineSpacing,
             alfons::LineMetrics& _metrics);

private:
    std::vector<std::pair<int,float>> m_lineWraps;
};

float TextWrapper::getShapeRangeWidth(const alfons::LineLayout& _line) {
    float maxWidth = 0;

    float lineWidth = 0;
    size_t charCount = 0;
    size_t shapeCount = 0;

    float lastWidth = 0;
    size_t lastShape = 0;
    size_t lastChar = 0;

    for (auto it = _line.shapes().begin(), end = _line.shapes().end(); it != end; it++) {

        auto &shape = *it;

        charCount++;
        shapeCount++;
        lineWidth += _line.advance(shape);

        if (shape.mustBreak) {
            lastWidth = lineWidth;

            // Append shapes of current glyph cluster
            while ((it+1 != end) && !(it+1)->cluster) {
                it++;
                lineWidth += _line.advance(*it);
                shapeCount++;
            }

            lastChar = charCount;
            lastShape = shapeCount;

            auto& endShape = _line.shapes()[lastShape-1];

            if (endShape.isSpace) {
                lineWidth -= _line.advance(endShape);
                lastWidth -= _line.advance(endShape);
            }

            m_lineWraps.emplace_back(lastShape, lastWidth);
            maxWidth = std::max(maxWidth, lastWidth);

            lineWidth -= lastWidth;
            charCount -= lastChar;
        }
    }

    if (charCount > 0) {
        m_lineWraps.emplace_back(shapeCount, lineWidth);
        maxWidth = std::max(maxWidth, lineWidth);
    }

    return maxWidth;
}

int TextWrapper::draw(alfons::TextBatch& _batch, float _maxWidth, const alfons::LineLayout& _line,
                      TextLabelProperty::Align _alignment, float _lineSpacing,
                      alfons::LineMetrics& _layoutMetrics) {
    size_t shapeStart = 0;
    glm::vec2 position{};

    for (auto wrap : m_lineWraps) {
        alfons::LineMetrics lineMetrics;

        switch(_alignment) {
            case TextLabelProperty::Align::center:
            case TextLabelProperty::Align::none:
                position.x = (_maxWidth - wrap.second) * 0.5;
                break;
            case TextLabelProperty::Align::right:
                position.x = (_maxWidth - wrap.second);
                break;
            default:
                position.x = 0;
        }

        size_t shapeEnd = wrap.first;

        // Draw line quads
        _batch.drawShapeRange(_line, shapeStart, shapeEnd, position, lineMetrics);

        shapeStart = shapeEnd;

        // FIXME hardcoded value for SDF radius 6
        float height = lineMetrics.height();
        height -= (2 * 6) * _line.scale(); // substract glyph padding
        height += _lineSpacing; // add some custom line offset

        position.y += height;

        _layoutMetrics.addExtents(lineMetrics.aabb);
    }

    return int(m_lineWraps.size());
}

static void applyTextTransform(TextLabelProperty::Transform _transform, icu::UnicodeString& _string) {

    icu::Locale loc("en");

    switch (_transform) {
    case TextLabelProperty::Transform::capitalize: {
        UErrorCode status{U_ZERO_ERROR};
        auto *wordIterator = icu::BreakIterator::createWordInstance(loc, status);

        if (U_SUCCESS(status)) { _string.toTitle(wordIterator); }

        delete wordIterator;
        break;
    }
    case TextLabelProperty::Transform::lowercase:
        _string.toLower(loc);
        break;
    case TextLabelProperty::Transform::uppercase:
        _string.toUpper(loc);
        break;
    default:
        break;
    }
}

static bool isComplexShapingScript(const icu::UnicodeString& _text) {

    // Taken from:
    // https://github.com/tangrams/tangram/blob/labels-rebase/src/styles/text/canvas_text.js#L538-L553
    // See also http://r12a.github.io/scripts/featurelist/

    icu::StringCharacterIterator iterator(_text);
    for (UChar c = iterator.first(); c != icu::CharacterIterator::DONE; c = iterator.next()) {
        if ((c >= u'\u0600' && c <= u'\u06FF') ||  // Arabic
            (c >= u'\u1800' && c <= u'\u18AF')) {  // Mongolian
            return true;
        }
    }
    return false;
}

struct FontContext::Backend : public alfons::TextureCallback {

    struct ScratchBuffer : public alfons::MeshCallback {
        void drawGlyph(const alfons::Quad& q, const alfons::AtlasGlyph& altasGlyph) override {}
        void drawGlyph(const alfons::Rect& q, const alfons::AtlasGlyph& atlasGlyph) override;
        std::vector<GlyphQuad>* quads;
    };

    static const std::vector<float> s_fontRasterSizes;

    FontContext& ctx;
    ScratchBuffer m_scratch;
    std::vector<unsigned char> m_sdfBuffer;
    alfons::GlyphAtlas m_atlas;
    alfons::FontManager m_alfons;
    std::array<std::shared_ptr<alfons::Font>, 3> m_font;
    // FontHandle is index + 1 into m_handles
    std::vector<std::shared_ptr<alfons::Font>> m_handles;
    std::unordered_map<alfons::Font*, FontHandle> m_handleIds;
    // TextShaper to create <LineLayout> for a given text and Font
    alfons::TextShaper m_shaper;
    // TextBatch to 'draw' <LineLayout>s, i.e. creating glyph textures and glyph quads.
    // It is intialized with a TextureCallback implemented by Backend for adding glyph
    // textures and a MeshCallback implemented by ScratchBuffer for adding glyph quads.
    alfons::TextBatch m_batch;
    TextWrapper m_textWrapper;

    Backend(FontContext& _ctx);
    static alfons::InputSource inputSource(const FontSourceHandle& _source);
    bool addFallbackFont(const FontSourceHandle& _source);

    // caller must hold m_fontMutex
    void addFont(const FontDescription& _ft, std::vector<char>&& _data);
    FontHandle handle(const std::shared_ptr<alfons::Font>& _font);

    FontHandle getFont(const std::string& _family, const std::string& _style,
                       const std::string& _weight, float _size);

    /* Called from alfons when a texture atlas needs to be created, with m_fontMutex held
     * Triggered from layoutText() on tile-worker threads
     */
    void addTexture(alfons::AtlasID id, uint16_t width, uint16_t height) override;

    /* Called from alfons when a glyph needs to be added the the atlas identified by id, with
     *  m_fontMutex held.  Triggered from layoutText() on tile-worker threads
     */
    void addGlyph(alfons::AtlasID id, uint16_t gx, uint16_t gy, uint16_t gw, uint16_t gh,
                  const unsigned char* src, uint16_t pad) override;

    void updateTextures(RenderState& rs);
    void releaseFonts();

    // caller must hold m_fontMutex; _size and _offset (to center glyphs around 0,0) are set if quads added
    bool layoutText(TextStyle::Parameters& _params, std::vector<GlyphQuad>& _quads,
                    glm::vec2& _size, glm::vec2& _offset, TextRange& _textRanges);

    // caller must hold m_textureMutex
    void clearUnusedAtlases();
};

FontContext::Backend::Backend(FontContext& _ctx) :
    ctx(_ctx),
    m_atlas(*this, GlyphTexture::size, _ctx.m_sdfRadius),
    m_batch(m_atlas, m_scratch) {

    for (size_t i = 0; i < s_fontRasterSizes.size(); i++) {
        m_font[i] = m_alfons.addFont("default", s_fontRasterSizes[i]);
    }
}

alfons::InputSource FontContext::Backend::inputSource(const FontSourceHandle& _source) {
    switch (_source.tag) {
    case FontSourceHandle::FontPath: return alfons::InputSource(_source.fontPath.path());
    case FontSourceHandle::FontName: return alfons::InputSource(_source.fontName, true);
    case FontSourceHandle::FontLoader: return alfons::InputSource(_source.fontLoader);
    default: return alfons::InputSource();
    }
}

bool FontContext::Backend::addFallbackFont(const FontSourceHandle& _source) {
    if (_source.tag == FontSourceHandle::None) {
        LOGD("Invalid fallback font: FontSourceHandle::None");
        return false;
    }
    alfons::InputSource source = inputSource(_source);
    for (size_t i = 0; i < s_fontRasterSizes.size(); i++) {
        m_font[i]->addFace(m_alfons.addFontFace(source, s_fontRasterSizes[i]));
    }
    return true;
}

void FontContext::Backend::addFont(const FontDescription& _ft, std::vector<char>&& _data) {
    for (size_t i = 0; i < s_fontRasterSizes.size(); i++) {
        if (auto font = m_alfons.getFont(_ft.alias, s_fontRasterSizes[i])) {
            // note that this approach results in TTF data being parsed multiple times
            font->addFace(m_alfons.addFontFace(alfons::InputSource(_data), s_fontRasterSizes[i]));

            // add fallbacks from default font
            if (m_font[i]) { font->addFaces(*m_font[i]); }
        }
    }
}

FontHandle FontContext::Backend::handle(const std::shared_ptr<alfons::Font>& _font) {
    auto it = m_handleIds.find(_font.get());
    if (it != m_handleIds.end()) { return it->second; }
    m_handles.push_back(_font);
    FontHandle id = FontHandle(m_handles.size());
    m_handleIds.emplace(_font.get(), id);
    return id;
}

FontHandle FontContext::Backend::getFont(const std::string& _family, const std::string& _style,
                                         const std::string& _weight, float _size) {

    // Pick the smallest font that does not scale down too much
    float fontSize = s_fontRasterSizes.back();
    size_t sizeIndex = s_fontRasterSizes.size() - 1;

    auto fontSizeItr = std::lower_bound(s_fontRasterSizes.begin(), s_fontRasterSizes.end(), _size);
    if (fontSizeItr != s_fontRasterSizes.end()) {
        fontSize = *fontSizeItr;
        sizeIndex = fontSizeItr - s_fontRasterSizes.begin();
    }

    std::lock_guard<std::mutex> lock(ctx.m_fontMutex);

    auto font = m_alfons.getFont(FontDescription::Alias(_family, _style, _weight), fontSize);
    if (font->hasFaces()) { return handle(font); }

    // First, try to load from the system fonts.
    bool useFallbackFont = false;
    auto systemFontHandle = ctx.m_platform.systemFont(_family, _weight, _style);

    alfons::InputSource source;

    switch (systemFontHandle.tag) {
        case FontSourceHandle::FontPath:
        case FontSourceHandle::FontName:
            source = inputSource(systemFontHandle);
            break;
        case FontSourceHandle::FontLoader:
        {
            auto& loader = systemFontHandle.fontLoader;
            auto fontData = loader();
            if (fontData.size() > 0) {
                source = alfons::InputSource(loader);
            } else {
                useFallbackFont = true;
            }
            break;
        }
        case FontSourceHandle::None:
        default:
            useFallbackFont = true;
    }

    if (!useFallbackFont) {
        font->addFace(m_alfons.addFontFace(source, fontSize));
    } else {
        LOGD("Using fallback font for Family: %s, Style: %s, Weight: %s, Size %f",
             _family.c_str(), _style.c_str(), _weight.c_str(), _size);
    }
    // Add fallbacks from default font.
    if (m_font[sizeIndex]) {
        font->addFaces(*m_font[sizeIndex]);
    }

    return handle(font);
}

void FontContext::Backend::addTexture(alfons::AtlasID id, uint16_t width, uint16_t height) {
    std::lock_guard<std::mutex> lock(ctx.m_textureMutex);

    if (ctx.m_textures.size() == max_textures) {
        LOGE("Way too many glyph textures!");
        return;
    }
    ctx.m_textures.push_back(std::make_unique<GlyphTexture>());
}

void FontContext::Backend::addGlyph(alfons::AtlasID id, uint16_t gx, uint16_t gy, uint16_t gw, uint16_t gh,
                                    const unsigned char* src, uint16_t pad) {

    std::lock_guard<std::mutex> lock(ctx.m_textureMutex);

    if (id >= max_textures) { return; }

    auto texData = ctx.m_textures[id]->buffer();
    auto& texture = ctx.m_textures[id];

    size_t stride = GlyphTexture::size;
    size_t width =  GlyphTexture::size;

    unsigned char* dst = &texData[(gx + pad) + (gy + pad) * stride];

    for (size_t y = 0, pos = 0; y < gh; y++, pos += gw) {
        std::memcpy(dst + (y * stride), src + pos, gw);
    }

    dst = &texData[size_t(gx) + (size_t(gy) * width)];
    gw += pad * 2;
    gh += pad * 2;

    size_t bytes = size_t(gw) * size_t(gh) * sizeof(float) * 3;
    if (m_sdfBuffer.size() < bytes) {
        m_sdfBuffer.resize(bytes);
    }

    sdfBuildDistanceFieldNoAlloc(dst, width, ctx.m_sdfRadius,
                                 dst, gw, gh, width,
                                 &m_sdfBuffer[0]);

    texture->setRowsDirty(gy, gh);
}

void FontContext::Backend::updateTextures(RenderState& rs) {
    std::lock_guard<std::mutex> lock(ctx.m_textureMutex);
    for (auto& gt : ctx.m_textures) { gt->bind(rs, 0); }
}

void FontContext::Backend::releaseFonts() {
    std::lock_guard<std::mutex> lock(ctx.m_fontMutex);
    // Unload Freetype and Harfbuzz resources for all font faces
    m_alfons.unload();
}

bool FontContext::Backend::layoutText(TextStyle::Parameters& _params, std::vector<GlyphQuad>& _quads,
                                      glm::vec2& _size, glm::vec2& _offset, TextRange& _textRanges) {

    if (!_params.font || size_t(_params.font) > m_handles.size()) { return false; }
    auto& font = m_handles[_params.font - 1];

    auto text = icu::UnicodeString::fromUTF8(_params.text);
    applyTextTransform(_params.transform, text);
    _params.hasComplexShaping = isComplexShapingScript(text);
    // Scale factor by which the texture glyphs are scaled to match fontSize
    _params.fontScale = _params.fontSize / font->size();

    alfons::LineLayout line = m_shaper.shapeICU(font, text, MIN_LINE_WIDTH,
                                                _params.wordWrap ? _params.maxLineWidth : 0);

    if (line.missingGlyphs() || line.shapes().size() == 0) {
        // Nothing to do!
        return false;
    }

    line.setScale(_params.fontScale);

    // m_batch.drawShapeRange() calls Backend's TextureCallback for new glyphs
    // and MeshCallback (drawGlyph) for vertex quads of each glyph in LineLayout.

    m_scratch.quads = &_quads;

    size_t quadsStart = _quads.size();
    alfons::LineMetrics metrics;

    if (_params.wordWrap) {
        auto alignments = textAlignments(_params);
        m_textWrapper.clearWraps();

        if (_params.maxLines != 0) {
            uint32_t numLines = 0;
            int pos = 0;
            int max = line.shapes().size();

            for (auto& shape : line.shapes()) {
                pos++;
                if (shape.mustBreak) {
                    numLines++;
                    if (numLines >= _params.maxLines && pos < max) {
                        shape.mustBreak = false;
                        line.removeShapes(shape.isSpace ? pos-1 : pos, max);

                        auto ellipsis = m_shaper.shape(font, "\xE2\x80\xA6");  // U+2026 ellipsis (UTF-8)
                        line.addShapes(ellipsis.shapes());
                        break;
                    }
                }
            }
        }

        float width = m_textWrapper.getShapeRangeWidth(line);

        for (size_t i = 0; i < 3; i++) {

            int rangeStart = m_scratch.quads->size();
            if (!alignments[i]) {
                _textRanges[i] = Range(rangeStart, 0);
                continue;
            }
            int numLines = m_textWrapper.draw(m_batch, width, line, TextLabelProperty::Align(i),
                                              _params.lineSpacing, metrics);
            int rangeEnd = m_scratch.quads->size();

            _textRanges[i] = Range(rangeStart, rangeEnd - rangeStart);

            // For single line text alignments are the same
            if (i == 0 && numLines == 1) {
                _textRanges[1] = Range(rangeEnd, 0);
                _textRanges[2] = Range(rangeEnd, 0);
                break;
            }
        }
    } else {
        glm::vec2 position(0);
        int rangeStart = m_scratch.quads->size();
        m_batch.drawShapeRange(line, 0, line.shapes().size(), position, metrics);
        int rangeEnd = m_scratch.quads->size();

        _textRanges[0] = Range(rangeStart, rangeEnd - rangeStart);

        _textRanges[1] = Range(rangeEnd, 0);
        _textRanges[2] = Range(rangeEnd, 0);
    }

    if (quadsStart == _quads.size()) { return false; }  // no glyphs

    // TextLabel parameter: Dimension
    float width = metrics.aabb.z - metrics.aabb.x;
    float height = metrics.aabb.w - metrics.aabb.y;
    _size = glm::vec2(width, height);

    // Offset to center all glyphs around 0/0
    _offset = glm::vec2((metrics.aabb.x + width * 0.5) * TextVertex::position_scale,
                        (metrics.aabb.y + height * 0.5) * TextVertex::position_scale);
    return true;
}

void FontContext::Backend::clearUnusedAtlases() {
    for (size_t i = 0; i < ctx.m_textures.size(); i++) {
        if (ctx.m_atlasRefCount[i] == 0) {
            m_atlas.clear(i);
            std::memset(ctx.m_textures[i]->buffer(), 0, GlyphTexture::size * GlyphTexture::size);
        }
    }
}

const std::vector<float> FontContext::Backend::s_fontRasterSizes = { 16, 28, 40 };

void FontContext::Backend::ScratchBuffer::drawGlyph(const alfons::Rect& q, const alfons::AtlasGlyph& atlasGlyph) {
    if (atlasGlyph.atlas >= max_textures) { return; }

    auto& g = *atlasGlyph.glyph;

    quads->push_back({
            atlasGlyph.atlas,
            {{glm::vec2{q.x1, q.y1} * TextVertex::position_scale, {g.u1, g.v1}},
             {glm::vec2{q.x1, q.y2} * TextVertex::position_scale, {g.u1, g.v2}},
             {glm::vec2{q.x2, q.y1} * TextVertex::position_scale, {g.u2, g.v1}},
             {glm::vec2{q.x2, q.y2} * TextVertex::position_scale, {g.u2, g.v2}}}});
}

#endif  // FONTCONTEXT_STB

// Shared implementation

FontContext::FontContext(Platform& _platform) :
    m_sdfRadius(SDF_WIDTH),
    m_platform(_platform),
    m_backend(std::make_unique<Backend>(*this)) {}

FontContext::~FontContext() {}

void FontContext::setPixelScale(float _scale) {
    m_sdfRadius = SDF_WIDTH * _scale;
}

void FontContext::loadFonts(const std::vector<FontSourceHandle>& fallbacks) {
    bool added = false;
    for (const auto& fallback : fallbacks) {
        if (!fallback.isValid()) {
            LOGD("Invalid fallback font");
            continue;
        }
        if (m_backend->addFallbackFont(fallback)) { added = true; }
    }
    if (!added) {
        LOGW("No fallback fonts available!");
    }
}

void FontContext::addFont(const FontDescription& _ft, std::vector<char>&& _data) {
    // NB: Synchronize for calls from download thread
    std::lock_guard<std::mutex> lock(m_fontMutex);
    m_backend->addFont(_ft, std::move(_data));
}

FontHandle FontContext::getFont(const std::string& _family, const std::string& _style,
                                const std::string& _weight, float _size) {
    return m_backend->getFont(_family, _style, _weight, _size);
}

bool FontContext::layoutText(TextStyle::Parameters& _params, std::vector<GlyphQuad>& _quads,
                             std::bitset<max_textures>& _refs, glm::vec2& _bbox, TextRange& _textRanges) {

    std::lock_guard<std::mutex> fontlock(m_fontMutex);

    size_t quadsStart = _quads.size();
    glm::vec2 offset(0);
    if (!m_backend->layoutText(_params, _quads, _bbox, offset, _textRanges)) { return false; }

    std::lock_guard<std::mutex> texlock(m_textureMutex);
    for (auto it = _quads.begin() + quadsStart; it != _quads.end(); ++it) {
        if (!_refs[it->atlas]) {
            _refs[it->atlas] = true;
            m_atlasRefCount[it->atlas] += 1;
        }
        it->quad[0].pos -= glm::i16vec2(offset);
        it->quad[1].pos -= glm::i16vec2(offset);
        it->quad[2].pos -= glm::i16vec2(offset);
        it->quad[3].pos -= glm::i16vec2(offset);
    }
    m_backend->clearUnusedAtlases();
    return true;
}

void FontContext::releaseAtlas(std::bitset<max_textures> _refs) {
    if (!_refs.any()) { return; }
    std::lock_guard<std::mutex> lock(m_textureMutex);

    for (size_t i = 0; i < m_textures.size(); i++) {
        if (_refs[i]) { m_atlasRefCount[i] -= 1; }
    }
}

void FontContext::updateTextures(RenderState& rs) {
    m_backend->updateTextures(rs);
}

void FontContext::bindTexture(RenderState& rs, int _id, GLuint _unit) {
    std::lock_guard<std::mutex> lock(m_textureMutex);
    m_textures[_id]->bind(rs, _unit);
}

void FontContext::releaseFonts() {
    m_backend->releaseFonts();
}

}
