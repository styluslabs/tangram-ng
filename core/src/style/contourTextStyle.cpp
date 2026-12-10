#include "style/contourTextStyle.h"

#include "data/propertyItem.h"
#include "labels/curvedLabel.h"
#include "labels/textLabels.h"
#include "scene/scene.h"
#include "scene/drawRule.h"
#include "style/textStyleBuilder.h"
#include "tile/tile.h"
#include "util/elevationManager.h"
#include "log.h"

#include <algorithm>

namespace Tangram {

class ContourTextStyleBuilder : public TextStyleBuilder {

public:

    ContourTextStyleBuilder(const TextStyle& _style) : TextStyleBuilder(_style) {}

    void setup(const Tile& _tile) override;

    void setup(const Marker& _marker, int zoom) override {
        LOGE("ContourTextStyle cannot be used with markers!");
    }

    bool addFeature(const Feature& _feat, const DrawRule& _rule) override;

    std::unique_ptr<StyledMesh> build() override;

    static constexpr int gridSize = 4;
    // contour labels start at z12 (filter in hillshade.yaml); seeds first present at this zoom or lower have age 0
    static constexpr int minGridZoom = 12;

private:
    TileID m_tileId = {-1, -1, -1};
    std::shared_ptr<Texture> m_texture;
};


void ContourTextStyleBuilder::setup(const Tile& _tile) {

    // nothing to do if no elevation data
    if (_tile.rasters().empty() || _tile.rasters().front().texture->width() <= 1) { return; }

    m_tileId = _tile.getID();
    m_texture = _tile.rasters().front().texture;
    TextStyleBuilder::setup(_tile);
}

// Seeds form a global lattice nested across zooms: seeds at grid level N (2^N seeds across the world) are at
//  (k + c*2^N)/2^N with c = 1/3, so seeds of level N are a subset of those of level N+1 and lie 1/3 or 2/3 of a
//  cell from tile edges (never on an edge). Returns age of seed (col, row) of tile: grid level at which it first
//  appears, relative to minGridZoom (4 seeds per tile at zoom z -> level z+2); labels from older seeds get higher
//  priority so they stay when zooming in, and keep the contour interval of the zoom where they first appear.
static int seedAge(const TileID& tileId, int gridLevel, int col, int row) {
    int ngrid = 1 << (gridLevel - tileId.z);
    int64_t r = gridLevel % 2 ? 2 : 1;  // 2^N mod 3
    // seed is at P/(3*2^N) with P = 3*g + r (g = global index from west/north); it is in level n iff 2^(N-n)
    //  divides P, so lowest level is N - (trailing zero bits of P)
    auto ctz = [](int64_t v) { int n = 0; while (!(v & 1) && n < 62) { v >>= 1; ++n; } return n; };
    int64_t px = 3*(int64_t(tileId.x)*ngrid + row) + r;
    int64_t py = 3*(int64_t(tileId.y)*ngrid + col) + r;  // tile local y is up from south; col counts from north
    int level = gridLevel - std::min(ctz(px), ctz(py));
    return std::max(0, level - (ContourTextStyleBuilder::minGridZoom + 2));
}

static float contourElevStep(bool metricUnits, int zoom) {
    // this obviously needs to match values in contour line shader ... we could consider defining steps w/ a
    //  YAML array which can become a shader uniform and also can be read from Scene in Style::build()
    return metricUnits ? (zoom >= 14 ? 100 : zoom >= 12 ? 200 : 500)
                       : (zoom >= 14 ? 500 : zoom >= 12 ? 1000 : 2000)/3.28084f;
}

// contour level nearest to elevation at pos, or NAN (no data or sea level)
static float contourLevel(Texture& tex, glm::vec2 pos, float elevStep, float bathyScale) {
    float elev = ElevationManager::elevationLerp(tex, pos);
    // larger interval below sea level (bathymetry); 0 is a multiple of both so lines are consistent
    float levelStep = elev < 0 ? elevStep*bathyScale : elevStep;
    float level = std::round(elev/levelStep)*levelStep;
    return level == 0 ? NAN : level;
}

// Move pos onto contour line at level, then follow it in direction dir (+1/-1) until line has numLinePts points
//  (first point is pos on contour) or contour leaves tile; returns false if pos could not be moved onto contour
static bool getContourLine(Texture& tex, TileID& tileId, glm::vec2 pos, float level, float dir,
                           size_t numLinePts, Line& line) {

    const float tileSize = 256.0f * std::exp2(tileId.s - tileId.z);
    const float maxPosErr = 0.25f/tileSize;
    const float stepSize = 2/tileSize;

    glm::vec2 tangent;
    while (1) {
        float step, prevElev = 0, lowerElev = NAN, upperElev = NAN;
        glm::vec2 grad, prevPos, lowerPos, upperPos;
        int niter = 0;
        do {
            float elev = ElevationManager::elevationLerp(tex, pos, &grad);

            if (elev < level && !(elev < lowerElev)) {  // use false compare to handle NAN
                lowerElev = elev;
                lowerPos = pos;
            } else if (elev > level && !(elev > upperElev)) {
                upperElev = elev;
                upperPos = pos;
            }

            // handle zero gradient case ... I think this could be fairly common so don't just abort
            if (grad.x == 0 && grad.y == 0) {
                if (niter == 0 || prevElev == elev || pos == prevPos) { return !line.empty(); }
                float dr = glm::length(pos - prevPos);
                grad = (pos - prevPos)*(elev - prevElev)/(dr*dr);
            }
            prevElev = elev;
            prevPos = pos;

            float gradlen = glm::length(grad);
            step = std::abs(level - elev)/gradlen;
            if (level < elev) { gradlen = -gradlen; }

            if (std::isnan(lowerElev) || std::isnan(upperElev)) {
                float toedge = std::min({pos.x, pos.y, 1 - pos.x, 1 - pos.y});  // distance to nearest edge
                pos += std::min(step, std::max(0.025f, toedge))*(grad/gradlen);  // limit step size
            } else {
                pos = (upperPos*(level - lowerElev) + lowerPos*(upperElev - level))/(upperElev - lowerElev);
            }

            // abort if outside tile or too many iterations; exit on false compare to handle NAN in pos
            if(++niter > 12 || !(pos.x >= 0 && pos.y >= 0 && pos.x <= 1 && pos.y <= 1)) { return !line.empty(); }

        } while (step > maxPosErr);

        // no progress along contour (e.g. tight turn)
        if (!line.empty() && glm::dot(pos - line.back(), tangent) <= 0) { return true; }
        line.push_back(pos);
        if(line.size() >= numLinePts) { return true; }
        tangent = dir*glm::normalize(glm::vec2(grad.y, -grad.x));
        //if(glm::dot(tangent, prevTangent ... check for excess angle
        pos = pos + tangent*stepSize;
        if (!(pos.x >= 0 && pos.y >= 0 && pos.x <= 1 && pos.y <= 1)) { return true; }  // stop at tile edge
    }
}

// Line along contour through pos (on contour), from line[0] = pos traced in both directions: fwd and bwd have
//  nside points each incl. pos if possible (or more on one side if the other is cut short by tile edge); returns
//  index of pos in line
static size_t joinContourLines(Texture& tex, TileID& tileId, glm::vec2 pos, float level, size_t nside, Line& line) {
    Line fwd, bwd;
    getContourLine(tex, tileId, pos, level, 1, nside, fwd);
    getContourLine(tex, tileId, pos, level, -1, 2*nside - fwd.size(), bwd);
    if (bwd.size() < nside && fwd.size() == nside) {
        fwd.clear();
        getContourLine(tex, tileId, pos, level, 1, 2*nside - bwd.size(), fwd);
    }
    line.assign(bwd.rbegin(), bwd.rend());
    if (!fwd.empty()) { line.insert(line.end(), fwd.begin() + 1, fwd.end()); }
    // smooth kinks from bilinear interpolation of elevation (contour direction jumps at texel edges); moves
    //  points by much less than a pixel
    for (int pass = 0; pass < 2; ++pass) {
        Line sm = line;
        for (size_t ii = 1; ii + 1 < line.size(); ++ii) {
            sm[ii] = 0.25f*line[ii-1] + 0.5f*line[ii] + 0.25f*line[ii+1];
        }
        line.swap(sm);
    }
    return bwd.empty() ? 0 : bwd.size() - 1;
}

// does label (halfLen on each side of line[center]) fit on line w/o sharp turns? arc: arc length at each point
static bool labelFits(const Line& line, const std::vector<float>& arc, int center, float halfLen, float& sumAngle) {
    // no pair of segments under label may differ by more than ~60 deg (CurvedLabel checks pairs within a 20px
    //  window when placing; same criterion as addCurvedTextLabels)
    const float sqDirLimit = 1.7f*1.7f;
    float a0 = arc[center] - halfLen, a1 = arc[center] + halfLen;
    if (a0 < 0 || a1 > arc.back()) { return false; }
    int s0 = int(std::upper_bound(arc.begin(), arc.end(), a0) - arc.begin()) - 1;
    int s1 = int(std::lower_bound(arc.begin(), arc.end(), a1) - arc.begin());  // segments s0 .. s1-1
    std::vector<glm::vec2> dirs;
    for (int ii = s0; ii < s1; ++ii) { dirs.push_back(glm::normalize(line[ii+1] - line[ii])); }
    sumAngle = 0;
    for (size_t ii = 0; ii < dirs.size(); ++ii) {
        for (size_t jj = 0; jj < ii; ++jj) {
            if (glm::dot(dirs[ii] + dirs[jj], dirs[ii] + dirs[jj]) < sqDirLimit) { return false; }
        }
        if (ii > 0) { sumAngle += std::abs(dirs[ii-1].x*dirs[ii].y - dirs[ii-1].y*dirs[ii].x); }
    }
    return true;
}

bool ContourTextStyleBuilder::addFeature(const Feature& _feat, const DrawRule& _rule) {

    if (!m_texture || !checkRule(_rule)) { return false; }

    auto& style = static_cast<const ContourTextStyle&>(m_style);
    bool metricUnits = style.m_metricUnits;
    // text_source: units to append units to label; '_' since applyRule() will fail if params.text is empty
    Properties props = {{{"name", "_"}, {"units", metricUnits ? "_m": "_ft"}}};  //
    TextStyle::Parameters params = applyRule(_rule, props, false);  //_feat.props
    if (!params.font) { return false; }
    auto repeatGroupHash = params.labelOptions.repeatGroup;
    // 'angle: auto' -> labelOptions.angle = NAN to force text to always be oriented uphill
    _rule.get(StyleParamKey::angle, params.labelOptions.angle);
    params.wordWrap = false;
    std::string suffix = params.text.substr(1);

    // seeds that exist at lower zoom get (numerically) higher priority, so labels already shown before zooming
    //  in keep winning collisions and repeat distance checks; only if priority is set (integer groups)
    float basePriority = params.labelOptions.priority;
    bool agePriority = basePriority < 1e30f;
    const float px = m_style.pixelScale()/m_tileSize;  // CSS pixel in tile units

    // Keep start position of new quads
    size_t quadsStart = m_quads.size(), numLabels = m_labels.size();

    // align grid points between zoom levels (see seedAge()) and center labels where seed lands on contour, which
    //  is mostly independent of zoom (unlike, e.g., a point a fixed number of pixels along the contour)
    int gridmult = std::max(0, std::min(int(m_tileId.s), 15) - m_tileId.z);
    int ngrid = gridSize << gridmult;
    int gridLevel = m_tileId.z + 2 + gridmult;  // 2^gridLevel seeds across world
    float gridstart = (gridLevel % 2 ? 2 : 1)/3.0f;  // (2^gridLevel mod 3)/3
    glm::vec2 pos;
    for (int col = 0; col < ngrid; col++) {
        pos.y = 1 - (col + gridstart)/ngrid;
        for (int row = 0; row < ngrid; row++) {
            pos.x = (row + gridstart)/ngrid;

            int age = seedAge(m_tileId, gridLevel, col, row);
            // seeds keep the interval of the zoom where they first appear, so label stays on same line when
            //  interval decreases (lines at coarser interval are also lines at finer one)
            float elevStep = contourElevStep(metricUnits, std::min(int(m_tileId.s), minGridZoom + age));
            float level = contourLevel(*m_texture, pos, elevStep, style.m_bathyScale);
            if (std::isnan(level)) { continue; }

            LabelAttributes attrib;
            params.text = std::to_string(int(metricUnits ? level : std::round(level*3.28084f))) + suffix;
            // make sure different levels are in different repeat groups (which is the behavior in the normal
            //  case where applyRule() is called for every label)
            params.labelOptions.repeatGroup = repeatGroupHash;
            hash_combine(params.labelOptions.repeatGroup, params.text);
            if (agePriority) { params.labelOptions.priority = basePriority + age; }

            size_t seedQuads = m_quads.size();
            if (!prepareLabel(params, Label::Type::line, attrib)) { return false; }

            // CurvedLabel needs width + buffer along the line (Label::m_dim); 1px margin
            float halfLen = 0.5f*(attrib.width + params.labelOptions.buffer.x)/m_tileSize + px;
            Line line;
            size_t nside = size_t(std::ceil((halfLen + 8*px)/(2*px))) + 1;  // points are 2px apart
            int anchor = int(joinContourLines(*m_texture, m_tileId, pos, level, nside, line));

            // label center: nearest point to anchor at which label fits, searching outward in ~4px steps
            float sumAngle = 0;
            int center = -1;
            if (line.size() >= 3) {
                std::vector<float> arc(line.size(), 0.f);
                for (size_t ii = 1; ii < line.size(); ++ii) {
                    arc[ii] = arc[ii-1] + glm::length(line[ii] - line[ii-1]);
                }
                int npts = int(line.size());
                while (anchor > 0 && arc[anchor] + halfLen > arc.back()) { --anchor; }
                while (anchor < npts-1 && arc[anchor] - halfLen < 0) { ++anchor; }
                for (int k = 0; center < 0 && 2*k < npts; ++k) {
                    if (anchor - 2*k >= 0 && labelFits(line, arc, anchor - 2*k, halfLen, sumAngle)) {
                        center = anchor - 2*k;
                    } else if (k > 0 && anchor + 2*k < npts &&
                               labelFits(line, arc, anchor + 2*k, halfLen, sumAngle)) {
                        center = anchor + 2*k;
                    }
                }
            }
            if (center < 0) { m_quads.resize(seedQuads); continue; }  // drop glyphs of unplaced label

            std::vector<glm::vec3> l;
            l.reserve(line.size());
            for (auto& p : line) { l.emplace_back(p.x, p.y, 0.f); }
            addCurvedLabel(std::move(l), size_t(center), 1.f + sumAngle, params, attrib, _rule);
            // label is exactly at contour level; terrain elevation lookup is clamped at sea level (seafloor
            //  is shown in 3D w/ bathymetry, but other labels should stay at sea level)
            static_cast<CurvedLabel*>(m_labels.back().get())->m_fixedElevation = level;
        }
    }

    if (numLabels == m_labels.size()) { m_quads.resize(quadsStart); }

    return true;
}

std::unique_ptr<StyledMesh> ContourTextStyleBuilder::build() {
    m_texture.reset();
    return TextStyleBuilder::build();
}

void ContourTextStyle::build(const Scene& _scene) {
    m_metricUnits = _scene.options().metricUnits;
    // must match contour line shader (BATHY_CONTOUR_SCALE in hillshade.yaml)
    m_bathyScale = _scene.config()["global"]["bathy_contour_scale"].as<float>(1.0f);
    Style::build(_scene);
}

std::unique_ptr<StyleBuilder> ContourTextStyle::createBuilder() const {
    return std::make_unique<ContourTextStyleBuilder>(*this);
}

#ifdef TANGRAM_CONTOUR_DEBUG

class ContourDebugStyleBuilder : public StyleBuilder {

public:
    ContourDebugStyleBuilder(const ContourDebugStyle& _style) : m_style(_style) {}
    const Style& style() const override { return m_style; }

    MeshData<DebugStyle::Vertex> m_meshData;
    const ContourDebugStyle& m_style;
    double m_tileScale;

    void setup(const Tile& _tile) override;
    void setup(const Marker& _marker, int zoom) override {}
    bool addFeature(const Feature& _feat, const DrawRule& _rule) override;
    std::unique_ptr<StyledMesh> build() override;

private:
    TileID m_tileId = {-1, -1, -1};
    std::shared_ptr<Texture> m_texture;
};


void ContourDebugStyleBuilder::setup(const Tile& _tile) {

    if (_tile.rasters().empty() || _tile.rasters().front().texture->width() <= 1) { return; }

    m_tileId = _tile.getID();
    m_texture = _tile.rasters().front().texture;
    m_tileScale = _tile.getScale();
}

bool ContourDebugStyleBuilder::addFeature(const Feature& _feat, const DrawRule& _rule) {

    if (!m_texture) { return false; }

    //int ngrid = ContourTextStyleBuilder::gridSize + (m_tileId.s - m_tileId.z);
    int gridmult = std::max(0, std::min(int(m_tileId.s), 15) - m_tileId.z);
    int ngrid = (ContourTextStyleBuilder::gridSize << gridmult);
    int gridLevel = m_tileId.z + 2 + gridmult;
    float gridstart = (gridLevel % 2 ? 2 : 1)/3.0f;
    glm::vec2 pos;
    for (int col = 0; col < ngrid; col++) {
        pos.y = 1 - (col + gridstart)/ngrid;
        for (int row = 0; row < ngrid; row++) {
            pos.x = (row + gridstart)/ngrid;

            int age = seedAge(m_tileId, gridLevel, col, row);
            float elevStep = contourElevStep(m_style.m_metricUnits,
                    std::min(int(m_tileId.s), ContourTextStyleBuilder::minGridZoom + age));
            float level = contourLevel(*m_texture, pos, elevStep, m_style.m_bathyScale);
            if (std::isnan(level)) { continue; }
            Line line;
            joinContourLines(*m_texture, m_tileId, pos, level, 16, line);  // 32px each side
            if (line.empty()) { continue; }
            line.insert(line.begin(), pos);  // show path from seed to contour

            // older seeds (higher priority) in more red
            GLuint abgr = age == 0 ? 0xFF0000FF : age == 1 ? 0xFF0080FF : 0xFF00FF00;
            for (size_t ii = 0; ii < line.size(); ++ii) {
                auto& pt = line[ii];
                float elev = m_style.m_terrain3d ? ElevationManager::elevationLerp(*m_texture, pt)/m_tileScale : 0;
                m_meshData.vertices.push_back({glm::vec3(pt, elev), abgr});
                if (ii == 0) continue;
                m_meshData.indices.push_back(ii-1);
                m_meshData.indices.push_back(ii);
            }
            m_meshData.offsets.emplace_back(2*line.size()-2, line.size());
        }
    }
    return true;
}

std::unique_ptr<StyledMesh> ContourDebugStyleBuilder::build() {
    m_texture.reset();
    if (m_meshData.vertices.empty()) { return nullptr; }
    auto mesh = std::make_unique<Mesh<DebugStyle::Vertex>>(
            m_style.vertexLayout(), m_style.drawMode());
    mesh->compile(m_meshData);
    m_meshData.clear();
    return std::move(mesh);
}

void ContourDebugStyle::build(const Scene& _scene) {
    m_metricUnits = _scene.options().metricUnits;
    m_bathyScale = _scene.config()["global"]["bathy_contour_scale"].as<float>(1.0f);
    m_terrain3d = bool(_scene.elevationManager());
    Style::build(_scene);
}

std::unique_ptr<StyleBuilder> ContourDebugStyle::createBuilder() const {
    return std::make_unique<ContourDebugStyleBuilder>(*this);
}

#endif

}
