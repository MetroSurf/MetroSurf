
#pragma once

#if USE(CURL) && defined(METROSURF)

#include <WebCore/SharedBuffer.h>
#include <wtf/Function.h>
#include <wtf/MappedFileData.h>
#include <wtf/Vector.h>
#include <wtf/WallTime.h>
#include <wtf/text/WTFString.h>

namespace WebCore {

class ResourceRequest;
class ResourceResponse;

namespace DiskCache {

struct Entry {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Entry);
    String key;
    String url;
    uint32_t statusCode { 0 };
    String statusText;
    String httpVersion;
    Vector<std::pair<String, String>> headers;
    Vector<std::pair<String, String>> varyingHeaders;
    WallTime responseTime;
    RefPtr<FragmentedSharedBuffer> body;
    bool isScript { false };

    size_t maximumBodySize() const;
    ResourceResponse response() const;
    std::unique_ptr<Entry> isolatedCopy() const;
};

WEBCORE_EXPORT void initialize(const String& directory, uint64_t capacity, bool hasLittleMemory);
WEBCORE_EXPORT void clear();
WEBCORE_EXPORT void setPrivateBrowsing(bool);

bool canStore(const ResourceRequest&);
bool canRetrieve(const ResourceRequest&);
bool has(const ResourceRequest&);
String keyFor(const ResourceRequest&);
bool retrieve(const String& key, Function<void(std::unique_ptr<Entry>&&)>&&);

enum class Use : uint8_t { No, AfterValidation, Yes };
Use useFor(const Entry&, const ResourceRequest&);
void makeConditional(ResourceRequest&, const Entry&);

std::unique_ptr<Entry> createEntry(const String& key, const ResourceRequest&, const ResourceResponse&);
static constexpr size_t maximumBodySize = 6 * 1024 * 1024;
static constexpr size_t maximumScriptSize = 24 * 1024 * 1024;
void store(std::unique_ptr<Entry>&&);
void updateHeaders(Entry&, const ResourceResponse& validatingResponse);
void remove(const String& key);
void clearForHost(const String& host);

WEBCORE_EXPORT bool isEnabled();
uint64_t nameForData(const String& url, unsigned hash, unsigned length);
bool retrieveData(uint64_t name, NOESCAPE const Function<std::span<uint8_t>(size_t)>&);
std::optional<FileSystem::MappedFileData> mapData(uint64_t name);
std::optional<FileSystem::MappedFileData> storeAndMapData(uint64_t name, std::span<const uint8_t>);
void storeData(uint64_t name, Vector<uint8_t>&&);
void removeData(uint64_t name);

}
}

#endif
