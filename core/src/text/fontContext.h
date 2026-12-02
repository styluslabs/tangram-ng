#pragma once

#include "gl/glyphTexture.h"
#include "labels/textLabel.h"
#include "style/textStyle.h"
#include "util/fontDescription.h"

#include <array>
#include <bitset>
#include <memory>
#include <mutex>
#include <vector>

namespace Tangram {

class Platform;

// Glyph atlas management and text layout.  Two backends, selected at compile time in fontContext.cpp:
//  fontstash (FONTCONTEXT_STB; make build only, fontstash.h from nanovgXC) or harfbuzz + ICU + freetype
//  via alfons (CMake build)
class FontContext {

public:
    static constexpr int max_textures = 64;

    FontContext(Platform& _platform);
    ~FontContext();

    void loadFonts(const std::vector<FontSourceHandle>& fallbacks);

    // add font downloaded for scene
    void addFont(const FontDescription& _ft, std::vector<char>&& _data);

    // returns 0 if no font available
    FontHandle getFont(const std::string& _family, const std::string& _style,
                       const std::string& _weight, float _size);

    /* Apply text transform to _params.text, then shape and lay out the text, appending glyph quads to
     *  _quads.  Sets _params.fontScale and _params.hasComplexShaping.  Called on tile-worker threads.
     */
    bool layoutText(TextStyle::Parameters& _params, std::vector<GlyphQuad>& _quads,
                    std::bitset<max_textures>& _refs, glm::vec2& _bbox, TextRange& _textRanges);

    void releaseAtlas(std::bitset<max_textures> _refs);

    /* Update all textures batches, uploads the data to the GPU */
    void updateTextures(RenderState& rs);

    void bindTexture(RenderState& rs, int _id, GLuint _unit);

    size_t glyphTextureCount() {
        std::lock_guard<std::mutex> lock(m_textureMutex);
        return m_textures.size();
    }

    float maxStrokeWidth() { return m_sdfRadius; }

    void setPixelScale(float _scale);

    // called for memory warning or almost out of GlyphTextures; tiles and markers must be rebuilt
    void releaseFonts();

private:
    // backend state and implementation, defined in fontContext.cpp
    struct Backend;

    // if both are needed, always lock m_fontMutex first
    std::mutex m_fontMutex;
    std::mutex m_textureMutex;

    float m_sdfRadius;
    std::array<int, max_textures> m_atlasRefCount = {{0}};
    std::vector<std::unique_ptr<GlyphTexture>> m_textures;
    Platform& m_platform;
    std::unique_ptr<Backend> m_backend;
};

}
