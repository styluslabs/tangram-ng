#pragma once

#include "tile/tileID.h"
#include "platform.h" // UrlRequestHandle

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Tangram {

class TileManager;
class TileBuilder;
class TileSource;
class Tile;
class MapProjection;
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
    // "<source name> <tile id>" for log messages
    std::string logId() const;

    // canceled: no longer needed or loading failed; TileSource::getDataTask() creates a new DataTask
    void cancel() { m_state = State::canceled; }
    bool isCanceled() const { return m_state == State::canceled; }

    // DataSource has not started loading (e.g. ClientDataSource w/ pending data)
    bool needsLoading() const { return m_state == State::needsLoading; }
    void startedLoading();
    // loading finished: done if data was loaded, otherwise canceled (unless already canceled)
    void finishedLoading();

    // loading finished (w/ or w/o data) or canceled
    bool isDone() const { State s = m_state; return s == State::done || s == State::canceled; }

    // Raw tile data that will be processed by TileSource.
    std::shared_ptr<std::vector<char>> rawTileData;
    // raster: decoded texture (on worker thread; RasterSource::decode())
    std::shared_ptr<Texture> texture;
    std::mutex textureMutex;

    UrlRequestHandle urlRequestHandle = 0;
    int rawSource = 0;
    int offlineId = 0;
    int users = 0;  // number of TileTasks using this (main thread only)
    // TileManager::loadTiles() call that started loading (0 if not loaded by TileManager, e.g. offline download):
    //  network request priority (HttpOptions::priority), so newest are sent first
    uint64_t loadBatch = 0;

protected:

    const TileID m_tileId;

    // valid while DataSource holds Scene lock (TileSource::setScenePrana())
    TileSource* m_source;

    enum class State { needsLoading, loading, done, canceled };
    std::atomic<State> m_state{State::needsLoading};
};

/* Builds a Tile from the DataTasks it needs: data of tile's source and of the source's rasters */
class TileTask {

public:

    // _data: data of tile's source, then of each of its raster sources
    explicit TileTask(std::vector<std::shared_ptr<DataTask>>&& _data);

    // No copies
    TileTask(const TileTask& _other) = delete;
    TileTask& operator=(const TileTask& _other) = delete;

    bool isReady() const { return m_state == State::ready; }

    Tile* tile() { return m_tile.get(); }

    std::unique_ptr<Tile> getTile();
    void setTile(std::unique_ptr<Tile>&& _tile);

    TileSource* source() { return m_data[0]->source(); }
    int64_t sourceId();
    int64_t sourceGeneration() const { return m_sourceGeneration; }

    TileID tileId() const { return m_data[0]->tileId(); }
    std::string logId() const { return m_data[0]->logId(); }

    auto& data() { return m_data; }
    // all data loaded or failed, so tile can be built
    bool isDataDone() const;

    void cancel() { m_state = State::canceled; }
    // also canceled if data of tile's own source failed
    bool isCanceled() const { return m_state == State::canceled || m_data[0]->isCanceled(); }

    // dispatched for loading and building by TileManager (also true once ready or canceled)
    bool isQueued() const { return m_state != State::created; }
    void setQueued();

    // release data; data no longer used by any TileTask is canceled and unregistered (main thread; once)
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

    void setReady();

    // m_data[0]: data of tile's source (which also gives tileId() and source())
    std::vector<std::shared_ptr<DataTask>> m_data;

    const int64_t m_sourceGeneration;

    // Tile result, set when tile is successfully created
    std::unique_ptr<Tile> m_tile;

    // created -> queued (main thread) -> ready (worker); canceled from any state (main or worker)
    enum class State { created, queued, ready, canceled };
    std::atomic<State> m_state{State::created};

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
