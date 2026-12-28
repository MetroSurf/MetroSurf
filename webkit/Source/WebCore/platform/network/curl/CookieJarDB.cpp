/*
 * Copyright (C) 2018 Sony Interactive Entertainment Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS BE LIABLE FOR ANY
 * DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
 * ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "CookieJarDB.h"
#include "CookieJar.h"

#include "CookieUtil.h"
#include "CookieWatcher.h"
#include "Logging.h"
#include "PublicSuffixStore.h"
#include "RegistrableDomain.h"
#include "SQLiteFileSystem.h"
#include <wtf/DateMath.h>
#include <wtf/FileHandle.h>
#include <wtf/FileSystem.h>
#include <wtf/MonotonicTime.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RefCounted.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/URL.h>
#include <wtf/Vector.h>
#include <wtf/WallTime.h>
#include <wtf/text/MakeString.h>

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(CookieJarDB);

// At least 50 cookies per domain (RFC6265 6.1. Limits)
#define MAX_COOKIE_PER_DOMAIN 80

#define CREATE_COOKIE_TABLE_SQL \
    "CREATE TABLE IF NOT EXISTS Cookie ("\
    "  name TEXT NOT NULL,"\
    "  value TEXT,"\
    "  domain TEXT NOT NULL,"\
    "  path TEXT NOT NULL,"\
    "  expires INTEGER NOT NULL,"\
    "  size INTEGER NOT NULL,"\
    "  session INTEGER NOT NULL,"\
    "  httponly INTEGER NOT NULL DEFAULT 0,"\
    "  secure INTEGER NOT NULL DEFAULT 0,"\
    "  lastupdated INTEGER NOT NULL DEFAULT CURRENT_TIMESTAMP, "\
    "  samesite INTEGER NOT NULL DEFAULT 0, "\
    "  UNIQUE(name, domain, path));"_s
#define CREATE_DOMAIN_INDEX_SQL \
    "CREATE INDEX IF NOT EXISTS domain_index ON Cookie(domain);"_s
#define CREATE_PATH_INDEX_SQL \
    "CREATE INDEX IF NOT EXISTS path_index ON Cookie(path);"_s
#define SELECT_ALL_DOMAINS_SQL \
    "SELECT DISTINCT domain FROM Cookie;"_s
#define SELECT_COOKIES_OF_SITE_SQL \
    "SELECT name, value, domain, path, expires, httponly, secure, session, samesite FROM Cookie "\
    "WHERE (domain = ?1) OR (substr(domain, -length(?2)) = ?2) "\
    "ORDER BY length(path) DESC, lastupdated, rowid;"_s
#define CHECK_EXISTS_HTTPONLY_COOKIE_SQL \
    "SELECT name FROM Cookie WHERE (name = ?) AND (domain = ?) AND (path = ?) AND (httponly = 1);"_s
#define SET_COOKIE_SQL \
    "INSERT OR REPLACE INTO Cookie (name, value, domain, path, expires, size, session, httponly, secure, samesite) "\
    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);"_s
#define FIND_SECURE_COOKIE_SQL \
    "SELECT domain, path FROM Cookie WHERE (name = ?) AND (secure = 1);"_s
#define DELETE_COOKIE_BY_NAME_DOMAIN_PATH_SQL \
    "DELETE FROM Cookie WHERE name = ? AND domain = ? AND path = ?;"_s
#define DELETE_COOKIE_BY_NAME_DOMAIN_SQL \
    "DELETE FROM Cookie WHERE name = ? AND domain = ?;"_s
#define DELETE_ALL_SESSION_COOKIE_SQL \
    "DELETE FROM Cookie WHERE session = 1;"_s
#define DELETE_COOKIES_BY_DOMAIN_SQL \
    "DELETE FROM Cookie WHERE domain = ? ;"_s
#define DELETE_COOKIES_BY_DOMAIN_EXCEPT_HTTP_ONLY_SQL \
    "DELETE FROM Cookie WHERE (domain = ?) AND (httponly = 0);"_s
#define DELETE_ALL_COOKIE_SQL \
    "DELETE FROM Cookie;"_s


// If the database schema is updated:
// - Increment schemaVersion
// - Add upgrade logic in verifySchemaVersion to migrate databases from the previous schema version
static constexpr int schemaVersion = 1;


class CookieJarDB::SiteCookies : public RefCounted<SiteCookies> {
public:
    static Ref<SiteCookies> create(const String& name, bool hasSubdomains) { return adoptRef(*new SiteCookies(name, hasSubdomains)); }

    bool isSubdomain(const String& domain) const
    {
        return hasSubdomains && domain.length() > name.length() && domain.endsWith(name) && domain[domain.length() - name.length() - 1] == '.';
    }

    void append(Cookie&& cookie)
    {
        size += sizeof(Cookie) + cookie.name.sizeInBytes() + cookie.value.sizeInBytes() + cookie.domain.sizeInBytes() + cookie.path.sizeInBytes();
        cookies.append(WTF::move(cookie));
    }

    const String name;
    const bool hasSubdomains;
    Vector<Cookie> cookies;
    size_t size { sizeof(SiteCookies) };

private:
    SiteCookies(const String& name, bool hasSubdomains)
        : name(name)
        , hasSubdomains(hasSubdomains)
    {
    }
};

static Vector<CookieJarDB*>& allCookieDatabases()
{
    static NeverDestroyed<Vector<CookieJarDB*>> databases;
    return databases;
}

void CookieJarDB::releaseMemory()
{
    for (auto* database : allCookieDatabases())
        database->m_sites.clear();
}

CookieJarDB::CookieJarDB(const String& databasePath)
    : m_databasePath(databasePath)
{
    allCookieDatabases().append(this);
}

CookieJarDB::~CookieJarDB()
{
    allCookieDatabases().removeFirst(this);
    closeDatabase();
    m_database.setDidBeginCheckedPtrDeletion();
}

void CookieJarDB::open()
{
    if (!m_database.isOpen()) {
        checkDatabaseCorruptionAndRemoveIfNeeded();
        openDatabase();
    }
}

bool CookieJarDB::openDatabase()
{
    if (m_database.isOpen())
        return true;

    bool existsDatabaseFile = false;
    if (!isOnMemory())
        existsDatabaseFile = SQLiteFileSystem::ensureDatabaseFileExists(m_databasePath, false);

    if (existsDatabaseFile) {
        if (m_database.open(m_databasePath)) {
            if (checkDatabaseValidity()) {
                if (!m_keepSessionCookies)
                    executeSQLStatement(m_database.prepareStatement(DELETE_ALL_SESSION_COOKIE_SQL));
            } else {
                // delete database and try to re-create again
                LOG_ERROR("Cookie database validity check failed, attempting to recreate the database");
                m_database.close();
                deleteAllDatabaseFiles();
                existsDatabaseFile = false;
            }
        } else {
            LOG_ERROR("Failed to open cookie database: %s, attempting to recreate the database", m_databasePath.utf8().data());
            deleteAllDatabaseFiles();
            existsDatabaseFile = false;
        }
    }

    if (!existsDatabaseFile) {
        if (!isOnMemory() && !FileSystem::makeAllDirectories(FileSystem::parentPath(m_databasePath)))
            LOG_ERROR("Unable to create the Cookie Database path %s", m_databasePath.utf8().data());

        m_database.open(m_databasePath);
    }

    if (!m_database.isOpen())
        return false;

    if (!isOnMemory() && !m_database.turnOnIncrementalAutoVacuum())
        LOG_ERROR("Unable to turn on incremental auto-vacuum (%d %s)", m_database.lastError(), m_database.lastErrorMsg());

    verifySchemaVersion();

    if (!existsDatabaseFile || !m_database.tableExists("Cookie"_s)) {
        bool ok = executeSQLStatement(m_database.prepareStatement(CREATE_COOKIE_TABLE_SQL))
            && executeSQLStatement(m_database.prepareStatement(CREATE_DOMAIN_INDEX_SQL))
            && executeSQLStatement(m_database.prepareStatement(CREATE_PATH_INDEX_SQL));

        if (!ok) {
            // give up create database at this time (all cookies on request/response are ignored)
            m_database.close();
            deleteAllDatabaseFiles();
            return false;
        }
    }

    m_database.setSynchronous(SQLiteDatabase::SyncNormal);
    if (auto statement = m_database.prepareStatementSlow("PRAGMA locking_mode=EXCLUSIVE"_s))
        statement->step();

    // create prepared statements
    createPrepareStatement(SET_COOKIE_SQL);
    createPrepareStatement(SELECT_COOKIES_OF_SITE_SQL);
    createPrepareStatement(FIND_SECURE_COOKIE_SQL);
    createPrepareStatement(CHECK_EXISTS_HTTPONLY_COOKIE_SQL);
    createPrepareStatement(DELETE_COOKIE_BY_NAME_DOMAIN_PATH_SQL);
    createPrepareStatement(DELETE_COOKIE_BY_NAME_DOMAIN_SQL);
    createPrepareStatement(DELETE_COOKIES_BY_DOMAIN_SQL);
    createPrepareStatement(DELETE_COOKIES_BY_DOMAIN_EXCEPT_HTTP_ONLY_SQL);

    return true;
}

void CookieJarDB::closeDatabase()
{
    m_sites.clear();
    if (m_database.isOpen()) {
        m_statements.clear();
        m_database.close();
    }
}

void CookieJarDB::verifySchemaVersion()
{
    if (isOnMemory())
        return;

    auto statement = m_database.prepareStatement("PRAGMA user_version"_s);
    int version = statement ? statement->columnInt(0) : 0;
    if (version == schemaVersion) {
        if (m_database.tableExists("Cookie"_s) && !m_database.prepareStatement("SELECT samesite FROM Cookie LIMIT 0"_s))
            executeSQLStatement(m_database.prepareStatement("ALTER TABLE Cookie ADD COLUMN samesite INTEGER NOT NULL DEFAULT 0"_s));
        return;
    }

    switch (version) {
        // Placeholder for schema version upgrade logic
        // Ensure cases fall through to the next version's upgrade logic

    case 0:
        deleteAllTables();
        break;
    default:
        // This case can be reached when downgrading versions
        LOG_ERROR("Unknown cookie database version: %d", version);
        deleteAllTables();
        break;
    }

    // Update version
    executeSQLStatement(m_database.prepareStatementSlow(makeString("PRAGMA user_version="_s, schemaVersion)));
}

void CookieJarDB::deleteAllTables()
{
    if (!m_database.isOpen())
        return;

    m_sites.clear();
    m_database.clearAllTables();
}

String CookieJarDB::getCorruptionMarkerPath() const
{
    ASSERT(!isOnMemory());

    return makeString(m_databasePath, "-corrupted"_s);
}

void CookieJarDB::flagDatabaseCorruption()
{
    if (isOnMemory())
        return;

    auto handle = FileSystem::openFile(getCorruptionMarkerPath(), FileSystem::FileOpenMode::Truncate);
}

bool CookieJarDB::checkDatabaseCorruptionAndRemoveIfNeeded()
{
    if (!isOnMemory() && FileSystem::fileExists(getCorruptionMarkerPath())) {
        LOG_ERROR("Detected cookie database corruption, attempting to recreate the database");
        deleteAllDatabaseFiles();
        return true;
    }

    return false;
}

bool CookieJarDB::checkSQLiteReturnCode(int code)
{
    if (!m_detectedDatabaseCorruption) {
        switch (code) {
        case SQLITE_CORRUPT:
        case SQLITE_SCHEMA:
        case SQLITE_FORMAT:
        case SQLITE_NOTADB:
            flagDatabaseCorruption();
            m_detectedDatabaseCorruption = true;
        }
    }
    return code == SQLITE_OK || code == SQLITE_DONE || code == SQLITE_ROW;
}

bool CookieJarDB::checkDatabaseValidity()
{
    ASSERT(m_database.isOpen());

    if (!m_database.tableExists("Cookie"_s))
        return false;

    auto integrity = m_database.prepareStatement("PRAGMA quick_check;"_s);
    if (!integrity) {
        LOG_ERROR("Failed to execute database integrity check");
        return false;
    }

    int resultCode = integrity->step();
    if (resultCode != SQLITE_ROW) {
        LOG_ERROR("Integrity quick_check step returned %d", resultCode);
        return false;
    }

    int columns = integrity->columnCount();
    if (columns != 1) {
        LOG_ERROR("Received %i columns performing integrity check, should be 1", columns);
        return false;
    }

    String resultText = integrity->columnText(0);

    if (resultText != "ok"_s) {
        LOG_ERROR("Cookie database integrity check failed - %s", resultText.ascii().data());
        return false;
    }

    return true;
}

void CookieJarDB::deleteAllDatabaseFiles()
{
    closeDatabase();
    if (isOnMemory())
        return;

    FileSystem::deleteFile(m_databasePath);
    FileSystem::deleteFile(getCorruptionMarkerPath());
    FileSystem::deleteFile(makeString(m_databasePath, "-shm"_s));
    FileSystem::deleteFile(makeString(m_databasePath, "-wal"_s));
}

bool CookieJarDB::isEnabled() const
{
    if (m_databasePath.isEmpty())
        return false;

    return (m_acceptPolicy == CookieAcceptPolicy::Always || m_acceptPolicy == CookieAcceptPolicy::OnlyFromMainDocumentDomain || m_acceptPolicy == CookieAcceptPolicy::ExclusivelyFromMainDocumentDomain);
}

bool CookieJarDB::checkCookieAcceptPolicy(const URL& firstParty, const URL& url)
{
    if (m_acceptPolicy == CookieAcceptPolicy::Always)
        return true;

    // See https://bugs.webkit.org/show_bug.cgi?id=193458#c0
    if (m_acceptPolicy != CookieAcceptPolicy::OnlyFromMainDocumentDomain && m_acceptPolicy != CookieAcceptPolicy::ExclusivelyFromMainDocumentDomain)
        return false;

    if (firstParty.host() == url.host())
        return true;

    if (RegistrableDomain(firstParty).matches(url))
        return true;

    // third-party resources can read or write cookies if they have pre-existing cookies.
    if (m_acceptPolicy == CookieAcceptPolicy::OnlyFromMainDocumentDomain && hasCookies(url))
        return true;

    return false;
}

bool CookieJarDB::hasCookies(const URL& url)
{
    String host = url.host().convertToASCIILowercase();
    if (host.isEmpty())
        return false;

    if (PublicSuffixStore::singleton().isPublicSuffix(host))
        return false;

    RefPtr site = cookiesOfSite(host, url);
    return site && !site->cookies.isEmpty();
}

static Cookie::SameSitePolicy sameSiteFromColumn(int value)
{
    if (value == static_cast<int>(Cookie::SameSitePolicy::Lax))
        return Cookie::SameSitePolicy::Lax;
    if (value == static_cast<int>(Cookie::SameSitePolicy::Strict))
        return Cookie::SameSitePolicy::Strict;
    return Cookie::SameSitePolicy::None;
}

RefPtr<CookieJarDB::SiteCookies> CookieJarDB::cookiesOfSite(const String& host, const URL& url)
{
    static constexpr size_t maximumSites = 64;
    static constexpr size_t maximumSize = 512 * KB;

    RegistrableDomain registrableDomain { url };
    bool hasSubdomains = !CookieUtil::isIPAddress(host) && host.contains('.') && !registrableDomain.isEmpty();
    const String& name = hasSubdomains ? registrableDomain.string() : host;

    auto index = m_sites.findIf([&](auto& site) { return site->hasSubdomains == hasSubdomains && site->name == name; });
    if (index != notFound) {
        Ref site = m_sites[index];
        if (index + 1 != m_sites.size()) {
            m_sites.removeAt(index);
            m_sites.append(site);
        }
        return site;
    }

    auto& statement = preparedStatement(SELECT_COOKIES_OF_SITE_SQL);
    statement.bindText(1, name);
    if (hasSubdomains)
        statement.bindText(2, makeString('.', name));
    else
        statement.bindNull(2);

    Ref site = SiteCookies::create(name, hasSubdomains);
    int result;
    while ((result = statement.step()) == SQLITE_ROW) {
        Cookie cookie;
        cookie.name = statement.columnText(0);
        cookie.value = statement.columnText(1);
        cookie.domain = statement.columnText(2);
        cookie.path = statement.columnText(3);
        if (auto expires = statement.columnInt64(4))
            cookie.expires = expires;
        cookie.httpOnly = statement.columnInt(5) == 1;
        cookie.secure = statement.columnInt(6) == 1;
        cookie.session = statement.columnInt(7) == 1;
        cookie.sameSite = sameSiteFromColumn(statement.columnInt(8));
        site->append(WTF::move(cookie));
    }
    if (result != SQLITE_DONE)
        return site;

    size_t size = site->size;
    for (auto& other : m_sites)
        size += other->size;
    while (!m_sites.isEmpty() && (size > maximumSize || m_sites.size() >= maximumSites)) {
        size -= m_sites.first()->size;
        m_sites.removeAt(0);
    }
    if (size <= maximumSize)
        m_sites.append(site);
    return site;
}

void CookieJarDB::forgetSitesWith(const String& domain)
{
    m_sites.removeAllMatching([&](auto& site) { return site->name == domain || site->isSubdomain(domain); });
}

std::optional<Vector<Cookie>> CookieJarDB::searchCookies(const URL& firstParty, const URL& requestUrl, const std::optional<bool>& httpOnly, const std::optional<bool>& secure, const std::optional<bool>& session)
{
    if (!isEnabled() || !m_database.isOpen())
        return std::nullopt;

    String requestHost = requestUrl.host().convertToASCIILowercase();
    if (requestHost.isEmpty())
        return std::nullopt;

    if (!checkCookieAcceptPolicy(firstParty, requestUrl))
        return std::nullopt;

    String requestPath = requestUrl.path().toString();
    if (requestPath.isEmpty())
        requestPath = "/"_s;

    RefPtr site = cookiesOfSite(requestHost, requestUrl);
    if (!site)
        return std::nullopt;

    double now = std::floor(WallTime::now().secondsSinceEpoch().milliseconds());
    Vector<Cookie> results;

    for (auto& cookie : site->cookies) {
        if (results.size() > MAX_COOKIE_PER_DOMAIN)
            break;

        if ((!cookie.session && cookie.expires.value_or(0) < now)
            || (httpOnly && cookie.httpOnly != *httpOnly)
            || (secure && cookie.secure != *secure)
            || (session && cookie.session != *session)
            || (cookie.domain != requestHost && !site->isSubdomain(cookie.domain)))
            continue;

        String cookieDomain = cookie.domain.convertToASCIILowercase();
        if (!CookieUtil::domainMatch(cookieDomain, requestHost))
            continue;

        // https://tools.ietf.org/html/rfc6265#section-5.1.4 "Paths and Path-Match"
        bool isPathMatched = cookie.path == requestPath
            || (requestPath.startsWith(cookie.path) && cookie.path.endsWith('/'))
            || (requestPath.startsWith(cookie.path) && (requestPath.codeUnitAt(cookie.path.length()) == '/'));

        if (!isPathMatched)
            continue;

        results.append(cookie);
        results.last().domain = WTF::move(cookieDomain);
    }

    return results;
}

Vector<Cookie> CookieJarDB::getAllCookies()
{
    Vector<Cookie> result;
    if (!isEnabled() || !m_database.isOpen())
        return result;

    auto pstmt = m_database.prepareStatement("SELECT name, value, domain, path, expires, httponly, secure, session, samesite FROM Cookie"_s);
    if (!pstmt)
        return result;

    while (pstmt->step() == SQLITE_ROW) {
        Cookie cookie;
        cookie.name = pstmt->columnText(0);
        cookie.value = pstmt->columnText(1);
        cookie.domain = pstmt->columnText(2).convertToASCIILowercase();
        cookie.path = pstmt->columnText(3);
        double cookieExpires = (double)pstmt->columnInt64(4);
        if (cookieExpires)
            cookie.expires = cookieExpires;
        cookie.httpOnly = (pstmt->columnInt(5) == 1);
        cookie.secure = (pstmt->columnInt(6) == 1);
        cookie.session = (pstmt->columnInt(7) == 1);
        cookie.sameSite = sameSiteFromColumn(pstmt->columnInt(8));
        result.append(WTF::move(cookie));
    }
    return result;
}

bool CookieJarDB::hasHttpOnlyCookie(const String& name, const String& domain, const String& path)
{
    auto& statement = preparedStatement(CHECK_EXISTS_HTTPONLY_COOKIE_SQL);

    statement.bindText(1, name);
    statement.bindText(2, domain);
    statement.bindText(3, path);

    return statement.step() == SQLITE_ROW;
}

static bool checkSecureCookie(const Cookie& cookie)
{
    if (cookie.name.startsWith("__Secure-"_s) && !cookie.secure)
        return false;

    // Cookies for __Host must have the Secure attribute, path explicitly set to "/", and no domain attribute
    if (cookie.name.startsWith("__Host-"_s) && (!cookie.secure || cookie.path != "/"_s || !cookie.domain.isEmpty()))
        return false;

    return true;
}

bool CookieJarDB::hidesSecureCookie(const Cookie& cookie)
{
    auto& statement = preparedStatement(FIND_SECURE_COOKIE_SQL);
    statement.bindText(1, cookie.name);
    while (statement.step() == SQLITE_ROW) {
        auto domain = statement.columnText(0).convertToASCIILowercase();
        auto path = statement.columnText(1);
        auto host = [](const String& domain) { return domain.startsWith('.') ? domain.substring(1) : domain; };
        bool isDomainMatched = CookieUtil::domainMatch(domain, host(cookie.domain)) || CookieUtil::domainMatch(cookie.domain, host(domain));
        if (isDomainMatched && (cookie.path == path || (cookie.path.startsWith(path) && (path.endsWith('/') || cookie.path[path.length()] == '/'))))
            return true;
    }
    return false;
}

bool CookieJarDB::canAcceptCookie(const Cookie& cookie, const URL& firstParty, const URL& url, CookieJarDB::Source source)
{
    if (PublicSuffixStore::singleton().isPublicSuffix(cookie.domain))
        return false;

    bool fromJavaScript = source == CookieJarDB::Source::Script;
    if (fromJavaScript && (cookie.httpOnly || hasHttpOnlyCookie(cookie.name, cookie.domain, cookie.path)))
        return false;

    if (!CookieUtil::domainMatch(cookie.domain, url.host().convertToASCIILowercase()))
        return false;

    if (!checkCookieAcceptPolicy(firstParty, url))
        return false;

    if (!url.protocolIs("https"_s) && !url.protocolIs("wss"_s) && (cookie.secure || hidesSecureCookie(cookie)))
        return false;

    if (cookie.sameSite != Cookie::SameSitePolicy::None && !firstParty.isEmpty() && RegistrableDomain { firstParty } != RegistrableDomain { url })
        return false;

    return true;
}

#if defined(METROSURF)
static CookieWatcher s_watcher;

void setCookieWatcher(CookieWatcher watcher)
{
    s_watcher = watcher;
}
#endif

bool CookieJarDB::setCookie(const Cookie& cookie)
{
    auto expires = cookie.expires.value_or(0.0);
    static constexpr double maximumLifetime = 400.0 * 24 * 60 * 60 * msPerSecond;
    if (!cookie.session)
        expires = std::min(expires, WallTime::now().secondsSinceEpoch().milliseconds() + maximumLifetime);
    if (!cookie.session && WallTime::fromRawSeconds(expires / msPerSecond) <= WallTime::now())
        return deleteCookieInternal(cookie.name, cookie.domain, cookie.path);

    forgetSitesWith(cookie.domain);
    auto& statement = preparedStatement(SET_COOKIE_SQL);

    // FIXME: We should have some eviction policy when a domain goes over MAX_COOKIE_PER_DOMAIN
    statement.bindText(1, cookie.name);
    statement.bindText(2, cookie.value);
    statement.bindText(3, cookie.domain);
    statement.bindText(4, cookie.path);
    statement.bindInt64(5, cookie.session ? 0 : static_cast<int64_t>(expires));
    statement.bindInt(6, cookie.value.length());
    statement.bindInt(7, cookie.session ? 1 : 0);
    statement.bindInt(8, cookie.httpOnly ? 1 : 0);
    statement.bindInt(9, cookie.secure ? 1 : 0);
    statement.bindInt(10, static_cast<int>(cookie.sameSite));
    bool isSet = checkSQLiteReturnCode(statement.step());
#if defined(METROSURF)
    if (s_watcher && isSet)
        s_watcher(cookie, false);
#endif
    return isSet;
}

bool CookieJarDB::setCookie(const URL& firstParty, const URL& url, const String& body, CookieJarDB::Source source, std::optional<Seconds> cappedLifetime)
{
    if (!isEnabled() || !m_database.isOpen())
        return false;

    if (url.isEmpty() || body.isEmpty())
        return false;

    auto cookie = CookieUtil::parseCookieHeader(body);
    if (!cookie || (cookie->name.isEmpty() && cookie->value.isEmpty()))
        return false;

    if (!checkSecureCookie(*cookie))
        return false;

    if (cookie->domain.isEmpty())
        cookie->domain = url.host().convertToASCIILowercase();

    if (cookie->path.isEmpty())
        cookie->path = CookieUtil::defaultPathForURL(url);

    if (!canAcceptCookie(*cookie, firstParty, url, source))
        return false;

    if (cappedLifetime && cookie->expires) {
        ASSERT(*cappedLifetime >= 0_s);
        auto cappedExpires = WallTime::now() + *cappedLifetime;
        if (cappedExpires < WallTime::fromRawSeconds(*cookie->expires / msPerSecond))
            cookie->expires = cappedExpires.secondsSinceEpoch().milliseconds();
    }

    return setCookie(*cookie);
}

HashSet<String> CookieJarDB::allDomains()
{
    auto statement = m_database.prepareStatement(SELECT_ALL_DOMAINS_SQL);
    if (!statement)
        return { };

    HashSet<String> domains;
    while (statement->step() == SQLITE_ROW) {
        auto domain = statement->columnText(0);
        domains.add(domain);
    }
    return domains;
}

bool CookieJarDB::deleteCookie(const String& url, const String& name)
{
    if (!isEnabled() || !m_database.isOpen())
        return false;

    String urlCopied = String(url);
    if (urlCopied.startsWith('.'))
        urlCopied = urlCopied.substring(1);

    URL urlObj({ }, urlCopied);
    if (urlObj.isValid()) {
        String hostStr(urlObj.host().toString());
        String pathStr(urlObj.path().toString());
        return deleteCookieInternal(name, hostStr, pathStr);
    }

    return false;
}

bool CookieJarDB::deleteCookieInternal(const String& name, const String& domain, const String& path)
{
    forgetSitesWith(domain);
    auto& statement = preparedStatement(path.isEmpty() ? DELETE_COOKIE_BY_NAME_DOMAIN_SQL : DELETE_COOKIE_BY_NAME_DOMAIN_PATH_SQL);
    statement.bindText(1, name);
    statement.bindText(2, domain);
    if (!path.isEmpty())
        statement.bindText(3, path);
    bool isDone = checkSQLiteReturnCode(statement.step());
#if defined(METROSURF)
    if (s_watcher && isDone && m_database.lastChanges() > 0) {
        Cookie cookie;
        cookie.name = name;
        cookie.domain = domain;
        cookie.path = path;
        s_watcher(cookie, true);
    }
#endif
    return isDone;
}

bool CookieJarDB::deleteCookies(const String&)
{
    // NOT IMPLEMENTED
    // TODO: this function will be called if application calls WKCookieManagerDeleteCookiesForHostname() in WKCookieManager.h.
    return false;
}

bool CookieJarDB::deleteCookiesForHostname(const String& hostname, IncludeHttpOnlyCookies includeHttpOnlyCookies)
{
    forgetSitesWith(hostname);
    auto& statement = preparedStatement(includeHttpOnlyCookies == IncludeHttpOnlyCookies::Yes ? DELETE_COOKIES_BY_DOMAIN_SQL : DELETE_COOKIES_BY_DOMAIN_EXCEPT_HTTP_ONLY_SQL);
    statement.bindText(1, hostname);
    return checkSQLiteReturnCode(statement.step());
}

bool CookieJarDB::deleteAllCookies()
{
    if (!isEnabled() || !m_database.isOpen())
        return false;

    m_sites.clear();
    return executeSQLStatement(m_database.prepareStatement(DELETE_ALL_COOKIE_SQL));
}

void CookieJarDB::createPrepareStatement(ASCIILiteral sql)
{
    auto statement = m_database.prepareStatement(sql);
    ASSERT(statement);
    m_statements.add(sql, WTF::move(statement));
}

SQLiteStatement& CookieJarDB::preparedStatement(const String& sql)
{
    const auto& statement = m_statements.get(sql);
    ASSERT(statement);
    statement->reset();
    return *statement;
}

bool CookieJarDB::executeSQLStatement(std::unique_ptr<SQLiteStatement>&& statement)
{
    if (!statement && !checkSQLiteReturnCode(m_database.lastError())) {
        LOG_ERROR("Failed to prepare sql statement with error: %s", m_database.lastErrorMsg());
        return false;
    }

    int ret = statement->step();
    if (!checkSQLiteReturnCode(ret)) {
        LOG_ERROR("Failed to execute SQL error: %s", m_database.lastErrorMsg());
        return false;
    }

    return true;
}

} // namespace WebCore
