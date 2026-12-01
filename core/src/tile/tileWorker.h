#pragma once

#include "tile/tileTask.h"
#include "util/jobQueue.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace Tangram {

class JobQueue;
class Platform;
class Scene;
class TileBuilder;

class TileWorker : public TileTaskQueue {

public:

    // _numWorker general workers plus one worker only for raster source tiles, which are cheap to build and would
    //  otherwise wait behind slow vector tile builds (e.g. cached elevation tiles); no workers if _numWorker = 0
    TileWorker(Platform& _platform, int _numWorker);

    virtual ~TileWorker();

    virtual void enqueue(std::shared_ptr<TileTask> task) override;

    virtual void notify() override;

    void stop();

    bool isRunning() const { return m_running; }

    /// Set Scene and initialize TileBuilders
    void setScene(Scene& _scene);

    /// Start jobs when scene is complete.
    void startJobs();

private:

    struct Worker {
        std::thread thread;
        std::unique_ptr<TileBuilder> tileBuilder;
        bool rasterOnly = false;  // only builds tiles of raster sources
    };

    void run(Worker* instance);

    // remove canceled tasks and pop highest priority task w/ data done (and of a raster source if _rasterOnly), if
    //  any (m_mutex locked)
    std::shared_ptr<TileTask> takeTask(bool _rasterOnly);

    bool m_running;

    /// Set true by startJobs()
    bool m_sceneComplete = false;

    std::vector<std::unique_ptr<Worker>> m_workers;

    std::condition_variable m_condition;

    std::mutex m_mutex;
    std::vector<std::shared_ptr<TileTask>> m_queue;

    Platform& m_platform;
};

}
