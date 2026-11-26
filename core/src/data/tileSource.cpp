#include "data/tileSource.h"

#include "data/formats/geoJson.h"
#include "data/formats/mvt.h"
#include "data/formats/topoJson.h"
#include "data/tileData.h"
#include "data/rasterSource.h"
#include "platform.h"
#include "tile/tileID.h"
#include "tile/tile.h"
#include "tile/tileTask.h"
#include "log.h"
#include "util/geom.h"

#include <atomic>
#include <functional>

namespace Tangram {

TileSource::TileSource(const std::string& _name, std::unique_ptr<DataSource> _sources,
                       ZoomOptions _zoomOptions) :
    m_name(_name),
    m_zoomOptions(_zoomOptions),
    m_sources(std::move(_sources)) {

    static std::atomic<int32_t> s_serial;

    m_id = s_serial++;
}

TileSource::~TileSource() {
    clearData();
}

int32_t TileSource::zoomBiasFromTileSize(int32_t tileSize) {
    const auto BaseTileSize = 256;

    // zero tileSize (log(0) is undefined)
    if (!tileSize) { return 0; }

    if (isPowerOfTwo(tileSize)) {
        return std::log(static_cast<float>(tileSize)/static_cast<float>(BaseTileSize)) / std::log(2);
    }

    LOGW("Illegal tile_size defined. Must be power of 2. Default tileSize of 256px set");
    return 0;
}

const char* TileSource::mimeType() const {
    switch (m_format) {
    case Format::GeoJson: return "application/geo+json";
    case Format::TopoJson: return "application/topo+json";
    case Format::Mvt: return "application/vnd.mapbox-vector-tile";
    }
    assert(false);
    return "";
}

std::shared_ptr<TileTask> TileSource::createTask(TileID _tileId) {
    std::vector<std::shared_ptr<DataTask>> data = { getDataTask(_tileId) };
    for (auto& source : m_rasterSources) {
        data.push_back(source->getDataTask(source->subTaskTileID(*this, _tileId)));
    }
    return std::make_shared<TileTask>(std::move(data));
}

std::shared_ptr<DataTask> TileSource::getDataTask(TileID _tileId) {
    auto& entry = m_dataTasks[_tileId];
    auto task = entry.lock();
    if (!task || task->isCanceled()) {
        task = std::make_shared<DataTask>(_tileId, this);
        entry = task;
    }
    return task;
}

void TileSource::setScenePrana(std::weak_ptr<ScenePrana> _prana) {
    for (auto* source = m_sources.get(); source; source = source->next.get()) { source->scenePrana = _prana; }
}

void TileSource::releaseDataTask(const DataTask& _task) {
    // entry may have been replaced (canceled task) or cleared (clearData())
    auto it = m_dataTasks.find(_task.tileId());
    if (it == m_dataTasks.end()) { return; }
    auto task = it->second.lock();
    if (!task || task.get() == &_task) { m_dataTasks.erase(it); }
}

void TileSource::clearData() {

    if (m_sources) { m_sources->clear(); }
    m_dataTasks.clear();

    m_generation++;
}

void TileSource::loadTileData(std::shared_ptr<DataTask> _task, DataTaskCb _cb) {

    assert(_task->tileId().z <= m_zoomOptions.maxZoom);
    if (m_sources && _task->needsLoading()) {
        _task->startedLoading();
        if (!m_sources->loadTileData(_task, _cb)) {
            // no source could start loading: report failure (task has no data) so callers waiting on the
            //  callback are not left hanging; TileManager handles this like a failed network request
            _cb.func(_task);
        }
    }
}

std::shared_ptr<TileData> TileSource::parse(const DataTask& _task) const {
    switch (m_format) {
    case Format::TopoJson: return TopoJson::parseTile(_task, m_id);
    case Format::GeoJson: return GeoJson::parseTile(_task, m_id);
    case Format::Mvt: return Mvt::parseTile(_task, m_id);
    }
    assert(false);
    return nullptr;
}

void TileSource::cancelLoadingTile(DataTask& _task) {
    if (m_sources) { m_sources->cancelLoadingTile(_task); }
}

void TileSource::addRasterSource(std::shared_ptr<TileSource> _rasterSource) {
    if (!_rasterSource) {
        LOGE("No raster source");
        return;
    }
    auto rasterSource = dynamic_cast<RasterSource*>(_rasterSource.get());
    if (!rasterSource) {
        LOGE("Not a raster source: %s", _rasterSource->name().c_str());
        return;
    }
    // We limit the parent source by any attached raster source's min/max.
    int32_t rasterMinDisplayZoom = _rasterSource->minDisplayZoom();
    int32_t rasterMaxDisplayZoom = _rasterSource->maxDisplayZoom();
    if (rasterMinDisplayZoom > m_zoomOptions.minDisplayZoom) {
        m_zoomOptions.minDisplayZoom = rasterMinDisplayZoom;
    }
    if (rasterMaxDisplayZoom < m_zoomOptions.maxDisplayZoom) {
        m_zoomOptions.maxDisplayZoom = rasterMaxDisplayZoom;
    }

    m_rasterSources.push_back(rasterSource);
}

}
