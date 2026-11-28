#pragma once

#include "util/url.h"

#include <atomic>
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
};

// Function type for receiving data from a URL request.
using UrlCallback = std::function<void(UrlResponse&&)>;

struct HttpOptions {
    HttpOptions(const char* hdrs = "", const char* post = "") : headers(hdrs), payload(post) {}
    std::string headers;  // put all headers in single string separated by newlines for now
    std::string payload;  // implies POST if not empty
    // requests queued by Platform (maxUrlRequestsInFlight) are sent in order of decreasing priority, FIFO for equal
    //  priority; tile data: TileManager load batch (NetworkDataSource), so newest tiles first; other requests: first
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

    // Subclasses must call Platform::shutdown() when overriding shutdown
    virtual void shutdown();

    // Request that a new frame be rendered by the windowing system
    virtual void requestRender() const;

    // called when rendering frame, so impl can clear flag used to avoid duplicate render requests
    virtual bool notifyRender() const;

    // If called with 'true', the windowing system will re-draw frames continuously;
    // otherwise new frames will only be drawn when 'requestRender' is called.
    virtual void setContinuousRendering(bool _isContinuous);

    virtual bool isContinuousRendering() const;

    // Start retrieving data from a URL asynchronously. When the request is
    // finished, the callback _callback will be run with the data or error that
    // was retrieved from the URL _url. The callback may run on a different
    // thread than the original call to startUrlRequest.
    UrlRequestHandle startUrlRequest(Url _url, UrlCallback&& _callback);

    UrlRequestHandle startUrlRequest(Url _url, const HttpOptions& _options, UrlCallback&& _callback);

    // Stop retrieving data from a URL that was previously requested. When a
    // request is canceled its callback will still be run, but the response
    // will have an error string and the data may not be complete.
    void cancelUrlRequest(UrlRequestHandle _request);

    virtual FontSourceHandle systemFont(const std::string& _name, const std::string& _weight, const std::string& _face) const;

    virtual std::vector<FontSourceHandle> systemFontFallbacksHandle() const;

    size_t activeUrlRequests() const { return m_urlCallbacks.size(); }

    // Max network requests passed to the platform implementation at once (0: no limit, i.e. no queue); others are
    //  queued and sent in order of HttpOptions::priority (newest tiles first); a canceled request frees its slot at
    //  once. Set before requests are made (e.g. from app config).
    uint32_t maxUrlRequestsInFlight = 0;
    // for debug info (FrameInfo): requests sent and not finished or canceled, queued, and canceled after being sent
    size_t urlRequestsInFlight() const { return m_urlInFlight; }
    size_t urlRequestsQueued() const { return m_urlQueued; }
    uint64_t urlRequestsCanceledInFlight() const { return m_urlCanceledInFlight; }
    // called when tiles are written to cache (e.g. so app can manage cache size)
    void notifyStorage(int64_t bytes) const { if(onNotifyStorage) onNotifyStorage(bytes); }

    std::atomic_uint_fast64_t bytesDownloaded = {0};
    std::atomic_bool isOffline{false};
    std::function<void(int64_t)> onNotifyStorage;
    std::string defaultUserAgent = "Tangram";

    static char const* shutdown_message;
    static char const* cancel_message;
    static char const* offline_message;

protected:
    // Platform implementation specific id for URL requests. This id is
    // interpreted differently for each platform type, so do not perform any
    // application logic with its value.
    // It's purpose is to be able to cancel UrlRequests
    using UrlRequestId = uint64_t;

    // To be called by implementations to pass UrlResponse
    void onUrlResponse(UrlRequestHandle _request, UrlResponse&& _response);

    virtual void cancelUrlRequestImpl(UrlRequestId _id) = 0;

    // Return true when UrlRequestId has been set (i.e. when request is async and can be canceled)
    virtual bool startUrlRequestImpl(const Url& _url, const HttpOptions& _options, UrlRequestHandle _request, UrlRequestId& _id) = 0;

    static bool bytesFromFileSystem(const char* _path, std::function<char*(size_t)> _allocator);

    std::atomic_bool m_shutdown{false};

    bool m_continuousRendering;

    std::mutex m_callbackMutex;
    struct UrlRequestEntry {
        UrlCallback callback;
        UrlRequestId id;
        bool cancelable;
        bool queued = false;  // waiting in m_urlQueue
        bool counted = false;  // counted in m_urlInFlight (maxUrlRequestsInFlight > 0)
    };
    std::unordered_map<UrlRequestHandle, UrlRequestEntry> m_urlCallbacks;

    // request queue (maxUrlRequestsInFlight > 0); guarded by m_callbackMutex
    struct QueuedUrlRequest {
        UrlRequestHandle handle;
        Url url;
        HttpOptions options;
    };
    std::deque<QueuedUrlRequest> m_urlQueue;
    std::atomic<size_t> m_urlInFlight{0}, m_urlQueued{0};
    std::atomic_uint_fast64_t m_urlCanceledInFlight{0};
    // start request w/ platform implementation (m_callbackMutex not locked)
    void startUrlRequestNow(const Url& _url, const HttpOptions& _options, UrlRequestHandle _handle);
    // release slot of counted request and take queued requests to start (m_callbackMutex locked)
    void releaseUrlSlot(std::vector<QueuedUrlRequest>& _toStart);
    void startQueued(std::vector<QueuedUrlRequest>& _toStart);
    std::atomic_uint_fast64_t m_urlRequestCount = {0};
    mutable std::atomic_bool m_renderRequested{false};
};

} // namespace Tangram
