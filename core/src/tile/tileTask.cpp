#include "tile/tileTask.h"

#include "data/rasterSource.h"
#include "tile/tile.h"
#include "tile/tileBuilder.h"

namespace Tangram {

bool DataTask::hasData() const {
    return (rawTileData && !rawTileData->empty()) || texture || (m_source && m_source->isClient());
}

std::string DataTask::logId() const {
    return (m_source ? m_source->name() : "?") + " " + m_tileId.toString();
}

void DataTask::startedLoading() {
    State expected = State::needsLoading;
    m_state.compare_exchange_strong(expected, State::loading);
}

void DataTask::finishedLoading() {
    // failed data is canceled, so it is requested again by the next TileTask needing it
    State expected = State::loading;
    m_state.compare_exchange_strong(expected, hasData() ? State::done : State::canceled);
}

TileTask::TileTask(std::vector<std::shared_ptr<DataTask>>&& _data) :
    m_data(std::move(_data)),
    m_sourceGeneration(m_data[0]->source()->generation()) {

    for (auto& data : m_data) { ++data->users; }
}

int64_t TileTask::sourceId() {
    return source()->id();
}

void TileTask::setQueued() {
    State expected = State::created;
    m_state.compare_exchange_strong(expected, State::queued);
}

void TileTask::setReady() {
    // a task canceled while being processed stays canceled
    State expected = State::queued;
    m_state.compare_exchange_strong(expected, State::ready);
}

std::unique_ptr<Tile> TileTask::getTile() {
    return std::move(m_tile);
}

void TileTask::setTile(std::unique_ptr<Tile>&& _tile) {
    m_tile = std::move(_tile);
    setReady();
}

bool TileTask::isDataDone() const {
    for (auto& data : m_data) {
        if (!data->isDone()) { return false; }
    }
    return true;
}

void TileTask::release() {
    for (auto& data : m_data) {
        if (--data->users > 0) { continue; }
        if (!data->isDone()) {
            data->cancel();
            data->source()->cancelLoadingTile(*data);
        }
        data->source()->releaseDataTask(*data);
    }
}

void TileTask::process(TileBuilder& _tileBuilder) {

    for (auto& data : m_data) {
        if (data->source()->isRaster()) { static_cast<RasterSource*>(data->source())->decode(*data); }
    }

    auto* source = m_data[0]->source();
    auto tileData = source->parse(*m_data[0]);
    if (!tileData) {
        cancel();
        return;
    }

    m_tile = std::make_unique<Tile>(tileId(), source->id(), source->generation());
    // rasters: tile's own texture (raster source) and textures of its raster sources
    for (auto& data : m_data) {
        if (!data->source()->isRaster()) { continue; }
        auto texture = data->texture ? data->texture : static_cast<RasterSource*>(data->source())->emptyTexture();
        m_tile->rasters().emplace_back(data->tileId(), texture);
    }
    _tileBuilder.build(*m_tile, *tileData, *source);
    setReady();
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
