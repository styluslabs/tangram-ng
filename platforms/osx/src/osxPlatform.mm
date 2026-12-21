#import "appleAllowedFonts.h"
#import <Foundation/Foundation.h>
#import <CoreText/CoreText.h>

#include "osxPlatform.h"
#include "gl/hardware.h"
#include "log.h"
#include <algorithm>
#include <cmath>
#include <climits>
#include <cstdio>

namespace Tangram {

void logStr(const std::string& msg) { fputs(msg.c_str(), stderr); }

void setCurrentThreadPriority(int priority) {
    // POSIX thread priority is between -20 (highest) and 19 (lowest), NSThread priority between 0.0 (lowest)
    //  and 1.0 (highest)
    [[NSThread currentThread] setThreadPriority:(20 - priority)/40.0];
}

void initGLExtensions() {
    Tangram::Hardware::supportsMapBuffer = true;
}

OSXPlatform::OSXPlatform() : OSXPlatform(UrlClient::Options{}) {}

OSXPlatform::OSXPlatform(UrlClient::Options urlClientOptions) :
    m_urlClient(std::make_unique<UrlClient>(urlClientOptions)) {}

OSXPlatform::~OSXPlatform() {}

void OSXPlatform::shutdown() {
    // Platform::shutdown() first, so callbacks for requests aborted while UrlClient is destroyed are ignored
    //  (instead of starting queued requests)
    Platform::shutdown();
    // Stop all UrlWorker threads
    m_urlClient.reset();
}

// path of font file for descriptor, or empty if none (e.g. font is not file based)
static std::string fontPath(CTFontDescriptorRef desc) {
    std::string path;
    CFURLRef url = desc ? (CFURLRef)CTFontDescriptorCopyAttribute(desc, kCTFontURLAttribute) : NULL;
    if (url) {
        char buff[PATH_MAX];
        if (CFURLGetFileSystemRepresentation(url, true, (UInt8*)buff, sizeof(buff))) { path = buff; }
        CFRelease(url);
    }
    return path;
}

std::vector<FontSourceHandle> OSXPlatform::systemFontFallbacksHandle() const {
    std::vector<FontSourceHandle> handles;
    @autoreleasepool {
        // one family per script (see appleAllowedFonts.mm); regular face if available, else first face
        CTFontCollectionRef collection = CTFontCollectionCreateFromAvailableFonts(NULL);
        CFArrayRef descs = collection ? CTFontCollectionCreateMatchingFontDescriptors(collection) : NULL;
        NSMutableDictionary<NSString*, NSString*>* familyPaths = [NSMutableDictionary dictionary];
        for (CFIndex ii = 0; descs && ii < CFArrayGetCount(descs); ++ii) {
            auto desc = (CTFontDescriptorRef)CFArrayGetValueAtIndex(descs, ii);
            NSString* family = CFBridgingRelease(CTFontDescriptorCopyAttribute(desc, kCTFontFamilyNameAttribute));
            if (!family || !allowedFamily(family)) { continue; }
            NSString* style = CFBridgingRelease(CTFontDescriptorCopyAttribute(desc, kCTFontStyleNameAttribute));
            bool regular = !style || [style isEqualToString:@"Regular"] || [style isEqualToString:@"W3"];
            if (familyPaths[family] && !regular) { continue; }
            std::string path = fontPath(desc);
            if (!path.empty()) { familyPaths[family] = @(path.c_str()); }
        }
        if (descs) { CFRelease(descs); }
        if (collection) { CFRelease(collection); }
        // sort for consistent fallback order
        for (NSString* family in [familyPaths.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
            handles.emplace_back(Url(std::string(familyPaths[family].UTF8String)));
        }
    }
    return handles;
}

FontSourceHandle OSXPlatform::systemFont(const std::string& _name, const std::string& _weight,
                                         const std::string& _face) const {
    std::string path;
    @autoreleasepool {
        // CSS weight 100 - 900 -> CoreText weight trait -1 - 1 (approximately, per NSFontWeight* constants)
        int weight = _weight.empty() ? 400 : std::atoi(_weight.c_str());
        weight = std::min(std::max(100, int(std::lround(weight/100.0))*100), 900);
        static const float ctWeights[] = {-0.8f, -0.6f, -0.4f, 0.0f, 0.23f, 0.3f, 0.4f, 0.56f, 0.62f};
        CTFontSymbolicTraits symTraits = 0;
        if (_face == "italic" || _face == "oblique") { symTraits |= kCTFontItalicTrait; }
        else if (_face == "condensed") { symTraits |= kCTFontCondensedTrait; }
        else if (_face == "expanded") { symTraits |= kCTFontExpandedTrait; }
        else if (_face == "monospace") { symTraits |= kCTFontMonoSpaceTrait; }

        NSDictionary* traits = @{ (id)kCTFontWeightTrait: @(ctWeights[weight/100 - 1]),
                                  (id)kCTFontSymbolicTrait: @(symTraits) };
        NSDictionary* attrs = @{ (id)kCTFontFamilyNameAttribute: @(_name.c_str()),
                                 (id)kCTFontTraitsAttribute: traits };
        CTFontDescriptorRef query = CTFontDescriptorCreateWithAttributes((CFDictionaryRef)attrs);
        // only family is mandatory, so matching returns nearest weight/style of family, or NULL if no such family
        NSSet* mandatory = [NSSet setWithObject:(id)kCTFontFamilyNameAttribute];
        CTFontDescriptorRef match =
            CTFontDescriptorCreateMatchingFontDescriptor(query, (CFSetRef)mandatory);
        if (match) {
            path = fontPath(match);
            CFRelease(match);
        }
        CFRelease(query);
    }
    if (path.empty()) { return {}; }
    return FontSourceHandle(Url(path));
}

bool OSXPlatform::startUrlRequestImpl(const Url& _url, const HttpOptions& _options,
                                      const UrlRequestHandle _request, UrlRequestId& _id) {
    _id = m_urlClient->addRequest(_url.string(), _options,
                                  [this, _request](UrlResponse&& response) {
                                      onUrlResponse(_request, std::move(response));
                                  });
    return true;
}

void OSXPlatform::cancelUrlRequestImpl(const UrlRequestId _id) {
    if (!m_urlClient) { return; }
    if (_id == UrlRequestId(-1)) {
        m_urlClient->cancelAllRequests();
    } else {
        m_urlClient->cancelRequest(_id);
    }
}

} // namespace Tangram
