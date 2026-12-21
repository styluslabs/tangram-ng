#pragma once

#include "util/url.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <cassert>

namespace Tangram {

// Handle for URL requests.
// This is the handle which Platform uses to identify an UrlRequest.
using UrlRequestHandle = uint64_t;

// Result of a URL request. If the request could not be completed or if the
// host returned an HTTP status code >= 400, error will be non-empty. The content
// of the error string may be different for each platform type.
struct UrlResponse {
    std::vector<char> content;
    std::string error;
    int httpStatus = 0;  // HTTP status code if a response was received (0 if unknown or not set by platform)
};

// Function type for receiving data from a URL request.
using UrlCallback = std::function<void(UrlResponse&&)>;

struct HttpOptions {
    HttpOptions(const char* hdrs = "", const char* post = "") : headers(hdrs), payload(post) {}
    std::string headers;  // put all headers in single string separated by newlines for now
    std::string payload;  // implies POST if not empty
    // send order of queued requests: highest first, FIFO among equal (tiles: load batch, so newest first)
    int64_t priority = INT64_MAX;

    void addHeader(const std::string& hdr, const std::string& val) {
        assert(hdr.size() && hdr.back() != ':' && hdr.back() != ' ' && val.size());
        if (headers.find(hdr + ":") != std::string::npos) { return; }
        //headers.reserve(hdr.size() + val.size() + 4);
        if (!headers.empty()) { headers.append("\r\n"); }
        headers.append(hdr).append(": ").append(val);
    }
};

struct UrlOptions {
    std::vector<std::string> subdomains;
    HttpOptions httpOptions;
    bool isTms = false;
};

using FontSourceLoader = std::function<std::vector<char>()>;

struct FontSourceHandle {

    FontSourceHandle() {}
    ~FontSourceHandle() {}

    explicit FontSourceHandle(Url path) : fontPath(path) { tag = FontPath; }
    explicit FontSourceHandle(std::string name) : fontName(name) { tag = FontName; }
    explicit FontSourceHandle(FontSourceLoader loader) : fontLoader(loader) { tag = FontLoader; }

    enum { FontPath, FontName, FontLoader, None } tag = None;
    Url fontPath;
    std::string fontName;
    FontSourceLoader fontLoader;

    bool isValid() const { return tag != None; }
};

// Platform-specific function for logging to console
void logStr(const std::string& msg);

// log an already formatted string to console and to screen log
void logAll(const std::string& msg);

void initGLExtensions();

// Set the priority of the current thread. Priority is equivalent to pthread niceness
void setCurrentThreadPriority(int priority);

class Platform {

public:

    Platform();
    virtual ~Platform();

    // Subclasses must call Platform::shutdown() when overriding shutdown, before stopping their URL request handling
    //  (e.g. destroying UrlClient), so that responses to requests aborted by that are ignored
    virtual void shutdown();

    // Request that a new frame be rendered by the windowing system
    virtual void requestRender() const;
    // called when rendering frame, so impl can clear flag used to avoid duplicate render requests
    virtual bool notifyRender() const;
    // true: windowing system redraws frames continuously; false: only when requestRender() is called
    virtual void setContinuousRendering(bool _isContinuous);
    virtual bool isContinuousRendering() const;

    virtual FontSourceHandle systemFont(const std::string& _name, const std::string& _weight, const std::string& _face) const;
    virtual std::vector<FontSourceHandle> systemFontFallbacksHandle() const;

    // called when tiles are written to cache (e.g. so app can manage cache size)
    void notifyStorage(int64_t bytes) const { if(onNotifyStorage) onNotifyStorage(bytes); }
    std::function<void(int64_t)> onNotifyStorage;

    // URL requests

    // fetch _url asynchronously; _callback gets the data or error, possibly on another thread
    UrlRequestHandle startUrlRequest(Url _url, UrlCallback&& _callback);
    UrlRequestHandle startUrlRequest(Url _url, const HttpOptions& _options, UrlCallback&& _callback);
    // callback runs at once w/ error cancel_message; -1 cancels all requests (callbacks not run)
    void cancelUrlRequest(UrlRequestHandle _request);

    size_t activeUrlRequests() const { return m_urlCallbacks.size(); }
    // for debug info (FrameInfo): requests sent and not finished or canceled, queued, and canceled after being sent
    size_t urlRequestsInFlight() const { return m_urlInFlight; }
    size_t urlRequestsQueued() const { return m_urlQueued; }
    uint64_t urlRequestsCanceledInFlight() const { return m_urlCanceledInFlight; }

    // max network requests passed to platform impl at once (0: no limit); set before requests are made
    uint32_t maxUrlRequestsInFlight = 0;
    std::atomic_uint_fast64_t bytesDownloaded = {0};
    std::atomic_bool isOffline{false};
    std::string defaultUserAgent = "Tangram";

    // UrlResponse::error for requests failed by Platform
    static char const* shutdown_message;
    static char const* cancel_message;
    static char const* offline_message;

protected:
    static bool bytesFromFileSystem(const char* _path, std::function<char*(size_t)> _allocator);

    std::atomic_bool m_shutdown{false};
    bool m_continuousRendering;
    mutable std::atomic_bool m_renderRequested{false};

    // URL requests

    // platform impl specific request id, only for canceling requests
    using UrlRequestId = uint64_t;

    // return true when _id has been set (i.e. request is async and can be canceled)
    virtual bool startUrlRequestImpl(const Url& _url, const HttpOptions& _options, UrlRequestHandle _request, UrlRequestId& _id) = 0;
    virtual void cancelUrlRequestImpl(UrlRequestId _id) = 0;
    // to be called by implementations to pass UrlResponse
    void onUrlResponse(UrlRequestHandle _request, UrlResponse&& _response);

    struct UrlRequestEntry {
        UrlCallback callback;
        Url url;
        HttpOptions options;
        UrlRequestId id = 0;
        bool cancelable = false;  // id set by platform impl
        bool queued = false;  // network request waiting to be sent (maxUrlRequestsInFlight or rate limiting)
        bool blocked = false;  // host is rate limiting (429), so only sent within m_retryWindow
        int sends = 0;  // times passed to platform impl
    };

    // pass requests to platform impl (m_callbackMutex not locked)
    void sendUrlRequests(const std::vector<UrlRequestHandle>& _handles);
    // these require m_callbackMutex locked: take queued requests to send
    void drainUrlQueue(std::vector<UrlRequestHandle>& _toSend);
    void eraseUrlEntry(std::unordered_map<UrlRequestHandle, UrlRequestEntry>::iterator _it);
    bool isHostBlocked(const Url& _url) const;

    std::mutex m_callbackMutex;
    std::unordered_map<UrlRequestHandle, UrlRequestEntry> m_urlCallbacks;  // all requests; guarded by m_callbackMutex
    std::atomic_uint_fast64_t m_urlRequestCount = {0};
    std::atomic<size_t> m_urlInFlight{0}, m_urlQueued{0};  // network requests sent (not queued) and queued
    std::atomic_uint_fast64_t m_urlCanceledInFlight{0};

    // rate limiting (HTTP 429), see onUrlResponse(); guarded by m_callbackMutex
    using Clock = std::chrono::steady_clock;
    size_t m_urlBlocked = 0;  // blocked entries
    size_t m_retryWindow = 1;  // max blocked requests in flight
    Clock::time_point m_lastBlockedProgress, m_retryPausedUntil;
};

} // namespace Tangram
