#include "platform.h"
#include "log.h"
#include "debug/textDisplay.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <cassert>

#ifdef LOGTIME
std::chrono::time_point<std::chrono::system_clock> tangram_log_time_start, tangram_log_time_last;
std::mutex tangram_log_time_mutex;
#endif

// define this as an empty fn and override requestRender() and notifyRender() if different behavior needed
extern void TANGRAM_WakeEventLoop();

namespace Tangram {

char const* Platform::shutdown_message = "Shutting down";
char const* Platform::cancel_message = "Request canceled";
char const* Platform::offline_message = "Offline";

Platform::Platform() : m_continuousRendering(false) {}

Platform::~Platform() {}

void Platform::requestRender() const {
    if (!m_shutdown && !m_renderRequested.exchange(true)) {
        TANGRAM_WakeEventLoop();
    }
}

bool Platform::notifyRender() const {
    return m_renderRequested.exchange(false);
}

void Platform::setContinuousRendering(bool _isContinuous) {
    m_continuousRendering = _isContinuous;
}

bool Platform::isContinuousRendering() const {
    return m_continuousRendering;
}

bool Platform::bytesFromFileSystem(const char* _path, std::function<char*(size_t)> _allocator) {
    std::ifstream resource(_path, std::ifstream::ate | std::ifstream::binary);

    if(!resource.is_open()) {
        LOGW("Failed to read file at path: %s", _path);
        return false;
    }

    size_t size = resource.tellg();
    char* cdata = _allocator(size);

    resource.seekg(std::ifstream::beg);
    resource.read(cdata, size);
    resource.close();

    return true;
}

FontSourceHandle Platform::systemFont(const std::string& _name, const std::string& _weight, const std::string& _face) const {
    // No-op by default
    return FontSourceHandle();
}

std::vector<FontSourceHandle> Platform::systemFontFallbacksHandle() const {
    // No-op by default
    return {};
}

void Platform::shutdown() {
    if (m_shutdown.exchange(true)) { return; }

    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);

        for (auto& entry : m_urlCallbacks) {
            auto& request = entry.second;
            if (request.callback) {
                UrlResponse response;
                response.error = shutdown_message;
                request.callback(std::move(response));
            }

            if (request.cancelable) {
                cancelUrlRequestImpl(request.id);
            }
        }
        m_urlCallbacks.clear();
        m_urlQueue.clear();
        m_urlQueued = 0;
        m_urlInFlight = 0;
    }
}

UrlRequestHandle Platform::startUrlRequest(Url _url, UrlCallback&& _callback) {
    HttpOptions opts;
    if (!defaultUserAgent.empty()) { opts.headers = "User-Agent: " + defaultUserAgent; }
    return startUrlRequest(_url, opts, std::move(_callback));
}

UrlRequestHandle Platform::startUrlRequest(Url _url, const HttpOptions& _options, UrlCallback&& _callback) {

    assert(_callback);

    if (m_shutdown || (isOffline && !_url.hasFileScheme())) {
        UrlResponse response;
        response.error = m_shutdown ? shutdown_message : offline_message;
        _callback(std::move(response));
        return 0;
    }

    UrlRequestHandle handle = ++m_urlRequestCount;

    // Need to do this in advance in case startUrlRequest calls back synchronously.
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        UrlRequestEntry entry{std::move(_callback), 0, false};
        // network requests are queued if maxUrlRequestsInFlight are already sent
        if (maxUrlRequestsInFlight > 0 && _url.hasHttpScheme()) {
            if (m_urlInFlight >= maxUrlRequestsInFlight) {
                entry.queued = true;
                m_urlQueue.push_back({handle, _url, _options});
                m_urlQueued = m_urlQueue.size();
            } else {
                entry.counted = true;
                ++m_urlInFlight;
            }
        }
        bool queued = entry.queued;
        m_urlCallbacks.emplace(handle, std::move(entry));
        if (queued) { return handle; }
    }

    startUrlRequestNow(_url, _options, handle);
    return handle;
}

void Platform::startUrlRequestNow(const Url& _url, const HttpOptions& _options, UrlRequestHandle _handle) {
    // Start Platform specific url request; the request can complete (and onUrlResponse() erase the entry) on
    //  another thread before this returns, so don't hold a pointer to the entry across the call
    UrlRequestId id = 0;
    if (startUrlRequestImpl(_url, _options, _handle, id)) {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        auto it = m_urlCallbacks.find(_handle);
        if (it != m_urlCallbacks.end()) {
            it->second.id = id;
            it->second.cancelable = true;
        }
    }
}

void Platform::releaseUrlSlot(std::vector<QueuedUrlRequest>& _toStart) {
    if (m_urlInFlight > 0) { --m_urlInFlight; }
    while (!m_urlQueue.empty() && (maxUrlRequestsInFlight == 0 || m_urlInFlight < maxUrlRequestsInFlight)) {
        // highest priority, first queued among equal (max_element returns first of equal elements)
        auto next = std::max_element(m_urlQueue.begin(), m_urlQueue.end(), [](auto& a, auto& b){
            return a.options.priority < b.options.priority; });
        auto it = m_urlCallbacks.find(next->handle);
        if (it != m_urlCallbacks.end()) {
            it->second.queued = false;
            it->second.counted = true;
            ++m_urlInFlight;
            _toStart.push_back(std::move(*next));
        }
        m_urlQueue.erase(next);
    }
    m_urlQueued = m_urlQueue.size();
}

void Platform::startQueued(std::vector<QueuedUrlRequest>& _toStart) {
    for (auto& req : _toStart) { startUrlRequestNow(req.url, req.options, req.handle); }
}

void Platform::cancelUrlRequest(const UrlRequestHandle _request) {
    if (_request == 0) { return; }

    // -1 cancels all requests
    if (_request == UrlRequestHandle(-1)) {
        cancelUrlRequestImpl(UrlRequestId(-1));
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            m_urlCallbacks.clear();
            m_urlQueue.clear();
            m_urlQueued = 0;
            m_urlInFlight = 0;
        }
        return;
    }

    UrlRequestId id = 0;
    UrlCallback callback;
    bool cancelable = false;
    std::vector<QueuedUrlRequest> toStart;

    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        auto it = m_urlCallbacks.find(_request);
        if (it != m_urlCallbacks.end()) {
            id = it->second.id;
            cancelable = it->second.cancelable;
            callback = std::move(it->second.callback);
            if (it->second.queued) {
                // never sent: just remove from queue
                auto qit = std::find_if(m_urlQueue.begin(), m_urlQueue.end(),
                                        [&](auto& r) { return r.handle == _request; });
                if (qit != m_urlQueue.end()) { m_urlQueue.erase(qit); }
                m_urlQueued = m_urlQueue.size();
            } else if (it->second.counted) {
                // slot is free at once, even if impl only finishes the request later
                ++m_urlCanceledInFlight;
                releaseUrlSlot(toStart);
            }
            m_urlCallbacks.erase(it);
        }
    }

    if (cancelable) {
        cancelUrlRequestImpl(id);
    }
    startQueued(toStart);
    // We now always remove and run callback immediately
    if (callback) {
        UrlResponse response;
        response.error = cancel_message;
        callback(std::move(response));
    }
}

void Platform::onUrlResponse(const UrlRequestHandle _request, UrlResponse&& _response) {
    if (m_shutdown) {
        LOGW("onUrlResponse after shutdown");
        return;
    }
    bytesDownloaded += _response.content.size();
    // Find the callback associated with the request.
    UrlCallback callback;
    std::vector<QueuedUrlRequest> toStart;
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        auto it = m_urlCallbacks.find(_request);
        if (it != m_urlCallbacks.end()) {
            callback = std::move(it->second.callback);
            if (it->second.counted) { releaseUrlSlot(toStart); }
            m_urlCallbacks.erase(it);
        }
    }
    startQueued(toStart);
    if (callback) { callback(std::move(_response)); }
}

void logAll(const std::string& msg) {
    logStr(msg);  // to avoid problems with '%' in msg
    TextDisplay::Instance().log(msg);
}

} // namespace Tangram
