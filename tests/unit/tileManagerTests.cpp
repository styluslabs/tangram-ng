#include "catch.hpp"

#include "data/tileSource.h"
#include "mockPlatform.h"
#include "data/rasterSource.h"
#include "data/tileData.h"
#include "gl/texture.h"
#include "scene/scene.h"
#include "tile/tileBuilder.h"
#include "tile/tileManager.h"
#include "tile/tileWorker.h"
#include "util/mapProjection.h"
#include "util/fastmap.h"
#include "view/view.h"

#include <deque>

using namespace Tangram;

ViewState viewState { glm::vec2(0), 1, 0, 1.f, glm::vec2(0), 256.f };

struct TestTileWorker : TileTaskQueue {
    int processedCount = 0;
    bool pendingTiles = false;
    TileBuilder* builder = nullptr;  // needed to process raster tasks (texture decoding)

    std::deque<std::shared_ptr<TileTask>> tasks;

    void enqueue(std::shared_ptr<TileTask> task) override{
        tasks.push_back(std::move(task));
    }

    bool checkProcessedTiles() {
        if (pendingTiles) {
            pendingTiles = false;
            return true;
        }
        return false;
    }

    void run(std::shared_ptr<TileTask> task) {
        REQUIRE(task->isDataDone());
        if (builder) {
            // decodes raster textures
            task->process(*builder);
        } else {
            task->setTile(std::make_unique<Tile>(task->tileId(),
                                                 task->source()->id(),
                                                 task->source()->generation()));
        }
        pendingTiles = true;
        processedCount++;
    }

    // process first task w/ data loaded
    void processTask() {
        for (auto it = tasks.begin(); it != tasks.end();) {
            auto task = *it;
            if (task->isCanceled()) { it = tasks.erase(it); continue; }
            if (!task->isDataDone()) { ++it; continue; }
            tasks.erase(it);
            run(task);
            break;
        }
    }

    void processTask(int position) {
        auto task = tasks[position];
        tasks.erase(tasks.begin() + position);
        run(task);
    }

    void processAll() {
        int n = -1;
        while (n != processedCount) { n = processedCount; processTask(); }
    }

    void dropTask() {
        if (!tasks.empty()) {
            auto task = tasks.front();
            tasks.pop_front();
            task->cancel();
        }
    }
};

// tile data source that delivers data immediately
struct ImmediateData : TileSource::DataSource {
    int& count;
    ImmediateData(int& _count) : count(_count) {}

    bool loadTileData(std::shared_ptr<DataTask> _task, DataTaskCb _cb) override {
        count++;
        _task->rawTileData = std::make_shared<std::vector<char>>(1, 'x');
        _cb.func(_task);
        return true;
    }
};

struct TestTileSource : TileSource {
    int tileTaskCount = 0;

    TestTileSource() : TileSource("test", nullptr) {
        m_sources = std::make_unique<ImmediateData>(tileTaskCount);
        m_generateGeometry = true;
    }

    std::shared_ptr<TileData> parse(const DataTask& _task) const override { return std::make_shared<TileData>(); }
};

// 2x2 RGBA PNG (empty raster texture is 1x1)
static const std::vector<char> testPng = {
    '\x89','\x50','\x4e','\x47','\x0d','\x0a','\x1a','\x0a','\x00','\x00','\x00','\x0d','\x49','\x48','\x44','\x52',
    '\x00','\x00','\x00','\x02','\x00','\x00','\x00','\x02','\x08','\x06','\x00','\x00','\x00','\x72','\xb6','\x0d',
    '\x24','\x00','\x00','\x00','\x11','\x49','\x44','\x41','\x54','\x78','\x9c','\x63','\xf8','\xcf','\xc0','\xf0',
    '\x1f','\x84','\x19','\x60','\x0c','\x00','\x47','\xca','\x07','\xf9','\x67','\x59','\x6e','\xb7','\x00','\x00',
    '\x00','\x00','\x49','\x45','\x4e','\x44','\xae','\x42','\x60','\x82' };

// raster data source w/ requests completed by test
struct MockRasterData : TileSource::DataSource {
    struct Request { std::shared_ptr<DataTask> task; DataTaskCb cb; };
    std::vector<Request> pending;
    std::map<TileID, int> requests;  // number of requests per tile (x, y, z only)
    std::map<TileID, int> cancels;

    static TileID key(TileID id) { return TileID(id.x, id.y, id.z); }

    bool loadTileData(std::shared_ptr<DataTask> _task, DataTaskCb _cb) override {
        requests[key(_task->tileId())]++;
        pending.push_back({_task, _cb});
        return true;
    }

    void cancelLoadingTile(DataTask& _task) override { cancels[key(_task.tileId())]++; }

    int numRequests() const {
        int n = 0;
        for (auto& kv : requests) { n += kv.second; }
        return n;
    }

    // complete pending requests for tile w/ data (ok) or failure; returns number completed
    int finish(TileID id, bool ok) {
        int n = 0;
        for (auto it = pending.begin(); it != pending.end();) {
            if (key(it->task->tileId()) != key(id)) { ++it; continue; }
            auto req = *it;
            it = pending.erase(it);
            if (req.task->isCanceled()) { continue; }
            if (ok) {
                req.task->rawTileData = std::make_shared<std::vector<char>>(testPng);
            }
            req.cb.func(req.task);
            ++n;
        }
        return n;
    }
};

class TestTileManager : public TileManager {
public:
    TestTileManager(Platform& platform, TileTaskQueue& _tileWorker) : TileManager(platform, _tileWorker, {}) {}

    // update all tile sets w/ given visible tiles
    void updateTiles(const ViewState& _view, std::set<TileID> _visibleTiles) {
        for (auto& tileSet : m_tileSets) { tileSet.visibleTiles = _visibleTiles; }
        TileManager::updateTileSets(_view);

        // Make m_tiles an unique list of tiles for rendering sorted from
        // high to low zoom-levels.
        std::sort(m_tiles.begin(), m_tiles.end(), [](auto& a, auto& b){
                return a->getID() < b->getID(); });

        // Remove duplicates: Proxy tiles could have been added more than once
        m_tiles.erase(std::unique(m_tiles.begin(), m_tiles.end()), m_tiles.end());
    }

    const Tile* findTile(TileID _id) const {
        for (auto& tile : m_tiles) { if (tile->getID() == _id) { return tile.get(); } }
        return nullptr;
    }
};

TEST_CASE( "Use proxy Tile - Dont remove proxy if it is now visible", "[TileManager][updateTileSets]" ) {
    TestTileWorker worker;
    MockPlatform platform;
    TestTileManager tileManager(platform, worker);

    auto source = std::make_shared<TestTileSource>();
    std::vector<std::shared_ptr<TileSource>> sources = { source };
    tileManager.setTileSources(sources);

    /// Start loading tile 0/0/0
    std::set<TileID> visibleTiles_1 = {TileID{0,0,0}};
    tileManager.updateTiles(viewState, visibleTiles_1);

    REQUIRE(tileManager.getVisibleTiles().size() == 0);
    REQUIRE(source->tileTaskCount == 1);
    REQUIRE(worker.processedCount == 0);

    /// Start loading tile 0/0/1 - uses 0/0/0 as proxy
    std::set<TileID> visibleTiles_2 = {TileID{0,0,1}};

    tileManager.updateTiles(viewState, visibleTiles_2);

    REQUIRE(tileManager.getVisibleTiles().size() == 0);
    REQUIRE(source->tileTaskCount == 2);
    REQUIRE(worker.processedCount == 0);

    /// Process tile task 0/0/1
    worker.processTask(1);

    /// Go back to tile 0/0/0 - uses 0/0/1 as proxy
    tileManager.updateTiles(viewState, visibleTiles_1);

    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    REQUIRE(source->tileTaskCount == 2);
    REQUIRE(worker.processedCount == 1);
    REQUIRE(tileManager.getVisibleTiles()[0]->isProxy() == true);
    REQUIRE(tileManager.getVisibleTiles()[0]->getID() == TileID(0,0,1));

    // Process tile task 0/0/0
    worker.processTask(0);
    tileManager.updateTiles(viewState, visibleTiles_1);
    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    REQUIRE(tileManager.getVisibleTiles()[0]->isProxy() == false);
    REQUIRE(tileManager.getVisibleTiles()[0]->getID() == TileID(0,0,0));
}

TEST_CASE( "Mock TileWorker Initialization", "[TileManager][Constructor]" ) {

    TestTileWorker worker;
    MockPlatform platform;
    TileManager tileManager(platform, worker, {});
}

TEST_CASE( "Real TileWorker Initialization", "[TileManager][Constructor]" ) {
    MockPlatform platform;
    TileWorker worker(platform, 1);
    TileManager tileManager(platform, worker, {});
}

TEST_CASE( "Load visible Tile", "[TileManager][updateTileSets]" ) {
    TestTileWorker worker;
    MockPlatform platform;
    TestTileManager tileManager(platform, worker);

    auto source = std::make_shared<TestTileSource>();
    std::vector<std::shared_ptr<TileSource>> sources = { source };
    tileManager.setTileSources(sources);

    std::set<TileID> visibleTiles = {TileID{0,0,0}};
    tileManager.updateTiles(viewState, visibleTiles);
    worker.processTask();

    REQUIRE(tileManager.getVisibleTiles().size() == 0);
    REQUIRE(source->tileTaskCount == 1);
    REQUIRE(worker.processedCount == 1);

    tileManager.updateTiles(viewState, visibleTiles);

    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    REQUIRE(source->tileTaskCount == 1);
    REQUIRE(worker.processedCount == 1);

}


TEST_CASE( "Use proxy Tile", "[TileManager][updateTileSets]" ) {
    TestTileWorker worker;
    MockPlatform platform;
    TestTileManager tileManager(platform, worker);

    auto source = std::make_shared<TestTileSource>();
    std::vector<std::shared_ptr<TileSource>> sources = { source };
    tileManager.setTileSources(sources);

    std::set<TileID> visibleTiles = {TileID{0,0,0}};
    tileManager.updateTiles(viewState, visibleTiles);
    worker.processTask();

    REQUIRE(tileManager.getVisibleTiles().size() == 0);
    REQUIRE(source->tileTaskCount == 1);
    REQUIRE(worker.processedCount == 1);

    std::set<TileID> visibleTiles2 = {TileID{0,0,1}};
    tileManager.updateTiles(viewState, visibleTiles2);
    worker.processTask();

    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    REQUIRE(tileManager.getVisibleTiles()[0]->isProxy() == true);
    REQUIRE(tileManager.getVisibleTiles()[0]->getID() == TileID(0,0,0));
    REQUIRE(source->tileTaskCount == 2);
    REQUIRE(worker.processedCount == 2);

    tileManager.updateTiles(viewState, visibleTiles2);
    worker.processTask();

    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    REQUIRE(tileManager.getVisibleTiles()[0]->isProxy() == false);
    REQUIRE(tileManager.getVisibleTiles()[0]->getID() == TileID(0,0,1));
    REQUIRE(source->tileTaskCount == 2);
    REQUIRE(worker.processedCount == 2);

}


TEST_CASE( "Use proxy Tile - circular proxies", "[TileManager][updateTileSets]" ) {
    TestTileWorker worker;
    MockPlatform platform;
    TestTileManager tileManager(platform, worker);

    auto source = std::make_shared<TestTileSource>();
    std::vector<std::shared_ptr<TileSource>> sources = { source };
    tileManager.setTileSources(sources);

    /// Start loading tile 0/0/0
    std::set<TileID> visibleTiles_1 = {TileID{0,0,0}};
    tileManager.updateTiles(viewState, visibleTiles_1);

    REQUIRE(tileManager.getVisibleTiles().size() == 0);
    REQUIRE(source->tileTaskCount == 1);
    REQUIRE(worker.processedCount == 0);

    /// Start loading tile 0/0/1 - add 0/0/0 as proxy
    std::set<TileID> visibleTiles_2 = {TileID{0,0,1}};
    tileManager.updateTiles(viewState, visibleTiles_2);

    REQUIRE(tileManager.getVisibleTiles().size() == 0);
    REQUIRE(source->tileTaskCount == 2);
    REQUIRE(worker.processedCount == 0);

    /// Go back to tile 0/0/0
    /// NB: does not add 0/0/1 as proxy, since no newTiles were loaded
    tileManager.updateTiles(viewState, visibleTiles_1);

    REQUIRE(tileManager.getVisibleTiles().size() == 0);
    REQUIRE(source->tileTaskCount == 2);
    REQUIRE(worker.processedCount == 0);

    REQUIRE(worker.tasks.size() == 2);
    // tile 0/0/0 still loading
    REQUIRE(worker.tasks[0]->isCanceled() == false);
    // tile 0/0/1 canceled ... no longer true w/ new proxy tile logic (and proxy cycle no longer possible)
    //REQUIRE(worker.tasks[1]->isCanceled() == true);

    worker.processTask();
    tileManager.updateTiles(viewState, visibleTiles_1);

    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    REQUIRE(tileManager.getVisibleTiles()[0]->isProxy() == false);
    REQUIRE(tileManager.getVisibleTiles()[0]->getID() == TileID(0,0,0));

}


// raster sources: tile set w/ raster source attached, for tests of raster loading
struct RasterTest {
    MockPlatform platform;
    Scene scene{platform};
    TileBuilder builder{scene};
    TestTileWorker worker;
    TestTileManager tileManager{platform, worker};
    std::vector<std::shared_ptr<TestTileSource>> sources;
    std::shared_ptr<RasterSource> raster;
    MockRasterData* rasterData;

    RasterTest(int numSources = 1, int rasterMaxZoom = 18) {
        worker.builder = &builder;
        auto data = std::make_unique<MockRasterData>();
        rasterData = data.get();
        raster = std::make_shared<RasterSource>("raster", std::move(data), TextureOptions(),
                                                TileSource::ZoomOptions(-1, -1, rasterMaxZoom, 0));
        std::vector<std::shared_ptr<TileSource>> all;
        for (int ii = 0; ii < numSources; ++ii) {
            sources.push_back(std::make_shared<TestTileSource>());
            sources.back()->addRasterSource(raster);
            all.push_back(sources.back());
        }
        all.push_back(raster);
        tileManager.setTileSources(all);
    }

    void update(std::set<TileID> visible) { tileManager.updateTiles(viewState, visible); }
};

static int rasterWidth(const Tile* tile) {
    REQUIRE(tile);
    REQUIRE(tile->rasters().size() == 1);
    return tile->rasters()[0].texture->width();
}

TEST_CASE( "Raster: tile is shown once its raster is loaded", "[TileManager][raster]" ) {
    RasterTest t;
    TileID id(0, 0, 1);
    t.update({id});
    REQUIRE(t.sources[0]->tileTaskCount == 1);
    REQUIRE(t.rasterData->numRequests() == 1);
    REQUIRE(t.rasterData->requests[id] == 1);

    // tile built, raster still loading
    t.worker.processAll();
    t.update({id});
    REQUIRE(t.tileManager.getVisibleTiles().empty());

    REQUIRE(t.rasterData->finish(id, true) == 1);
    t.worker.processAll();
    t.update({id});
    REQUIRE(t.tileManager.getVisibleTiles().size() == 1);
    REQUIRE(rasterWidth(t.tileManager.findTile(id)) == 2);
    REQUIRE(t.tileManager.findTile(id)->rasters()[0].tileID.z == 1);
    REQUIRE(t.rasterData->numRequests() == 1);
}

TEST_CASE( "Raster: shared by tiles of two sources is requested once", "[TileManager][raster]" ) {
    RasterTest t(2);
    TileID id(0, 0, 1);
    t.update({id});
    REQUIRE(t.sources[0]->tileTaskCount == 1);
    REQUIRE(t.sources[1]->tileTaskCount == 1);
    REQUIRE(t.rasterData->numRequests() == 1);

    REQUIRE(t.rasterData->finish(id, true) == 1);
    t.worker.processAll();
    t.update({id});
    auto& tiles = t.tileManager.getVisibleTiles();
    REQUIRE(tiles.size() == 2);
    REQUIRE(tiles[0]->rasters().size() == 1);
    REQUIRE(tiles[1]->rasters().size() == 1);
    REQUIRE(tiles[0]->rasters()[0].texture == tiles[1]->rasters()[0].texture);
    REQUIRE(tiles[0]->rasters()[0].texture->width() == 2);
}

TEST_CASE( "Raster: tiles above raster max zoom share one raster", "[TileManager][raster]" ) {
    RasterTest t(1, 1);
    std::set<TileID> children = {TileID(0,0,2), TileID(1,0,2), TileID(0,1,2), TileID(1,1,2)};
    t.update(children);
    REQUIRE(t.sources[0]->tileTaskCount == 4);
    REQUIRE(t.rasterData->numRequests() == 1);
    REQUIRE(t.rasterData->requests[TileID(0,0,1)] == 1);

    REQUIRE(t.rasterData->finish(TileID(0,0,1), true) == 1);
    t.worker.processAll();
    t.update(children);
    REQUIRE(t.tileManager.getVisibleTiles().size() == 4);
    for (auto& id : children) {
        auto* tile = t.tileManager.findTile(id);
        REQUIRE(rasterWidth(tile) == 2);
        REQUIRE(tile->rasters()[0].tileID.z == 1);
    }
}

TEST_CASE( "Raster: failed raster uses loaded parent raster, otherwise empty raster", "[TileManager][raster]" ) {
    RasterTest t;
    TileID parent(0, 0, 1), child(0, 0, 2), other(3, 3, 2);
    t.update({parent});
    REQUIRE(t.rasterData->finish(parent, true) == 1);
    t.worker.processAll();
    t.update({parent});
    REQUIRE(rasterWidth(t.tileManager.findTile(parent)) == 2);

    // child raster fails: parent raster (still held by parent tile, now proxy or cached) is used
    t.update({child});
    t.worker.processAll();
    REQUIRE(t.rasterData->finish(child, false) == 1);
    t.worker.processAll();
    t.update({child});
    REQUIRE(t.tileManager.findTile(child));
    REQUIRE(rasterWidth(t.tileManager.findTile(child)) == 2);
    REQUIRE(t.tileManager.findTile(child)->rasters()[0].tileID.z == 1);

    // no loaded ancestor raster: empty raster
    t.update({other});
    t.worker.processAll();
    REQUIRE(t.rasterData->finish(other, false) == 1);
    t.worker.processAll();
    t.update({other});
    REQUIRE(rasterWidth(t.tileManager.findTile(other)) == 1);
}

TEST_CASE( "Raster: pending raster is canceled when no tile needs it", "[TileManager][raster]" ) {
    RasterTest t(1, 1);
    TileID a(0, 0, 2), b(1, 0, 2), c(3, 3, 2), shared(0, 0, 1);
    t.update({a, b});
    REQUIRE(t.rasterData->numRequests() == 1);

    // a leaves view, b still needs shared raster
    t.update({b, c});
    REQUIRE(t.rasterData->cancels[shared] == 0);

    // b leaves view
    t.update({c});
    REQUIRE(t.rasterData->cancels[shared] == 1);
    REQUIRE(t.rasterData->finish(shared, true) == 0);  // canceled task gets no callback

    // c's raster still loads
    REQUIRE(t.rasterData->finish(TileID(1, 1, 1), true) == 1);
    t.worker.processAll();
    t.update({c});
    REQUIRE(rasterWidth(t.tileManager.findTile(c)) == 2);

    // a back in view: canceled and released raster is requested again
    t.update({a, c});
    REQUIRE(t.rasterData->requests[shared] == 2);
}

TEST_CASE( "Tile is rebuilt when source generation changes", "[TileManager][updateTileSets]" ) {
    TestTileWorker worker;
    MockPlatform platform;
    TestTileManager tileManager(platform, worker);

    auto source = std::make_shared<TestTileSource>();
    tileManager.setTileSources({ source });

    TileID id(0, 0, 1);
    tileManager.updateTiles(viewState, {id});
    worker.processTask();
    tileManager.updateTiles(viewState, {id});
    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    auto gen0 = tileManager.getVisibleTiles()[0]->sourceGeneration();

    // e.g. ClientDataSource data changed: old tile is shown until new one is built
    source->clearData();
    tileManager.updateTiles(viewState, {id});
    REQUIRE(source->tileTaskCount == 2);
    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    REQUIRE(tileManager.getVisibleTiles()[0]->sourceGeneration() == gen0);

    worker.processTask();
    tileManager.updateTiles(viewState, {id});
    REQUIRE(tileManager.getVisibleTiles().size() == 1);
    REQUIRE(tileManager.getVisibleTiles()[0]->sourceGeneration() > gen0);
    REQUIRE(source->tileTaskCount == 2);
}
