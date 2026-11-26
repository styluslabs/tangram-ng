#include "data/rasterSource.h"
#include "data/propertyItem.h"
#include "data/tileData.h"
#include "tile/tile.h"
#include "tile/tileBuilder.h"
#include "tile/tileTask.h"
#include "util/mapProjection.h"
#include "log.h"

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

std::shared_ptr<Texture> RasterSource::createTexture(TileID _tile, const std::vector<char>& _rawTileData) {
    if (_rawTileData.empty()) { return nullptr; }

    auto data = reinterpret_cast<const uint8_t*>(_rawTileData.data());
    auto length = _rawTileData.size();
    auto tex = std::make_unique<Texture>(m_texOptions, !m_keepTextureData);
    if (!tex->loadImageFromMemory(data, length)) { return nullptr; }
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
