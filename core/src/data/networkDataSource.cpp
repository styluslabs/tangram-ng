#include "data/networkDataSource.h"

#include "log.h"
#include "platform.h"
#include "util/mapProjection.h"
#include "util/util.h"
#include "scene/scene.h"
#include "js/JavaScript.h"

namespace Tangram {

NetworkDataSource::NetworkDataSource(DataSourceContext& _context, std::string url, UrlOptions options) :
    m_context(_context),
    m_urlTemplate(std::move(url)),
    m_options(std::move(options)) {

    if (m_urlTemplate.compare(0, 8, "function") == 0) {
        m_urlFunction = m_context.createFunction(m_urlTemplate);
    }

    m_options.httpOptions.addHeader("User-Agent", _context.getPlatform().defaultUserAgent);
}

std::string NetworkDataSource::tileCoordinatesToQuadKey(const TileID &tile) {
    std::string quadKey;
    for (int i = tile.z; i > 0; i--) {
        char digit = '0';
        int mask = 1 << (i - 1);
        if ((tile.x & mask) != 0) {
            digit++;
        }
        if ((tile.y & mask) != 0) {
            digit++;
            digit++;
        }
        quadKey.push_back(digit);
    }
    return quadKey;
}

bool NetworkDataSource::urlHasTilePattern(const std::string &url) {
    return (url.find("{x}") != std::string::npos &&
            url.find("{y}") != std::string::npos &&
            url.find("{z}") != std::string::npos) ||
           (url.find("{q}") != std::string::npos) ||
           (url.find("{bbox}") != std::string::npos) ||
           (url.compare(0, 8, "function") == 0);
}

std::string NetworkDataSource::buildUrlForTile(const TileID& tile, const std::string& urlTemplate,
                                               const UrlOptions& options, int subdomainIndex) {

    std::string url = urlTemplate;

    size_t xPos = url.find("{x}");
    if (xPos != std::string::npos) {
        url.replace(xPos, 3, std::to_string(tile.x));
    }
    size_t yPos = url.find("{y}");
    if (yPos != std::string::npos) {
        int y = tile.y;
        int z = tile.z;
        if (options.isTms) {
            // Convert XYZ to TMS
            y = (1 << z) - 1 - tile.y;
        }
        url.replace(yPos, 3, std::to_string(y));
    }
    size_t zPos = url.find("{z}");
    if (zPos != std::string::npos) {
        url.replace(zPos, 3, std::to_string(tile.z));
    }
    if (subdomainIndex < options.subdomains.size()) {
        size_t sPos = url.find("{s}");
        if (sPos != std::string::npos) {
            url.replace(sPos, 3, options.subdomains[subdomainIndex]);
        }
    }
    size_t qPos = url.find("{q}");
    if (qPos != std::string::npos) {
        auto quadkey = tileCoordinatesToQuadKey(tile);
        url.replace(qPos, 3, quadkey);
    }
    // {bbox} is replaced with min_lng,min_lat,max_lng,max_lat for fetching from ArcGIS WMS server with CRS=CRS:84
    size_t bbPos = url.find("{bbox}");
    if (bbPos != std::string::npos) {
        auto bbox = MapProjection::tileBounds(tile);
        LngLat llmin = MapProjection::projectedMetersToLngLat(bbox.min);
        LngLat llmax = MapProjection::projectedMetersToLngLat(bbox.max);
        std::string bboxstr = fstring("%.8f,%.8f,%.8f,%.8f",
                 llmin.longitude, llmin.latitude, llmax.longitude, llmax.latitude);
        url.replace(bbPos, 6, bboxstr);
    }

    return url;
}

bool NetworkDataSource::loadTileData(std::shared_ptr<DataTask> task, DataTaskCb callback) {

    if (task->rawSource != this->level) {
        LOGE("NetworkDataSource must be last!");
        return false;
    }

    auto tileId = task->tileId();

    std::string urlstr;
    if (m_urlFunction >= 0) {
        auto lockedCtx = m_context.getJSContext();
        JSScope jsScope(*lockedCtx.ctx);
        auto jsX = jsScope.newNumber(tileId.x);
        auto jsY = jsScope.newNumber(tileId.y);
        auto jsZ = jsScope.newNumber(tileId.z);
        auto jsUrl = jsScope.getFunctionResult(m_urlFunction, {jsX, jsY, jsZ});
        // empty value (null context) if function failed - toString() would crash
        if (!jsUrl) {
            LOGE("URL function failed for %s tile %s", task->source() ? task->source()->name().c_str() : "?",
                 tileId.toString().c_str());
            return false;
        }
        urlstr = jsUrl.toString();
    }

    Url url(buildUrlForTile(tileId, urlstr.empty() ? m_urlTemplate : urlstr, m_options, m_urlSubdomainIndex));

    if (!m_options.subdomains.empty()) {
        m_urlSubdomainIndex = (m_urlSubdomainIndex + 1) % m_options.subdomains.size();
    }

    LOGTO(">>> Url request for %s %s",
          task->source() ? task->source()->name().c_str() : "?", task->tileId().toString().c_str());
    UrlCallback onRequestFinish = [task, callback, url, wprana = scenePrana](UrlResponse&& response) mutable {
        auto prana = wprana.lock();  // lock Scene when running callback on thread
        if (!prana) {
            LOGW("URL callback for deleted Scene '%s'", url.string().c_str());
            return;
        }
        LOGTO("<<< Url request for %s %s%s", task->source() ? task->source()->name().c_str() : "?",
              task->tileId().toString().c_str(), task->isCanceled() ? " (canceled)" : "");

        if (task->isCanceled()) { return; }

        auto& dlTask = (*task);
        dlTask.urlRequestHandle = 0;

        if (!response.error.empty()) {
            LOGW("Error '%s' for URL %s", response.error.c_str(), url.string().c_str());
        } else if (!response.content.empty()) {
            dlTask.rawTileData = std::make_shared<std::vector<char>>(std::move(response.content));
        }
        callback.func(std::move(task));
    };

    auto& dlTask = (*task);
    // newest tiles first (if Platform queues requests): tiles requested earlier are more likely to be no longer
    //  needed (e.g. panning); tiles not loaded by TileManager (e.g. offline map download) last
    HttpOptions httpOptions = m_options.httpOptions;
    httpOptions.priority = int64_t(task->loadBatch);
    dlTask.urlRequestHandle = m_context.getPlatform().startUrlRequest(url, httpOptions, std::move(onRequestFinish));
    return true;
}

void NetworkDataSource::cancelLoadingTile(DataTask& task) {
    auto& dlTask = (task);
    if (dlTask.urlRequestHandle) {
        // we expect callback to clear urlRequestHandle
        m_context.getPlatform().cancelUrlRequest(dlTask.urlRequestHandle);
    }
}

}
