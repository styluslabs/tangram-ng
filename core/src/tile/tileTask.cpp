#include "tile/tileTask.h"

#include "data/rasterSource.h"
#include "tile/tile.h"
#include "tile/tileBuilder.h"

namespace Tangram {

bool DataTask::hasData() const {
    return (rawTileData && !rawTileData->empty()) || texture || (m_source && m_source->isClient());
}

TileTask::TileTask(const TileID& _tileId, TileSource* _source, std::vector<std::shared_ptr<DataTask>>&& _data) :
    m_tileId(_tileId),
    m_source(_source),
    m_data(std::move(_data)),
    m_sourceId(_source->id()),
    m_sourceGeneration(_source->generation()) {

    for (auto& data : m_data) { ++data->users; }
}

std::unique_ptr<Tile> TileTask::getTile() {
    return std::move(m_tile);
}

void TileTask::setTile(std::unique_ptr<Tile>&& _tile) {
    m_tile = std::move(_tile);
    m_ready = true;
}

bool TileTask::isDataDone() const {
    for (auto& data : m_data) {
        if (!data->isDone()) { return false; }
    }
    return true;
}

void TileTask::release() {
    for (auto& data : m_data) {
        if (--data->users <= 0 && !data->isDone()) {
            data->cancel();
            data->source()->cancelLoadingTile(*data);
        }
    }
}

void TileTask::process(TileBuilder& _tileBuilder) {

    for (auto& data : m_data) {
        if (data->source()->isRaster()) { static_cast<RasterSource*>(data->source())->decode(*data); }
    }

    auto tileData = m_source->parse(*m_data[0]);
    if (!tileData) {
        cancel();
        return;
    }

    m_tile = std::make_unique<Tile>(m_tileId, m_source->id(), m_source->generation());
    // rasters: tile's own texture (raster source) and textures of its raster sources
    for (auto& data : m_data) {
        if (!data->source()->isRaster()) { continue; }
        auto texture = data->texture ? data->texture : static_cast<RasterSource*>(data->source())->emptyTexture();
        m_tile->rasters().emplace_back(data->tileId(), texture);
    }
    _tileBuilder.build(*m_tile, *tileData, *m_source);
    m_ready = true;
}

void TileTask::complete() {
    // RasterSource texture cache is not thread-safe, so add textures on main thread
    size_t ii = 0;
    for (auto& data : m_data) {
        if (!data->source()->isRaster()) { continue; }
        auto& raster = m_tile->rasters()[ii++];
        if (data->texture) {
            raster.texture = static_cast<RasterSource*>(data->source())->cacheTexture(data->tileId(), data->texture);
        }
    }
}

}
