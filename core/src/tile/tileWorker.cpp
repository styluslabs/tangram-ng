#include "tile/tileWorker.h"

#include "data/tileSource.h"
#include "log.h"
#include "map.h"
#include "platform.h"
#include "scene/scene.h"
#include "tile/tileBuilder.h"
#include "tile/tileID.h"
#include "tile/tileTask.h"

#include <algorithm>

#define WORKER_NICENESS 10

namespace Tangram {

TileWorker::TileWorker(Platform& _platform, int _numWorker) : m_platform(_platform) {
    m_running = true;

    // last worker is raster only (none if no workers, e.g. placeholder Scene)
    for (int ii = 0; ii < _numWorker + (_numWorker > 0); ii++) {
        auto worker = std::make_unique<Worker>();
        worker->rasterOnly = ii == _numWorker;
        worker->thread = std::thread(&TileWorker::run, this, worker.get());
        m_workers.push_back(std::move(worker));
    }
}

TileWorker::~TileWorker(){
    if (m_running) {
        stop();
    }
}

void TileWorker::run(Worker* instance) {

    setCurrentThreadPriority(WORKER_NICENESS);

    std::unique_ptr<TileBuilder> builder;

    while (true) {

        std::shared_ptr<TileTask> task;
        {
            std::unique_lock<std::mutex> lock(m_mutex);

            // tasks wait in queue until their data is loaded
            auto processable = [&](const auto& t) {
                return t->isCanceled() || (t->isDataDone() && (!instance->rasterOnly || t->source()->isRaster()));
            };
            m_condition.wait(lock, [&] {
                return (m_sceneComplete && std::any_of(m_queue.begin(), m_queue.end(), processable))
                    || !m_running || instance->tileBuilder;
            });

            if (instance->tileBuilder) {
                LOGTInit();
                builder = std::move(instance->tileBuilder);
                builder->init();
                LOGT("Took init of TileBuilder");
            }
            // Check if thread should stop
            if (!m_running) {
                break;
            }

            if (!builder || !m_sceneComplete) {
                if (builder) LOGTO("Waiting for Scene to become ready");
                continue;
            }

            task = takeTask(instance->rasterOnly);
            if (!task) { continue; }
        }

        if (task->isCanceled()) { continue; }

        LOGTInit(">>> process %s %s", task->source()->name().c_str(), task->tileId().toString().c_str());
        task->process(*builder);
        LOGT("<<< process %s %s", task->source()->name().c_str(), task->tileId().toString().c_str());

        m_platform.requestRender();
    }
}

std::shared_ptr<TileTask> TileWorker::takeTask(bool _rasterOnly) {
    // Remove all canceled tasks
    auto removes = std::remove_if(m_queue.begin(), m_queue.end(), [](const auto& a) { return a->isCanceled(); });
    m_queue.erase(removes, m_queue.end());

    // Pop highest priority task w/ data loaded
    auto higherPriority = [](const auto& a, const auto& b) {
        if (a->isProxy() != b->isProxy()) {
            return !a->isProxy();
        }
        if (a->sourceId() == b->sourceId() && a->sourceGeneration() != b->sourceGeneration()) {
            return a->sourceGeneration() < b->sourceGeneration();
        }
        return a->getPriority() < b->getPriority();
    };
    auto best = m_queue.end();
    for (auto it = m_queue.begin(); it != m_queue.end(); ++it) {
        if (_rasterOnly && !(*it)->source()->isRaster()) { continue; }
        if ((*it)->isDataDone() && (best == m_queue.end() || higherPriority(*it, *best))) { best = it; }
    }
    if (best == m_queue.end()) { return nullptr; }
    auto task = std::move(*best);
    m_queue.erase(best);
    return task;
}

void TileWorker::setScene(Scene& _scene) {
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        for (auto& worker : m_workers) {
            worker->tileBuilder = std::make_unique<TileBuilder>(_scene);
        }
        m_condition.notify_all();
    }
}

void TileWorker::notify() {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_condition.notify_all();
}

void TileWorker::enqueue(std::shared_ptr<TileTask> task) {
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (!m_running) { return; }
        LOGTO("--- %d enqueue %s %s", m_queue.size()+1, task->source()->name().c_str(), task->tileId().toString().c_str());
        m_queue.push_back(std::move(task));

        m_condition.notify_all();
    }
}

void TileWorker::startJobs() {
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_sceneComplete = true;

        LOGTO("Poking TileWorker - enqueued %d", m_queue.size());
        if (!m_running || m_queue.empty()) { return; }

        m_condition.notify_all();
    }
}

void TileWorker::stop() {
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_running = false;
        m_condition.notify_all();
    }

    for (auto& worker : m_workers) {
        worker->thread.join();
    }

    m_queue.clear();
}

}
