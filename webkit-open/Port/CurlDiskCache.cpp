#include "config.h"
#include "CurlDiskCache.h"

#if USE(CURL) && defined(METROSURF)

#include "CacheValidation.h"
#include "HTTPHeaderNames.h"
#include "HTTPParsers.h"
#include "MIMETypeRegistry.h"
#include "RegistrableDomain.h"
#include "ResourceRequest.h"
#include "ResourceResponse.h"
#include <wtf/FileHandle.h>
#include <wtf/FileSystem.h>
#include <wtf/HashMap.h>
#include <wtf/HexNumber.h>
#include <wtf/Lock.h>
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/SHA1.h>
#include <wtf/StdLibExtras.h>
#include <wtf/WorkQueue.h>
#include <wtf/persistence/PersistentCoders.h>
#include <wtf/persistence/PersistentDecoder.h>
#include <wtf/persistence/PersistentEncoder.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/SuperFastHash.h>

namespace WebCore {
void didMapResponseBody(const String& url, Ref<SharedBuffer>&&);
}

namespace WebCore::DiskCache {

struct Header {
    uint32_t magic;
    uint32_t metadataSize;
    uint32_t bodySize;
    uint32_t bodyHash;
};
static constexpr uint32_t responseMagic = 0x4d535232;
static constexpr uint32_t dataMagic = 0x4d534432;
static constexpr uint32_t maximumMetadataSize = 256 * 1024;
static constexpr uint32_t maximumFileBodySize = maximumScriptSize;
static size_t s_maximumPendingSize = 16 * 1024 * 1024;
static size_t s_maximumPendingScriptSize = 64 * 1024 * 1024;

struct IndexEntry {
    uint32_t size { 0 };
    WallTime lastUse;
};

static std::atomic<bool> s_isInitialized;
static std::atomic<bool> s_isPrivate;
static std::atomic<bool> s_isIndexLoaded;
static std::atomic<size_t> s_pendingSize;
static std::atomic<size_t> s_pendingScriptSize;
static std::atomic<size_t> s_pendingDataSize;
static std::atomic<unsigned> s_generation;
static Lock s_indexLock;

static UncheckedKeyHashMap<uint64_t, IndexEntry>& index() WTF_REQUIRES_LOCK(s_indexLock)
{
    static NeverDestroyed<UncheckedKeyHashMap<uint64_t, IndexEntry>> index;
    return index;
}
static uint64_t s_totalSize WTF_GUARDED_BY_LOCK(s_indexLock);
static uint64_t s_capacity;

static String& directory()
{
    static NeverDestroyed<String> directory;
    return directory;
}

static WorkQueue& readQueue()
{
    static NeverDestroyed<Ref<WorkQueue>> queue = WorkQueue::create("HTTP cache read"_s, WorkQueue::QOS::UserInitiated);
    return queue.get();
}

static WorkQueue& writeQueue()
{
    static NeverDestroyed<Ref<WorkQueue>> queue = WorkQueue::create("HTTP cache write"_s, WorkQueue::QOS::Utility);
    return queue.get();
}

static uint64_t nameFromDigest(const SHA1::Digest& digest)
{
    uint64_t name = 0;
    for (unsigned i = 0; i < 8; ++i)
        name = (name << 8) | digest[i];
    return (name & 0x7fffffffffffffffull) | 1;
}

static uint64_t nameForKey(const String& key)
{
    SHA1 sha1;
    sha1.addUTF8Bytes(key);
    SHA1::Digest digest;
    sha1.computeHash(digest);
    return nameFromDigest(digest);
}

static String pathFor(uint64_t name)
{
    return FileSystem::pathByAppendingComponent(directory(), makeString(hex(name, 16, Lowercase)));
}

static std::optional<uint64_t> nameFromFileName(const String& fileName)
{
    if (fileName.length() != 16)
        return std::nullopt;
    uint64_t name = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (!isASCIIHexDigit(fileName[i]))
            return std::nullopt;
        name = (name << 4) | toASCIIHexValue(fileName[i]);
    }
    return name;
}

static bool isKnownToBeMissing(uint64_t name)
{
    if (!s_isIndexLoaded)
        return false;
    Locker locker { s_indexLock };
    return !index().contains(name);
}

static void deleteOrSetAside(const String& path)
{
    if (FileSystem::deleteFile(path) || !FileSystem::fileExists(path))
        return;
    static std::atomic<unsigned> count;
    FileSystem::moveFile(path, makeString(path, '.', WallTime::now().secondsSinceEpoch().secondsAs<uint64_t>(), '-', ++count, ".old"_s));
}

static void forget(uint64_t name)
{
    deleteOrSetAside(pathFor(name));
    Locker locker { s_indexLock };
    if (auto entry = index().takeOptional(name))
        s_totalSize -= entry->size;
}

static void didUse(uint64_t name)
{
    static constexpr Seconds precision { 1_h };
    {
        Locker locker { s_indexLock };
        auto it = index().find(name);
        auto now = WallTime::now();
        if (it == index().end() || now - it->value.lastUse < precision)
            return;
        it->value.lastUse = now;
    }
    writeQueue().dispatch([name] {
        FileSystem::updateFileModificationTime(pathFor(name));
    });
}

static void makeRoom()
{
    Vector<std::pair<WallTime, uint64_t>> entries;
    uint64_t excess = 0;
    {
        Locker locker { s_indexLock };
        if (s_totalSize <= s_capacity)
            return;
        excess = s_totalSize - s_capacity / 10 * 8;
        entries.reserveInitialCapacity(index().size());
        for (auto& entry : index())
            entries.append({ entry.value.lastUse, entry.key });
    }
    std::ranges::sort(entries);
    for (auto& [lastUse, name] : entries) {
        uint32_t size = 0;
        {
            Locker locker { s_indexLock };
            size = index().get(name).size;
        }
        forget(name);
        if (size >= excess)
            break;
        excess -= size;
    }
}

static void loadIndex()
{
    for (auto& fileName : FileSystem::listDirectory(directory())) {
        auto path = FileSystem::pathByAppendingComponent(directory(), fileName);
        auto name = nameFromFileName(fileName);
        if (!name) {
            FileSystem::deleteFile(path);
            continue;
        }
        auto size = FileSystem::fileSize(path);
        auto time = FileSystem::fileModificationTime(path);
        if (!size || !time)
            continue;
        Locker locker { s_indexLock };
        if (index().add(*name, IndexEntry { static_cast<uint32_t>(*size), *time }).isNewEntry)
            s_totalSize += *size;
    }
    s_isIndexLoaded = true;
    makeRoom();
}

void initialize(const String& path, uint64_t capacity, bool hasLittleMemory)
{
    ASSERT(isMainThread());
    if (hasLittleMemory) {
        s_maximumPendingSize = 4 * 1024 * 1024;
        s_maximumPendingScriptSize = 16 * 1024 * 1024;
    }
    if (s_isInitialized || !FileSystem::makeAllDirectories(path))
        return;
    directory() = path.isolatedCopy();
    s_capacity = capacity;
    s_isInitialized = true;
    writeQueue().dispatch([] {
        loadIndex();
    });
}

bool isEnabled()
{
    return s_isInitialized && !s_isPrivate;
}

void setPrivateBrowsing(bool isPrivate)
{
    s_isPrivate = isPrivate;
}

void clear()
{
    if (!s_isInitialized)
        return;
    ++s_generation;
    writeQueue().dispatchSync([] {
        for (auto& fileName : FileSystem::listDirectory(directory()))
            deleteOrSetAside(FileSystem::pathByAppendingComponent(directory(), fileName));
        Locker locker { s_indexLock };
        index().clear();
        s_totalSize = 0;
    });
}

static bool writeFile(uint64_t name, uint32_t magic, std::span<const uint8_t> metadata, std::span<const std::span<const uint8_t>> body)
{
    static Lock writeLock;
    Locker writeLocker { writeLock };
    auto path = pathFor(name);
    auto temporaryPath = makeString(path, ".tmp"_s);
    size_t bodySize = 0;
    SuperFastHash bodyHash;
    for (auto& part : body) {
        bodySize += part.size();
        bodyHash.addCharacters(part);
    }
    Header header { magic, static_cast<uint32_t>(metadata.size()), static_cast<uint32_t>(bodySize), bodyHash.hash() };
    bool isWritten = false;
    {
        auto file = FileSystem::openFile(temporaryPath, FileSystem::FileOpenMode::Truncate);
        isWritten = file && std::ranges::all_of(body, [&](auto part) {
            return part.empty() || file.write(part) == part.size();
        }) && (metadata.empty() || file.write(metadata) == metadata.size())
            && file.write(asByteSpan(header)) == sizeof(header);
    }
    auto moveIntoPlace = [&] {
        if (FileSystem::moveFile(temporaryPath, path))
            return true;
        deleteOrSetAside(path);
        return FileSystem::moveFile(temporaryPath, path);
    };
    if (!isWritten || !moveIntoPlace()) {
        FileSystem::deleteFile(temporaryPath);
        forget(name);
        return false;
    }
    {
        Locker locker { s_indexLock };
        uint32_t size = sizeof(header) + metadata.size() + bodySize;
        auto& entry = index().add(name, IndexEntry { }).iterator->value;
        s_totalSize = s_totalSize - entry.size + size;
        entry = { size, WallTime::now() };
    }
    if (s_isIndexLoaded)
        makeRoom();
    return true;
}

static std::optional<Header> readHeader(FileSystem::FileHandle& file, uint32_t magic)
{
    auto size = file ? file.size() : std::nullopt;
    if (!size || *size < sizeof(Header))
        return std::nullopt;
    Header header;
    if (!file.seek(*size - sizeof(header), FileSystem::FileSeekOrigin::Beginning) || file.read(asMutableByteSpan(header)) != sizeof(header)
        || header.magic != magic || header.metadataSize > maximumMetadataSize || header.bodySize > maximumFileBodySize)
        return std::nullopt;
    if (*size != static_cast<uint64_t>(sizeof(header)) + header.metadataSize + header.bodySize)
        return std::nullopt;
    if (!file.seek(header.bodySize, FileSystem::FileSeekOrigin::Beginning))
        return std::nullopt;
    return header;
}

static constexpr size_t smallestBodyToMap = 64 * 1024;

static RefPtr<SharedBuffer> mapBody(FileSystem::FileHandle& file, size_t bodySize)
{
    auto mapped = file.map(FileSystem::MappedFileMode::Private, FileSystem::FileOpenMode::Read);
    if (!mapped || mapped->size() < bodySize)
        return nullptr;
    return SharedBuffer::create(DataSegment::Provider { [mapped = WTF::move(*mapped), bodySize] {
        return std::as_const(mapped).span().first(bodySize);
    } });
}

static bool isValidData(const Header& header, std::span<const uint8_t> body)
{
    return header.magic == dataMagic && !header.metadataSize && header.bodySize == body.size() && SuperFastHash::computeHash(body) == header.bodyHash;
}

static RefPtr<SharedBuffer> readBody(FileSystem::FileHandle& file, const Header& header)
{
    RefPtr<SharedBuffer> body;
    if (header.bodySize >= smallestBodyToMap)
        body = mapBody(file, header.bodySize);
    if (!body) {
        Vector<uint8_t> data(header.bodySize);
        if (!file.seek(0, FileSystem::FileSeekOrigin::Beginning) || (header.bodySize && file.read(data.mutableSpan()) != data.size()))
            return nullptr;
        body = SharedBuffer::create(WTF::move(data));
    }
    if (header.bodySize && SuperFastHash::computeHash(body->span()) != header.bodyHash)
        return nullptr;
    return body;
}

static std::unique_ptr<Entry> readEntry(uint64_t name, const String& key)
{
    auto file = FileSystem::openFile(pathFor(name), FileSystem::FileOpenMode::Read);
    auto header = readHeader(file, responseMagic);
    if (!header || !header->metadataSize)
        return nullptr;
    Vector<uint8_t> metadata(header->metadataSize);
    if (file.read(metadata.mutableSpan()) != metadata.size())
        return nullptr;

    WTF::Persistence::Decoder decoder { metadata.span() };
    std::optional<String> entryKey, url, statusText, httpVersion;
    std::optional<uint32_t> statusCode;
    std::optional<Vector<std::pair<String, String>>> headers, varyingHeaders;
    std::optional<WallTime> responseTime;
    decoder >> entryKey;
    if (!entryKey || *entryKey != key)
        return nullptr;
    decoder >> url;
    decoder >> statusCode;
    decoder >> statusText;
    decoder >> httpVersion;
    decoder >> headers;
    decoder >> varyingHeaders;
    decoder >> responseTime;
    if (!url || !statusCode || !statusText || !httpVersion || !headers || !varyingHeaders || !responseTime || !decoder.verifyChecksum())
        return nullptr;

    RefPtr body = readBody(file, *header);
    if (!body)
        return nullptr;

    auto entry = makeUnique<Entry>();
    entry->key = WTF::move(*entryKey);
    entry->url = WTF::move(*url);
    entry->statusCode = *statusCode;
    entry->statusText = WTF::move(*statusText);
    entry->httpVersion = WTF::move(*httpVersion);
    entry->headers = WTF::move(*headers);
    entry->varyingHeaders = WTF::move(*varyingHeaders);
    entry->responseTime = *responseTime;
    entry->body = WTF::move(body);
    return entry;
}

std::unique_ptr<Entry> Entry::isolatedCopy() const
{
    auto copy = makeUnique<Entry>();
    copy->key = key.isolatedCopy();
    copy->url = url.isolatedCopy();
    copy->statusCode = statusCode;
    copy->statusText = statusText.isolatedCopy();
    copy->httpVersion = httpVersion.isolatedCopy();
    for (auto& [name, value] : headers)
        copy->headers.append({ name.isolatedCopy(), value.isolatedCopy() });
    for (auto& [name, value] : varyingHeaders)
        copy->varyingHeaders.append({ name.isolatedCopy(), value.isolatedCopy() });
    copy->responseTime = responseTime;
    copy->body = body;
    copy->isScript = isScript;
    return copy;
}

size_t Entry::maximumBodySize() const
{
    return isScript ? maximumScriptSize : DiskCache::maximumBodySize;
}

ResourceResponse Entry::response() const
{
    ResourceResponse response;
    response.setURL(URL { url });
    response.setHTTPStatusCode(statusCode);
    response.setHTTPStatusText(String { statusText });
    response.setHTTPVersion(String { httpVersion });
    for (auto& [name, value] : headers)
        response.setHTTPHeaderField(name, value);
    response.setExpectedContentLength(body ? body->size() : 0);
    response.setMimeType(extractMIMETypeFromMediaType(response.httpHeaderField(HTTPHeaderName::ContentType)).convertToASCIILowercase());
    response.setTextEncodingName(extractCharsetFromMediaType(response.httpHeaderField(HTTPHeaderName::ContentType)).toString());
    response.setSource(ResourceResponse::Source::DiskCache);
    return response;
}

bool canStore(const ResourceRequest& request)
{
    if (!isEnabled() || !request.url().protocolIsInHTTPFamily() || request.httpMethod() != "GET"_s || request.httpBody())
        return false;
    if (request.cachePolicy() == ResourceRequestCachePolicy::DoNotUseAnyCache)
        return false;
    switch (request.requester()) {
    case ResourceRequestRequester::Media:
    case ResourceRequestRequester::Ping:
    case ResourceRequestRequester::Beacon:
    case ResourceRequestRequester::EventSource:
        return false;
    default:
        break;
    }
    return !request.hasHTTPHeaderField(HTTPHeaderName::Range) && !request.hasHTTPHeaderField(HTTPHeaderName::Authorization);
}

bool canRetrieve(const ResourceRequest& request)
{
    return canStore(request) && !request.isConditional() && request.cachePolicy() != ResourceRequestCachePolicy::ReloadIgnoringCacheData;
}

String keyFor(const ResourceRequest& request)
{
    return makeString(RegistrableDomain { request.firstPartyForCookies() }.string(), ' ', request.url().stringWithoutFragmentIdentifier());
}

bool has(const ResourceRequest& request)
{
    ASSERT(isMainThread());
    if (!s_isIndexLoaded || !canRetrieve(request))
        return false;
    auto name = nameForKey(keyFor(request));
    Locker locker { s_indexLock };
    return index().contains(name);
}

bool retrieve(const String& key, Function<void(std::unique_ptr<Entry>&&)>&& completionHandler)
{
    ASSERT(isMainThread());
    auto name = nameForKey(key);
    if (isKnownToBeMissing(name))
        return false;
    readQueue().dispatch([name, key = key.isolatedCopy(), completionHandler = WTF::move(completionHandler)]() mutable {
        auto entry = readEntry(name, key);
        if (entry)
            didUse(name);
        callOnMainThread([entry = WTF::move(entry), completionHandler = WTF::move(completionHandler)]() mutable {
            completionHandler(WTF::move(entry));
        });
    });
    return true;
}

static String digestForVary(const ResourceRequest& request, const String& headerName)
{
    auto value = request.httpHeaderField(headerName);
    if (value.isNull())
        return emptyString();
    SHA1 sha1;
    sha1.addUTF8Bytes(value);
    return String { sha1.computeHexDigest().span() };
}

Use useFor(const Entry& entry, const ResourceRequest& request)
{
    for (auto& [headerName, digest] : entry.varyingHeaders) {
        if (digestForVary(request, headerName) != digest)
            return Use::No;
    }

    auto policy = request.cachePolicy();
    if (policy == ResourceRequestCachePolicy::ReturnCacheDataElseLoad || policy == ResourceRequestCachePolicy::ReturnCacheDataDontLoad)
        return Use::Yes;

    auto response = entry.response();
    bool hasValidator = response.httpHeaderFields().contains(HTTPHeaderName::ETag) || response.httpHeaderFields().contains(HTTPHeaderName::LastModified);
    auto otherwise = hasValidator ? Use::AfterValidation : Use::No;
    if (policy == ResourceRequestCachePolicy::RefreshAnyCacheData)
        return otherwise;

    auto requestDirectives = parseCacheControlDirectives(request.httpHeaderFields());
    if (requestDirectives.noStore)
        return Use::No;
    if (requestDirectives.noCache)
        return otherwise;
    auto responseDirectives = parseCacheControlDirectives(response.httpHeaderFields());
    if (responseDirectives.noCache)
        return otherwise;

    auto age = computeCurrentAge(response, entry.responseTime);
    if (requestDirectives.maxAge && age > *requestDirectives.maxAge)
        return otherwise;
    auto lifetime = computeFreshnessLifetimeForHTTPFamily(response, entry.responseTime);
    if (requestDirectives.minFresh)
        age += *requestDirectives.minFresh;
    if (age <= lifetime && entry.responseTime <= WallTime::now() + 1_min)
        return Use::Yes;
    return otherwise;
}

void makeConditional(ResourceRequest& request, const Entry& entry)
{
    auto response = entry.response();
    if (auto eTag = response.httpHeaderField(HTTPHeaderName::ETag); !eTag.isEmpty())
        request.setHTTPHeaderField(HTTPHeaderName::IfNoneMatch, eTag);
    if (auto lastModified = response.httpHeaderField(HTTPHeaderName::LastModified); !lastModified.isEmpty())
        request.setHTTPHeaderField(HTTPHeaderName::IfModifiedSince, lastModified);
}

static void setHeaders(Entry& entry, const ResourceResponse& response)
{
    entry.headers.clear();
    for (auto& header : response.httpHeaderFields()) {
        if (equalLettersIgnoringASCIICase(header.key, "set-cookie"_s) || equalLettersIgnoringASCIICase(header.key, "set-cookie2"_s))
            continue;
        entry.headers.append({ header.key, header.value });
    }
}

void updateHeaders(Entry& entry, const ResourceResponse& validatingResponse)
{
    auto response = entry.response();
    updateResponseHeadersAfterRevalidation(response, validatingResponse);
    setHeaders(entry, response);
    entry.responseTime = WallTime::now();
}

std::unique_ptr<Entry> createEntry(const String& key, const ResourceRequest& request, const ResourceResponse& response)
{
    auto statusCode = response.httpStatusCode();
    bool isRedirection = statusCode == 301 || statusCode == 308;
    if (key.isEmpty() || (statusCode != 200 && !isRedirection))
        return nullptr;
    bool isScript = MIMETypeRegistry::isSupportedJavaScriptMIMEType(response.mimeType());
    if (response.expectedContentLength() > static_cast<long long>(isScript ? maximumScriptSize : maximumBodySize))
        return nullptr;
    if (response.mimeType().startsWithIgnoringASCIICase("video/"_s) || response.mimeType().startsWithIgnoringASCIICase("audio/"_s)
        || response.mimeType().startsWithIgnoringASCIICase("multipart/"_s) || equalLettersIgnoringASCIICase(response.mimeType(), "text/event-stream"_s))
        return nullptr;
    if (parseCacheControlDirectives(response.httpHeaderFields()).noStore || parseCacheControlDirectives(request.httpHeaderFields()).noStore)
        return nullptr;

    auto now = WallTime::now();
    bool isPage = request.requester() == ResourceRequestRequester::Main && !isRedirection;
    if (!isPage && computeFreshnessLifetimeForHTTPFamily(response, now) <= 0_s
        && !response.httpHeaderFields().contains(HTTPHeaderName::ETag) && !response.httpHeaderFields().contains(HTTPHeaderName::LastModified))
        return nullptr;

    auto entry = makeUnique<Entry>();
    for (auto headerName : StringView(response.httpHeaderField(HTTPHeaderName::Vary)).split(',')) {
        auto trimmedName = headerName.trim(isASCIIWhitespace<char16_t>).convertToASCIILowercase();
        if (trimmedName == "*"_s)
            return nullptr;
        if (trimmedName.isEmpty() || trimmedName == "accept-encoding"_s)
            continue;
        auto digest = digestForVary(request, trimmedName);
        entry->varyingHeaders.append({ WTF::move(trimmedName), WTF::move(digest) });
    }
    entry->key = key;
    entry->url = response.url().string();
    entry->statusCode = statusCode;
    entry->statusText = response.httpStatusText();
    entry->httpVersion = response.httpVersion();
    setHeaders(*entry, response);
    entry->responseTime = now;
    entry->isScript = isScript;
    return entry;
}

void store(std::unique_ptr<Entry>&& entry)
{
    ASSERT(isMainThread());
    size_t size = entry->body ? entry->body->size() : 0;
    auto& pendingSize = entry->isScript ? s_pendingScriptSize : s_pendingSize;
    if (!isEnabled() || size > maximumFileBodySize || pendingSize + size > (entry->isScript ? s_maximumPendingScriptSize : s_maximumPendingSize))
        return;
    pendingSize += size;
    writeQueue().dispatch([entry = entry->isolatedCopy(), size, &pendingSize, generation = s_generation.load()] {
        if (generation == s_generation) {
            WTF::Persistence::Encoder encoder;
            encoder << entry->key;
            encoder << entry->url;
            encoder << entry->statusCode;
            encoder << entry->statusText;
            encoder << entry->httpVersion;
            encoder << entry->headers;
            encoder << entry->varyingHeaders;
            encoder << entry->responseTime;
            encoder.encodeChecksum();
            if (encoder.span().size() <= maximumMetadataSize) {
                Vector<std::span<const uint8_t>> body;
                if (size) {
                    protect(entry->body)->forEachSegment([&](std::span<const uint8_t> part) {
                        body.constructAndAppend(part);
                    });
                }
                auto name = nameForKey(entry->key);
                if (writeFile(name, responseMagic, encoder.span(), body.span()) && size >= smallestBodyToMap && isEnabled()) {
                    auto file = FileSystem::openFile(pathFor(name), FileSystem::FileOpenMode::Read);
                    if (file && file.size() == sizeof(Header) + encoder.span().size() + size) {
                        if (RefPtr mapped = mapBody(file, size)) {
                            callOnMainThread([url = entry->url.isolatedCopy(), mapped = mapped.releaseNonNull()]() mutable {
                                didMapResponseBody(url, WTF::move(mapped));
                            });
                        }
                    }
                }
            }
        }
        pendingSize -= size;
    });
}

void remove(const String& key)
{
    if (!s_isInitialized)
        return;
    auto name = nameForKey(key);
    if (!isKnownToBeMissing(name))
        removeData(name);
}

void clearForHost(const String& host)
{
    if (!s_isInitialized || host.isEmpty())
        return;
    ++s_generation;
    writeQueue().dispatch([host = host.isolatedCopy()] {
        for (auto& fileName : FileSystem::listDirectory(directory())) {
            auto name = nameFromFileName(fileName);
            if (!name)
                continue;
            bool isOfHost = false;
            {
                auto file = FileSystem::openFile(pathFor(*name), FileSystem::FileOpenMode::Read);
                auto header = readHeader(file, responseMagic);
                if (!header || !header->metadataSize)
                    continue;
                Vector<uint8_t> metadata(header->metadataSize);
                if (file.read(metadata.mutableSpan()) != metadata.size())
                    continue;
                WTF::Persistence::Decoder decoder { metadata.span() };
                std::optional<String> key, url;
                decoder >> key;
                decoder >> url;
                isOfHost = url && URL { *url }.host() == host;
            }
            if (isOfHost)
                forget(*name);
        }
    });
}

uint64_t nameForData(const String& url, unsigned hash, unsigned length)
{
    return nameForKey(makeString("script "_s, hash, ' ', length, ' ', url));
}

bool retrieveData(uint64_t name, NOESCAPE const Function<std::span<uint8_t>(size_t)>& allocate)
{
    if (!isEnabled() || isKnownToBeMissing(name))
        return false;
    auto file = FileSystem::openFile(pathFor(name), FileSystem::FileOpenMode::Read);
    auto size = file ? file.size() : std::nullopt;
    if (!size || *size <= sizeof(Header) || *size > maximumFileBodySize + sizeof(Header))
        return false;
    auto body = allocate(static_cast<size_t>(*size - sizeof(Header)));
    Header header;
    if (file.read(body) != body.size() || file.read(asMutableByteSpan(header)) != sizeof(header) || !isValidData(header, body))
        return false;
    didUse(name);
    return true;
}

std::optional<FileSystem::MappedFileData> mapData(uint64_t name)
{
    if (!isEnabled() || isKnownToBeMissing(name))
        return std::nullopt;
    auto file = FileSystem::openFile(pathFor(name), FileSystem::FileOpenMode::Read);
    if (!file)
        return std::nullopt;
    auto mapped = file.map(FileSystem::MappedFileMode::Private, FileSystem::FileOpenMode::Read);
    if (!mapped || mapped->size() <= sizeof(Header))
        return std::nullopt;
    auto span = std::as_const(*mapped).span();
    Header header;
    memcpySpan(asMutableByteSpan(header), span.last(sizeof(header)));
    if (!isValidData(header, span.first(span.size() - sizeof(header))))
        return std::nullopt;
    didUse(name);
    return mapped;
}

std::optional<FileSystem::MappedFileData> storeAndMapData(uint64_t name, std::span<const uint8_t> data)
{
    if (!isEnabled() || data.empty() || data.size() > maximumFileBodySize)
        return std::nullopt;
    if (!writeFile(name, dataMagic, { }, singleElementSpan(data)))
        return std::nullopt;
    return mapData(name);
}

void storeData(uint64_t name, Vector<uint8_t>&& data)
{
    size_t size = data.size();
    if (!isEnabled() || !size || size > maximumFileBodySize || s_pendingDataSize + size > s_maximumPendingSize)
        return;
    s_pendingDataSize += size;
    writeQueue().dispatch([name, data = WTF::move(data), size, generation = s_generation.load()] {
        if (generation == s_generation) {
            auto body = data.span();
            writeFile(name, dataMagic, { }, singleElementSpan(body));
        }
        s_pendingDataSize -= size;
    });
}

void removeData(uint64_t name)
{
    if (!s_isInitialized)
        return;
    writeQueue().dispatch([name] {
        forget(name);
    });
}

}

#endif
