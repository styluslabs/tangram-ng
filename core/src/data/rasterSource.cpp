#include "data/rasterSource.h"
#include "data/propertyItem.h"
#include "data/tileData.h"
#include "tile/tile.h"
#include "tile/tileBuilder.h"
#include "tile/tileTask.h"
#include "util/mapProjection.h"
#include "log.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace Tangram {

RasterSource::RasterSource(const std::string& _name, std::unique_ptr<DataSource> _sources,
                           TextureOptions _options, TileSource::ZoomOptions _zoomOptions)
    : TileSource(_name, std::move(_sources), _zoomOptions),
      m_texOptions(_options) {

    m_textures = std::make_shared<Cache>();
    m_emptyTexture = std::make_shared<Texture>(m_texOptions);

    GLubyte pixel[4] = { 0, 0, 0, 0 };
    auto bpp = _options.bytesPerPixel();
    m_emptyTexture->setPixelData(1, 1, bpp, pixel, bpp);
}

void RasterSource::generateGeometry(bool _generateGeometry) {
    m_generateGeometry = _generateGeometry;

    if (m_generateGeometry) {
        Feature rasterFeature;
        rasterFeature.geometryType = GeometryType::polygons;
        rasterFeature.polygons = { { {
                    {0.0f, 0.0f},
                    {1.0f, 0.0f},
                    {1.0f, 1.0f},
                    {0.0f, 1.0f},
                    {0.0f, 0.0f}
                } } };
        rasterFeature.props = Properties();

        m_tileData = std::make_shared<TileData>();
        m_tileData->layers.emplace_back("");
        m_tileData->layers.back().features.push_back(rasterFeature);
    }
}

// Detect bilinear upsampling of a coarser grid along one axis: within each source cell, values are linear, so
//  |2nd difference| (averaged across the other axis) is just quantization noise except for spikes at the cell
//  boundaries, which are regularly spaced; returns spacing (source cell size in pixels) or 0 if not detected
static float upsampledPeriod(const float* data, int w, int h, bool alongY) {
    int n = alongY ? h : w, m = alongY ? w : h;
    if (n < 16) { return 0; }
    // only use samples below sea level, since land is (usually) high res data
    std::vector<float> p(n, 0.f);  // p[ii] for ii in [1, n-2]
    std::vector<int> cnt(n, 0);
    for (int jj = 0; jj < m; ++jj) {
        auto at = [&](int k){ return alongY ? data[k*w + jj] : data[jj*w + k]; };
        for (int ii = 1; ii < n-1; ++ii) {
            float h0 = at(ii-1), h1 = at(ii), h2 = at(ii+1);
            if (h0 >= 0 || h1 >= 0 || h2 >= 0) { continue; }
            p[ii] += std::abs(h2 - 2*h1 + h0);
            ++cnt[ii];
        }
    }
    for (int ii = 1; ii < n-1; ++ii) { p[ii] = cnt[ii] > m/8 ? p[ii]/cnt[ii] : 0; }
    std::vector<float> sorted(p.begin()+1, p.end()-1);
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size()/2, sorted.end());
    float thresh = std::max(2*sorted[sorted.size()/2], 1E-3f);
    // clusters of (at most 3) adjacent samples above threshold -> weighted centroids
    std::vector<float> cents;
    for (int ii = 1; ii < n-1;) {
        if (p[ii] <= thresh) { ++ii; continue; }
        int jj = ii;
        float sw = 0, swx = 0;
        for (; jj < n-1 && p[jj] > thresh; ++jj) { sw += p[jj] - thresh; swx += (p[jj] - thresh)*jj; }
        if (jj - ii > 3) { return 0; }  // too wide to be a kink
        cents.push_back(swx/sw);
        ii = jj;
    }
    if (cents.size() < 3) { return 0; }
    std::vector<float> d(cents.size() - 1);
    for (size_t ii = 0; ii < d.size(); ++ii) { d[ii] = cents[ii+1] - cents[ii]; }
    std::vector<float> ds(d);
    std::nth_element(ds.begin(), ds.begin() + ds.size()/2, ds.end());
    float period = ds[ds.size()/2];
    if (period < 2.5f) { return 0; }
    // spacing must be regular (allowing for missed spikes)
    float nsteps = 0;
    for (float dd : d) {
        float k = std::round(dd/period);
        if (k < 1 || std::abs(dd - k*period) > 0.2f*period) { return 0; }
        nsteps += k;
    }
    return (cents.back() - cents.front())/nsteps;
}

// box filter of (fractional) width `box` along one axis; width is reduced near edges so that edge values (shared
//  w/ adjacent tile) are unchanged to avoid seams; only applied below sea level (w/ blending near 0)
static void boxFilter(float* data, int w, int h, bool alongY, float box) {
    int n = alongY ? h : w, m = alongY ? w : h;
    int r = int(std::ceil(box/2)) + 1;
    std::vector<double> e(n + 2*r), c(n + 2*r + 1);
    for (int jj = 0; jj < m; ++jj) {
        auto at = [&](int k) -> float& { return alongY ? data[k*w + jj] : data[jj*w + k]; };
        for (int ii = 0; ii < n; ++ii) { e[ii + r] = at(ii); }
        // padding (not actually used w/ reduced width near edges)
        for (int ii = 1; ii <= r; ++ii) { e[r - ii] = at(0);  e[r + n-1 + ii] = at(n-1); }
        c[0] = 0;
        for (size_t ii = 0; ii < e.size(); ++ii) { c[ii+1] = c[ii] + e[ii]; }
        // integral of piecewise constant samples (sample k covers [k-0.5, k+0.5]) from -0.5 to t
        auto F = [&](double t) {
            int k = std::min(int(std::floor(t + 0.5)), int(e.size()) - 1);
            return c[k] + (t + 0.5 - k)*e[k];
        };
        for (int ii = 0; ii < n; ++ii) {
            double b = std::min(double(box), 1.0 + 2*std::min(ii, n-1 - ii));
            double x = ii + r;
            float h0 = e[ii + r];
            float t = std::min(std::max(-h0/20.f, 0.f), 1.f);
            at(ii) = h0 + t*(float((F(x + b/2) - F(x - b/2))/b) - h0);
        }
    }
}

// Smooth DEM bilinearly upsampled from a coarser grid (e.g. GEBCO bathymetry in TopoBathy3D), which otherwise
//  shows as flat facets (one per source cell) in hillshading: box filter w/ width of source cell size along
//  each axis gives continuous gradient; no change if upsampling not detected (e.g. for high res data)
static void smoothUpsampled(float* data, int w, int h) {
    float px = upsampledPeriod(data, w, h, false);
    float py = upsampledPeriod(data, w, h, true);
    if (px > 0) { boxFilter(data, w, h, false, px); }
    if (py > 0) { boxFilter(data, w, h, true, py); }
}

std::shared_ptr<Texture> RasterSource::createTexture(TileID _tile, const std::vector<char>& _rawTileData) {
    if (_rawTileData.empty()) { return nullptr; }

    auto data = reinterpret_cast<const uint8_t*>(_rawTileData.data());
    auto length = _rawTileData.size();
    auto tex = std::make_unique<Texture>(m_texOptions, !m_keepTextureData);
    if (!tex->loadImageFromMemory(data, length)) { return nullptr; }
    if (m_smoothUpsampled && tex->getOptions().pixelFormat == PixelFormat::FLOAT) {
        smoothUpsampled(reinterpret_cast<float*>(tex->bufferData()), tex->width(), tex->height());
    }
    // remove from cache when deleted
    TileID id(_tile.x, _tile.y, _tile.z);
    return std::shared_ptr<Texture>(tex.release(), [c = std::weak_ptr<Cache>(m_textures), id](auto* t) {
        auto cache = c.lock();
        auto it = cache ? cache->find(id) : Cache::iterator();
        if (cache && it != cache->end() && it->second.expired()) { cache->erase(it); }
        delete t;
    });
}

void RasterSource::decode(DataTask& _task) {
    std::lock_guard<std::mutex> lock(_task.textureMutex);
    if (!_task.texture && _task.rawTileData) {
        _task.texture = createTexture(_task.tileId(), *_task.rawTileData);
    }
}

std::shared_ptr<TileData> RasterSource::parse(const DataTask& _task) const {
    return _task.texture ? m_tileData : nullptr;
}

TileID RasterSource::subTaskTileID(const TileSource& _src, TileID _tile) const {
    // apply apt downsampling for raster tiles depending on difference
    // in zoomBias (which also takes zoom offset into account)
    auto zoomDiff = m_zoomOptions.zoomBias - _src.zoomBias();
    if (zoomDiff > 0) { _tile = _tile.zoomBiasAdjusted(zoomDiff); }
    return _tile.withMaxSourceZoom(m_zoomOptions.maxZoom);
}

std::shared_ptr<DataTask> RasterSource::getDataTask(TileID _tileId) {
    auto task = TileSource::getDataTask(_tileId);
    // use texture from cache if available
    if (task->needsLoading() && !task->texture) {
        task->texture = getTexture(TileID(_tileId.x, _tileId.y, _tileId.z));
        if (task->texture) {
            task->startedLoading();
            task->finishedLoading();
        }
    }
    return task;
}

std::shared_ptr<Texture> RasterSource::cacheTexture(const TileID& _tileId, std::shared_ptr<Texture> _texture) {
    assert(_texture && _texture->bufferSize() > 0 && _texture.get() != m_emptyTexture.get());

    auto& textureEntry = (*m_textures)[TileID(_tileId.x, _tileId.y, _tileId.z)];
    if (auto texture = textureEntry.lock()) {
        // The same texture has been loaded in the meantime: Reuse it
        return texture;
    }
    textureEntry = _texture;
    return _texture;
}

std::shared_ptr<Texture> RasterSource::getTexture(TileID _tile) {
    auto texIt = m_textures->find(_tile);
    return texIt != m_textures->end() ? texIt->second.lock() : nullptr;
}

size_t RasterSource::cacheMemoryUsage(size_t* _count) const {
    size_t ntex = 0, bytes = 0;
    for (auto& kv : *m_textures) {
        auto tex = kv.second.lock();
        if (!tex) { continue; }
        ++ntex;
        bytes += tex->bufferSize();  // GL memory
        if (tex->bufferData()) { bytes += tex->bufferSize(); }  // heap memory
    }
    if (_count) { *_count = ntex; }
    return bytes;
}

Raster RasterSource::getRaster(ProjectedMeters _meters) {
    if (m_textures->empty()) { return Raster(NOT_A_TILE, nullptr); }

    TileID tileId = MapProjection::projectedMetersTile(_meters, m_textures->begin()->first.z);
    auto minz = m_textures->rbegin()->first.z;
    do {
        auto tex = getTexture(tileId);
        if(tex) { return Raster(tileId, tex); }
        tileId = tileId.getParent();
    } while(tileId.z >= minz);

    return Raster(NOT_A_TILE, nullptr);
}

}
