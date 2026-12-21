#pragma once

#include "platform.h"
#include "urlClient.h"

namespace Tangram {

// macOS platform: HTTP via UrlClient (libcurl, as Linux and Windows), system fonts via CoreText (font files are
//  passed by path, since the stb/fontstash font backend only loads files or memory)
class OSXPlatform : public Platform {
public:
    OSXPlatform();
    explicit OSXPlatform(UrlClient::Options urlClientOptions);
    ~OSXPlatform() override;
    void shutdown() override;
    std::vector<FontSourceHandle> systemFontFallbacksHandle() const override;
    FontSourceHandle systemFont(const std::string& _name, const std::string& _weight,
                                const std::string& _face) const override;

    bool startUrlRequestImpl(const Url& _url, const HttpOptions& _options,
        const UrlRequestHandle _request, UrlRequestId& _id) override;
    void cancelUrlRequestImpl(const UrlRequestId _id) override;

protected:
    std::unique_ptr<UrlClient> m_urlClient;
};

} // namespace Tangram
