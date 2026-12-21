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
        m_urlQueued = 0;
        m_urlInFlight = 0;
        m_urlBlocked = 0;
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
    std::vector<UrlRequestHandle> toSend;

    // Need to do this in advance in case startUrlRequest calls back synchronously.
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        auto& entry = m_urlCallbacks[handle];
        entry.callback = std::move(_callback);
        entry.url = _url;
        entry.options = _options;
        bool network = _url.hasHttpScheme();
        // host is rate limiting: wait for retry window instead of sending (and getting 429) right away
        if (network && m_urlBlocked > 0 && isHostBlocked(_url)) {
            entry.blocked = true;
            ++m_urlBlocked;
        }
        if (network && (entry.blocked || (maxUrlRequestsInFlight > 0 && m_urlInFlight >= maxUrlRequestsInFlight))) {
            entry.queued = true;
            ++m_urlQueued;
            drainUrlQueue(toSend);
        } else {
            if (network) { ++m_urlInFlight; }
            toSend.push_back(handle);
        }
    }

    sendUrlRequests(toSend);
    return handle;
}

void Platform::sendUrlRequests(const std::vector<UrlRequestHandle>& _handles) {
    for (UrlRequestHandle handle : _handles) {
        // e.g. response handled on another thread while shutdown() is running
        if (m_shutdown) { return; }
        // copy, since the entry can be erased (canceled) while we're sending
        Url url;
        HttpOptions options;
        int sends = 0;
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            auto it = m_urlCallbacks.find(handle);
            if (it == m_urlCallbacks.end()) { continue; }
            url = it->second.url;
            options = it->second.options;
            sends = ++it->second.sends;
        }
        // the request can complete (and onUrlResponse() erase the entry or queue it for retry) on another thread
        //  before this returns
        UrlRequestId id = 0;
        if (startUrlRequestImpl(url, options, handle, id)) {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            auto it = m_urlCallbacks.find(handle);
            // not if already queued again or resent (retry)
            if (it != m_urlCallbacks.end() && it->second.sends == sends && !it->second.queued) {
                it->second.id = id;
                it->second.cancelable = true;
            }
        }
    }
}

// Network requests beyond maxUrlRequestsInFlight are queued and sent in order of HttpOptions::priority, first
//  queued among equal priority; a canceled request frees its slot at once.
void Platform::drainUrlQueue(std::vector<UrlRequestHandle>& _toSend) {
    if (m_urlQueued == 0) { return; }
    size_t blockedInFlight = 0;
    for (auto& kv : m_urlCallbacks) {
        if (kv.second.blocked && !kv.second.queued) { ++blockedInFlight; }
    }
    while (m_urlQueued > 0 && (maxUrlRequestsInFlight == 0 || m_urlInFlight < maxUrlRequestsInFlight)) {
        bool canSendBlocked = blockedInFlight < m_retryWindow;
        // highest priority, first queued (lowest handle) among equal
        auto next = m_urlCallbacks.end();
        for (auto it = m_urlCallbacks.begin(); it != m_urlCallbacks.end(); ++it) {
            auto& entry = it->second;
            if (!entry.queued || (entry.blocked && !canSendBlocked)) { continue; }
            if (next == m_urlCallbacks.end() || entry.options.priority > next->second.options.priority ||
                (entry.options.priority == next->second.options.priority && it->first < next->first)) { next = it; }
        }
        if (next == m_urlCallbacks.end()) { break; }
        next->second.queued = false;
        --m_urlQueued;
        ++m_urlInFlight;
        if (next->second.blocked) { ++blockedInFlight; }
        _toSend.push_back(next->first);
    }
}

void Platform::eraseUrlEntry(std::unordered_map<UrlRequestHandle, UrlRequestEntry>::iterator _it) {
    auto& entry = _it->second;
    if (entry.queued) { --m_urlQueued; }
    else if (entry.url.hasHttpScheme()) { --m_urlInFlight; }
    if (entry.blocked) { --m_urlBlocked; }
    m_urlCallbacks.erase(_it);
}

bool Platform::isHostBlocked(const Url& _url) const {
    std::string host = _url.netLocation();
    for (auto& kv : m_urlCallbacks) {
        if (kv.second.blocked && kv.second.url.netLocation() == host) { return true; }
    }
    return false;
}

void Platform::cancelUrlRequest(const UrlRequestHandle _request) {
    if (_request == 0) { return; }

    // -1 cancels all requests
    if (_request == UrlRequestHandle(-1)) {
        cancelUrlRequestImpl(UrlRequestId(-1));
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            m_urlCallbacks.clear();
            m_urlQueued = 0;
            m_urlInFlight = 0;
            m_urlBlocked = 0;
        }
        return;
    }

    UrlRequestId id = 0;
    UrlCallback callback;
    bool cancelable = false;
    std::vector<UrlRequestHandle> toSend;

    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        auto it = m_urlCallbacks.find(_request);
        if (it != m_urlCallbacks.end()) {
            auto& entry = it->second;
            id = entry.id;
            cancelable = entry.cancelable;
            callback = std::move(entry.callback);
            // slot is free at once, even if impl only finishes the request later
            if (!entry.queued && entry.url.hasHttpScheme()) { ++m_urlCanceledInFlight; }
            eraseUrlEntry(it);
            drainUrlQueue(toSend);
        }
    }

    if (cancelable) {
        cancelUrlRequestImpl(id);
    }
    sendUrlRequests(toSend);
    // We now always remove and run callback immediately
    if (callback) {
        UrlResponse response;
        response.error = cancel_message;
        callback(std::move(response));
    }
}

// Rate limiting: requests that get HTTP 429 are retried: they are marked blocked and queued again; new requests
//  to a host w/ blocked requests are blocked at once; at most m_retryWindow blocked requests are sent at once
//  (grows by one w/ each non-429 response to a blocked request, back to one w/ each 429), so the responses to
//  blocked requests pace the retries (no timer); we assume 429s don't count against the limit.
// If blocked requests get only 429s for retryGiveUpSecs, all blocked requests fail and further 429s fail at once
//  for retryPauseSecs.
static constexpr int retryGiveUpSecs = 5, retryPauseSecs = 30;

void Platform::onUrlResponse(const UrlRequestHandle _request, UrlResponse&& _response) {
    if (m_shutdown) {
        LOGW("onUrlResponse after shutdown");
        return;
    }
    bytesDownloaded += _response.content.size();
    // Find the callback associated with the request.
    UrlCallback callback;
    std::vector<UrlCallback> failed;  // queued blocked requests when giving up on rate limited host
    std::vector<UrlRequestHandle> toSend;
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        auto it = m_urlCallbacks.find(_request);
        if (it != m_urlCallbacks.end()) {
            auto& entry = it->second;
            auto now = Clock::now();
            bool retry = false;
            if (_response.httpStatus != 429) {
                if (entry.blocked) {
                    m_lastBlockedProgress = now;
                    m_retryWindow = std::min(m_retryWindow + 1, size_t(64));
                }
            } else if (now >= m_retryPausedUntil) {
                std::string host = entry.url.netLocation();
                if (m_urlBlocked == 0) {
                    LOGW("Rate limited (HTTP 429) by %s, retrying", host.c_str());
                    m_lastBlockedProgress = now;
                }
                if (now - m_lastBlockedProgress < std::chrono::seconds(retryGiveUpSecs)) {
                    retry = true;
                    m_retryWindow = 1;
                    if (!entry.blocked) {
                        entry.blocked = true;
                        ++m_urlBlocked;
                    }
                    entry.queued = true;
                    entry.cancelable = false;
                    --m_urlInFlight;
                    ++m_urlQueued;
                } else {
                    LOGW("Rate limited (HTTP 429) by %s for %ds, failing %d blocked requests",
                         host.c_str(), retryGiveUpSecs, int(m_urlBlocked));
                    m_retryPausedUntil = now + std::chrono::seconds(retryPauseSecs);
                    // blocked requests in flight fail when they get 429 (m_retryPausedUntil)
                    for (auto bit = m_urlCallbacks.begin(); bit != m_urlCallbacks.end();) {
                        auto curr = bit++;
                        if (!curr->second.blocked || !curr->second.queued) { continue; }
                        failed.push_back(std::move(curr->second.callback));
                        eraseUrlEntry(curr);
                    }
                }
            }
            if (!retry) {
                callback = std::move(entry.callback);
                eraseUrlEntry(it);
            }
            drainUrlQueue(toSend);
        }
    }
    sendUrlRequests(toSend);
    for (auto& cb : failed) {
        if (!cb) { continue; }
        UrlResponse response;
        response.error = "HTTP 429 (rate limited)";
        response.httpStatus = 429;
        cb(std::move(response));
    }
    if (callback) { callback(std::move(_response)); }
}

void logAll(const std::string& msg) {
    logStr(msg);  // to avoid problems with '%' in msg
    TextDisplay::Instance().log(msg);
}

} // namespace Tangram
