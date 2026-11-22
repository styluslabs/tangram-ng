#pragma once

#include "tile/tileID.h"
#include "platform.h" // UrlRequestHandle

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace Tangram {

class TileManager;
class TileBuilder;
class TileSource;
class Tile;
class MapProjection;
class ScenePrana;
struct TileData;


class Texture;

/* Data for one tile of one source, loaded by the source's DataSources; shared by TileTasks needing it, e.g.,
 *  raster used by tiles of several sources (TileSource::getDataTask() deduplicates) */
class DataTask {

public:

    DataTask(const TileID& _tileId, TileSource* _source) : m_tileId(_tileId), m_source(_source) {}

    // No copies
    DataTask(const DataTask& _other) = delete;
    DataTask& operator=(const DataTask& _other) = delete;

    bool hasData() const;

    TileSource* source() { return m_source; }
    TileID tileId() const { return m_tileId; }
    std::shared_ptr<ScenePrana> prana() { return m_scenePrana.lock(); }
    void setScenePrana(std::weak_ptr<ScenePrana> _prana) { m_scenePrana = _prana; }

    void cancel() { m_canceled = true; }
    bool isCanceled() const { return m_canceled; }

    bool needsLoading() const { return m_needsLoading; }
    // Set whether DataSource should (re)try loading data
    void setNeedsLoading(bool _needsLoading) { m_needsLoading = _needsLoading; }
    void startedLoading() { m_needsLoading = false; }

    // loading finished (w/ or w/o data) or canceled
    bool isDone() const { return m_done || m_canceled; }
    void setDone() { m_done = true; }

    // Raw tile data that will be processed by TileSource.
    std::shared_ptr<std::vector<char>> rawTileData;
    // raster: decoded texture (on worker thread; RasterSource::decode())
    std::shared_ptr<Texture> texture;
    std::mutex textureMutex;

    UrlRequestHandle urlRequestHandle = 0;
    int rawSource = 0;
    int offlineId = 0;
    int users = 0;  // number of TileTasks using this (main thread only)

protected:

    const TileID m_tileId;

    TileSource* m_source;

    // locking this prevents Scene destruction (so m_source is valid)
    std::weak_ptr<ScenePrana> m_scenePrana;

    std::atomic<bool> m_canceled{false};
    std::atomic<bool> m_needsLoading{true};
    std::atomic<bool> m_done{false};
};

/* Builds a Tile from the DataTasks it needs: data of tile's source and of the source's rasters */
class TileTask {

public:

    // _data: data of _source, then of each of its raster sources
    TileTask(const TileID& _tileId, TileSource* _source, std::vector<std::shared_ptr<DataTask>>&& _data);

    // No copies
    TileTask(const TileTask& _other) = delete;
    TileTask& operator=(const TileTask& _other) = delete;

    bool isReady() const { return m_ready; }

    Tile* tile() { return m_tile.get(); }

    std::unique_ptr<Tile> getTile();
    void setTile(std::unique_ptr<Tile>&& _tile);

    TileSource* source() { return m_source; }
    int64_t sourceId() { return m_sourceId; }
    int64_t sourceGeneration() const { return m_sourceGeneration; }

    TileID tileId() const { return m_tileId; }

    auto& data() { return m_data; }
    // all data loaded or failed, so tile can be built
    bool isDataDone() const;

    void cancel() { m_canceled = true; }
    // also canceled if data of tile's own source failed
    bool isCanceled() const { return m_canceled || m_data[0]->isCanceled(); }

    // dispatched for loading and building by TileManager
    bool isQueued() const { return m_queued; }
    void setQueued() { m_queued = true; }

    // release data, canceling data no longer needed by any TileTask (main thread; called once)
    void release();

    double getPriority() const {
        return m_priority.load();
    }

    void setPriority(double _priority) {
        m_priority.store(_priority);
    }

    void setProxyState(bool isProxy) { m_proxyState = isProxy; }
    bool isProxy() const { return m_proxyState; }

    // running on worker thread
    void process(TileBuilder& _tileBuilder);

    // running on main thread when the tile is added to TileSet
    void complete();

protected:

    const TileID m_tileId;

    TileSource* m_source;

    std::vector<std::shared_ptr<DataTask>> m_data;

    const int64_t m_sourceId;
    const int64_t m_sourceGeneration;

    // Tile result, set when tile is successfully created
    std::unique_ptr<Tile> m_tile;

    bool m_queued = false;
    std::atomic<bool> m_ready{false};
    std::atomic<bool> m_canceled{false};

    std::atomic<float> m_priority{0};
    std::atomic<bool> m_proxyState{false};
};

struct TileTaskQueue {
    // task is processed once its data is done (isDataDone())
    virtual void enqueue(std::shared_ptr<TileTask> task) = 0;
    // data of a queued task may be done
    virtual void notify() {}
};

struct DataTaskCb {
    std::function<void(std::shared_ptr<DataTask>)> func;
};

}
