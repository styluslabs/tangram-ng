#include "urlClient.h"
#include "log.h"
#include "util/url.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <curl/curl.h>
#ifndef _MSC_VER
#include <unistd.h>
#endif
#include <time.h>

namespace Tangram {

struct CurlGlobals {
    CurlGlobals() {
        LOGD("curl global init");
        curl_global_init(CURL_GLOBAL_ALL);
    }
    ~CurlGlobals() {
        LOGD("curl global shutdown");
        curl_global_cleanup();
    }
} s_curl;

// file: URLs hold raw paths (see Url, app's "file://" + path), but curl rejects URLs w/ spaces, control chars,
//  etc. ("Malformed input to a URL function", e.g. for macOS ~/Library/Application Support/) and treats '?', '#'
//  as query and fragment, so %-encode the path for curl (curl decodes it to open the file); path separators and
//  other characters valid in a URL path are kept ('\\' for Windows paths)
static std::string curlUrl(const std::string& url) {
    if (url.compare(0, 7, "file://") != 0) { return url; }
    return "file://" + Url::escapeReservedCharacters(url.substr(7), "/:\\!$&'()*+,;=@[]");
}

struct UrlClient::Task {
    // Reduce Task content capacity when it's more than 128kb and last
    // content size was less then half limit_capacity.
    static constexpr size_t limit_capacity = 128 * 1024;

    Request request;
    std::vector<char> content;
    CURL *handle = nullptr;
    curl_slist* slist = nullptr;
    char curlErrorString[CURL_ERROR_SIZE] = {0};
    bool active = false;
    bool canceled = false;

    static size_t curlWriteCallback(char* ptr, size_t size, size_t n, void* user) {
        // Writes data received by libCURL.
        auto* task = reinterpret_cast<Task*>(user);
        if (task->canceled) { return 0; }

        auto& buffer = task->content;
        auto addedSize = size * n;
        auto oldSize = buffer.size();
        buffer.resize(oldSize + addedSize);
        std::memcpy(buffer.data() + oldSize, ptr, addedSize);
        return addedSize;
    }

    /*static size_t curlHeaderCallback(char* ptr, size_t size, size_t n, void* user) {
        auto* task = reinterpret_cast<Task*>(user);
        if (task->canceled) { return 0; }

        size_t nbytes = size * n;
        std::string header(nbytes, '\0');
        std::transform(ptr, ptr + nbytes, header.begin(), ::tolower);
        if(header.compare(0, 14, "cache-control:") == 0) {
          size_t pos = header.find("max-age=", 14);
          if(pos != std::string::npos) {
            task->cacheMaxAge = strtol(&header[pos+8], NULL, 10);
          }
        }
        return nbytes;
    }*/

    Task(const UrlClient& _parent, const Options& _options) {
        // Set up an easy handle for reuse.
        handle = curl_easy_init();
        curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, &curlWriteCallback);
        curl_easy_setopt(handle, CURLOPT_WRITEDATA, this);
        //curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, &curlHeaderCallback);
        //curl_easy_setopt(handle, CURLOPT_HEADERDATA, this);
        curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 1L);
        curl_easy_setopt(handle, CURLOPT_HEADER, 0L);
        curl_easy_setopt(handle, CURLOPT_VERBOSE, 0L);
        curl_easy_setopt(handle, CURLOPT_ACCEPT_ENCODING, "gzip");
        curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, curlErrorString);
        curl_easy_setopt(handle, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, _options.connectionTimeoutMs);
        curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, _options.requestTimeoutMs);
        curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 1);
        curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 20);
        curl_easy_setopt(handle, CURLOPT_TCP_NODELAY, 1);
        curl_easy_setopt(handle, CURLOPT_USERAGENT, _options.userAgentString);
        curl_easy_setopt(handle, CURLOPT_COOKIEFILE, "");  // in-memory cookie store only
        curl_easy_setopt(handle, CURLOPT_SHARE, _parent.m_curlShare);
        if (_options.maxHttpVersion > 1) {
            // try HTTP/2
            if (curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2_0) != 0) {
                LOGE("Error setting CURL_HTTP_VERSION_2_0!");
            }
        }
        // building curl with CURL_CA_NATIVE option should work instead
        //#if defined(_WIN32) curl_easy_setopt(handle, CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA); #endif
    }

    void setup() {
        canceled = false;
        active = true;
    }

    void clear() {
        bool shrink = content.capacity() > limit_capacity &&
            !content.empty() && content.size() < limit_capacity / 2;

        if (shrink) {
            LOGD("Release content buffer %u / %u", content.size(), content.capacity());
            content.resize(limit_capacity / 2);
            content.shrink_to_fit();
        }
        content.clear();

        active = false;
    }

    ~Task() {
        curl_slist_free_all(slist);
        curl_easy_cleanup(handle);
    }

    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

};


UrlClient::UrlClient(Options options) : m_options(options) {

    // Start the curl thread
    m_curlHandle = curl_multi_init();
    m_curlShare = curl_share_init();
    curl_share_setopt(m_curlShare, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
    curl_share_setopt(m_curlShare, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(m_curlShare, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    curl_multi_setopt(m_curlHandle, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
    m_curlRunning = true;
    m_curlWorker = std::make_unique<std::thread>(&UrlClient::curlLoop, this);

    // Init at least one task to avoid checking whether m_tasks is empty in
    // startPendingRequests()
    m_tasks.emplace_back(*this, m_options);
}

UrlClient::~UrlClient() {
    cancelAllRequests();

    // Stop the curl threads.
    m_curlRunning = false;
    curlWakeUp();

    m_curlWorker->join();

    // 1 - curl_multi_remove_handle before any easy handles are cleaned up
    // 2 - curl_easy_cleanup can now be called independently since the easy handle
    //     is no longer connected to the multi handle
    // 3 - curl_multi_cleanup should be called when all easy handles are removed

    // This is probably not needed since all task have been canceled and joined
    for (auto& task : m_tasks) {
        if (task.active) {
            curl_multi_remove_handle(m_curlHandle, task.handle);
        }
    }
    curl_multi_cleanup(m_curlHandle);
    curl_share_cleanup(m_curlShare);
}

void UrlClient::curlWakeUp() {

    curl_multi_wakeup(m_curlHandle);
}

UrlClient::RequestId UrlClient::addRequest(const std::string& _url, const HttpOptions& _options, UrlCallback _onComplete) {

    auto id = ++m_requestCount;
    Request request = {_url, _options, _onComplete, id};

    // Add the request to our list.
    {
        // Lock the mutex to prevent concurrent modification of the
        // list by the curl thread.
        std::lock_guard<std::mutex> lock(m_requestMutex);
        m_requests.push_back(request);
    }
    curlWakeUp();

    return id;
}

void UrlClient::cancelRequest(RequestId _id) {
    UrlCallback callback;
    // First check the pending request list.
    {
        std::lock_guard<std::mutex> lock(m_requestMutex);
        for (auto it = m_requests.begin(), end = m_requests.end(); it != end; ++it) {
            auto& request = *it;
            if (request.id == _id) {
                callback = std::move(request.callback);
                m_requests.erase(it);
                break;
            }
        }
    }

    // We run the callback outside of the mutex lock to prevent deadlock
    // in case the callback makes further calls into this UrlClient.
    if (callback) {
        UrlResponse response;
        response.error = Platform::cancel_message;
        callback(std::move(response));
        return;
    }

    // Check requests that are already active.
    {
        std::lock_guard<std::mutex> lock(m_requestMutex);
        auto it = std::find_if(m_tasks.begin(), m_tasks.end(),
                               [&](auto& t) { return t.active && t.request.id == _id; });
        if (it == std::end(m_tasks)) { return; }
        it->canceled = true;
    }
    curlWakeUp();  // abort canceled active request now (abortCanceledTasks())
}

void UrlClient::abortCanceledTasks() {
    // otherwise curl only aborts a canceled request when data arrives (curlWriteCallback()) or it times out, so it
    //  holds a slot (maxActiveTasks) and its connection until then
    std::vector<UrlCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(m_requestMutex);
        for (auto it = m_tasks.begin(); it != m_tasks.end();) {
            auto& task = *it;
            if (!task.active || !task.canceled) { ++it; continue; }
            curl_multi_remove_handle(m_curlHandle, task.handle);
            callbacks.push_back(std::move(task.request.callback));
            task.clear();
            m_activeTasks--;
            // move inactive task to front for reuse (startPendingRequests())
            auto next = std::next(it);
            m_tasks.splice(m_tasks.begin(), m_tasks, it);
            it = next;
        }
    }
    for (auto& callback : callbacks) {
        if (!callback) { continue; }
        m_dispatcher.enqueue([callback = std::move(callback)]() mutable {
            UrlResponse response;
            response.error = Platform::cancel_message;
            callback(std::move(response));
        });
    }
}

void UrlClient::cancelAllRequests()
{
    std::lock_guard<std::mutex> lock(m_requestMutex);
    for (auto& task : m_tasks) {
        task.canceled = true;
    }
    // For all requests that have not started, finish them now with a
    // canceled response.
    for (auto& request : m_requests) {
        if (request.callback) {
            UrlResponse response;
            response.error = Platform::cancel_message;
            request.callback(std::move(response));
        }
    }
    m_requests.clear();
}

void UrlClient::startPendingRequests() {
    std::unique_lock<std::mutex> lock(m_requestMutex);

    while (m_activeTasks < m_options.maxActiveTasks) {

        if (m_requests.empty()) { break; }

        if (m_tasks.front().active) {
            m_tasks.emplace_front(*this, m_options);
        }

        m_activeTasks++;

        Task& task = m_tasks.front();

        // Swap front with back
        m_tasks.splice(m_tasks.end(), m_tasks, m_tasks.begin());

        task.setup();

        task.request = std::move(m_requests.front());
        m_requests.erase(m_requests.begin());

        // Configure the easy handle.
        curl_easy_setopt(task.handle, CURLOPT_URL, curlUrl(task.request.url).c_str());  // curl copies string

        // set custom request headers
        curl_slist_free_all(task.slist);
        task.slist = NULL;
        if (!task.request.options.headers.empty()) {
            // split string
            const std::string& hdrs = task.request.options.headers;
            size_t start = 0, end = 0;
            while ((end = hdrs.find_first_of("\r\n", start)) != std::string::npos) {
                if (end > start)  // note that curl_slist_append() copies the string
                    task.slist = curl_slist_append(task.slist, hdrs.substr(start, end-start).c_str());
                start = end + 1;
            }
            if (start < hdrs.size())
                task.slist = curl_slist_append(task.slist, hdrs.substr(start).c_str());
        }
        curl_easy_setopt(task.handle, CURLOPT_HTTPHEADER, task.slist);
        // HTTP POST implied if payload not empty
        if (!task.request.options.payload.empty()) {
            curl_easy_setopt(task.handle, CURLOPT_POSTFIELDS, task.request.options.payload.c_str());
        } else {
            curl_easy_setopt(task.handle, CURLOPT_HTTPGET, 1L);  // in case handle previously used for POST
        }

        LOGD("Tasks %d - starting request for url: %s", int(m_activeTasks), task.request.url.c_str());

        curl_multi_add_handle(m_curlHandle, task.handle);
    }
}

void UrlClient::curlLoop() {
    // Based on: https://curl.haxx.se/libcurl/c/multi-app.html

    // Loop until the session is destroyed.
    while (m_curlRunning) {

        // Wait for socket activity, curl_multi_wakeup() (due to new request), internal timeout, or 1000 ms
        int numfds = 0;
        CURLMcode mc = curl_multi_poll(m_curlHandle, NULL, 0, 1000, &numfds);
        if (mc != CURLM_OK) {
            LOGE("curl_multi_poll() failed, code %d.", mc);
            continue;
        }

        abortCanceledTasks();

        // Create tasks from request queue
        startPendingRequests();

        int activeRequests = 0;
        curl_multi_perform(m_curlHandle, &activeRequests);

        while (true) {
            // how many messages are left
            int msgs_left;
            struct CURLMsg *msg = curl_multi_info_read(m_curlHandle, &msgs_left);
            if (!msg) break;

            //LOG("Messages left: %d / active %d", msgs_left, m_activeTasks);

            // Easy handle must be removed for reuse
            curl_multi_remove_handle(m_curlHandle, msg->easy_handle);

            // NB: DONE is the only defined message type.
            if (msg->msg != CURLMSG_DONE) {
                LOGE("Unhandled curl info msg: %d", msg->msg);
                continue;
            }

            CURLcode resultCode = msg->data.result;
            CURL* handle = msg->easy_handle;

            UrlCallback callback;
            UrlResponse response;
            {
                std::lock_guard<std::mutex> lock(m_requestMutex);
                // Find Task for this message
                auto it = std::find_if(m_tasks.begin(), m_tasks.end(),
                                       [&](auto& t) { return t.handle == handle; });
                if (it == std::end(m_tasks)) {
                    assert(false);
                    continue;
                }
                auto& task = *it;
                // Move task to front - for quick reuse
                m_tasks.splice(m_tasks.begin(), m_tasks, it);

                // Get Response content and Request callback
                callback = std::move(task.request.callback);
                response.content = task.content;
                long httpStatus = 0;
                curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &httpStatus);
                response.httpStatus = int(httpStatus);

                const char* url = task.request.url.c_str();
                if (resultCode == CURLE_OK) {
                    LOGD("Succeeded for url (%.0f ms): %s", [=](){
                          double t = 0; curl_easy_getinfo(handle, CURLINFO_TOTAL_TIME, &t); return t*1000;
                        }(), url);
                    response.error.clear();

                } else if (task.canceled) {
                    LOGD("Aborted request for url: %s", url);
                    response.error = Platform::cancel_message;

                } else {
                    // LOGD, with the assumption LOGW is used in NetworkDataSource
                    LOGD("Failed with error %s for url: %s", task.curlErrorString, url);
                    response.error = task.curlErrorString;
                    if (response.error.empty()) { response.error = curl_easy_strerror(resultCode); }
                }

                // Unset task state, clear content
                task.clear();
            }

            // Always run callback regardless of request result.
            if (callback) {
                m_dispatcher.enqueue([callback = std::move(callback),
                                      response = std::move(response)]() mutable {
                                         callback(std::move(response));
                                     });

                //callback(std::move(response));
            }
            m_activeTasks--;
        }
    }
}

} // namespace Tangram
