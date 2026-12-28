/*
    Copyright (C) 1998 Lars Knoll (knoll@mpi-hd.mpg.de)
    Copyright (C) 2001 Dirk Mueller (mueller@kde.org)
    Copyright (C) 2002 Waldo Bastian (bastian@kde.org)
    Copyright (C) 2006 Samuel Weinig (sam.weinig@gmail.com)
    Copyright (C) 2004-2025 Apple Inc. All rights reserved.

    This library is free software; you can redistribute it and/or
    modify it under the terms of the GNU Library General Public
    License as published by the Free Software Foundation; either
    version 2 of the License, or (at your option) any later version.

    This library is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    Library General Public License for more details.

    You should have received a copy of the GNU Library General Public License
    along with this library; see the file COPYING.LIB.  If not, write to
    the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
    Boston, MA 02110-1301, USA.

    This class provides all functionality needed for loading images, style sheets and html
    pages from the web. It has a memory cache for these objects.
*/

#include "config.h"
#include "CachedScript.h"

#include "ScriptCompiler.h"
#include "CachedResourceClient.h"
#include "CachedResourceRequest.h"
#include "MemoryCache.h"
#include "SharedBuffer.h"
#include "TextResourceDecoder.h"
#include <wtf/MainThread.h>
#include <wtf/text/ExternalStringImpl.h>

#if PLATFORM(MAC)
#include <wtf/cocoa/RuntimeApplicationChecksCocoa.h>
#endif

namespace WebCore {

#if defined(METROSURF)

static String sharedWithOtherThread(const String& text)
{
    auto release = [text = String { text }](ExternalStringImpl*, void*, unsigned) mutable {
        callOnMainThread([text = WTF::move(text)] { });
    };
    if (text.is8Bit())
        return Ref<StringImpl> { ExternalStringImpl::create(text.span8(), WTF::move(release)) };
    return Ref<StringImpl> { ExternalStringImpl::create(text.span16(), WTF::move(release)) };
}

String CachedScript::textForOtherThread(ShouldDecodeAsUTF8Only shouldDecodeAsUTF8Only)
{
    ASSERT(isMainThread());
    auto text = script(shouldDecodeAsUTF8Only);
    if (text.isEmpty())
        return emptyString();
    if (m_decodingState == DataAndDecodedStringHaveSameBytes) {
        return Ref<StringImpl> { ExternalStringImpl::create(text.span8(), [data = RefPtr { m_data }](ExternalStringImpl*, void*, unsigned) mutable {
            data = nullptr;
        }) };
    }
    return sharedWithOtherThread(m_script);
}

void CachedScript::replaceData(Ref<SharedBuffer>&& data)
{
    ASSERT(isMainThread());
    if (!isLoaded() || !m_data || m_data->size() != data->size() || *m_data != data.get())
        return;
    Locker locker { m_lock };
    m_data = WTF::move(data);
}

void CachedScript::replaceText(const String& text, unsigned hash)
{
    ASSERT(isMainThread());
    if (m_decodingState != DataAndDecodedStringHaveDifferentBytes || m_isTextOnDisk || m_scriptHash != hash
        || (m_script.isNull() ? m_wasForceDecodedAsUTF8 : m_script != text))
        return;
    {
        Locker locker { m_lock };
        m_script = text;
        m_isTextOnDisk = true;
    }
    setDecodedSize(0);
    stopDecodedDataDeletionTimer();
}

void didMapScriptText(const String& url, unsigned hash, FileSystem::MappedFileData&& mapped, unsigned length, bool is8Bit)
{
    Vector<CachedResourceHandle<CachedScript>, 1> scripts;
    MemoryCache::singleton().forEachResource([&](CachedResource& resource) {
        if (auto* script = dynamicDowncast<CachedScript>(resource); script && script->isLoaded() && script->response().url().string() == url)
            scripts.append(script);
    });
    if (scripts.isEmpty())
        return;
    auto bytes = std::as_const(mapped).span();
    auto unmap = [mapped = WTF::move(mapped)](ExternalStringImpl*, void*, unsigned) mutable {
        mapped = { };
    };
    String text { is8Bit
        ? Ref<StringImpl> { ExternalStringImpl::create(byteCast<Latin1Character>(bytes.first(length)), WTF::move(unmap)) }
        : Ref<StringImpl> { ExternalStringImpl::create(spanReinterpretCast<const char16_t>(bytes.first(length * sizeof(char16_t))), WTF::move(unmap)) } };
    for (auto& script : scripts)
        script->replaceText(text, hash);
}

void didMapResponseBody(const String& url, Ref<SharedBuffer>&& body)
{
    Vector<CachedResourceHandle<CachedScript>, 1> scripts;
    MemoryCache::singleton().forEachResource([&](CachedResource& resource) {
        if (resource.type() == CachedResource::Type::ImageResource) {
            if (resource.isLoaded() && !resource.errorOccurred() && resource.encodedSize() == body->size() && resource.response().url().string() == url)
                resource.tryReplaceEncodedData(body.get());
            return;
        }
        if (auto* script = dynamicDowncast<CachedScript>(resource); script && script->encodedSize() == body->size() && script->response().url().string() == url)
            scripts.append(script);
    });
    for (auto& script : scripts)
        script->replaceData(body.copyRef());
}
#endif

CachedScript::CachedScript(CachedResourceRequest&& request, PAL::SessionID sessionID, const CookieJar* cookieJar, ScriptTrackingPrivacyProtectionsEnabled requiresPrivacyProtections)
    : CachedResource(WTF::move(request), request.options().destination == FetchOptionsDestination::Json ? Type::JSON : Type::Script, sessionID, cookieJar)
    , m_requiresPrivacyProtections(requiresPrivacyProtections == ScriptTrackingPrivacyProtectionsEnabled::Yes)
    , m_decoder(TextResourceDecoder::create("text/javascript"_s, request.charset()))
{
}

CachedScript::~CachedScript() = default;

void CachedScript::setEncoding(const String& chs)
{
    protect(m_decoder)->setEncoding(chs, TextResourceDecoder::EncodingFromHTTPHeader);
}

ASCIILiteral CachedScript::encoding() const
{
    return m_decoder->encoding().name();
}

StringView CachedScript::script(ShouldDecodeAsUTF8Only shouldDecodeAsUTF8Only)
{
    if (!m_data)
        return emptyString();

    if (RefPtr data = m_data; !data->isContiguous())
        m_data = data->makeContiguous();

    Ref contiguousData = downcast<SharedBuffer>(*m_data);
    if (m_decodingState == NeverDecoded
        && PAL::TextEncoding(encoding()).isByteBasedEncoding()
        && contiguousData->size()
        && charactersAreAllASCII(contiguousData->span())) {

        {
            Locker locker { m_lock };
            m_decodingState = DataAndDecodedStringHaveSameBytes;
        }

        // If the encoded and decoded data are the same, there is no decoded data cost!
        setDecodedSize(0);
        stopDecodedDataDeletionTimer();

        m_scriptHash = StringHasher::computeHashAndMaskTop8Bits(contiguousData->span());
    }

    if (m_decodingState == DataAndDecodedStringHaveSameBytes)
        return { byteCast<Latin1Character>(contiguousData->span()) };

#if defined(METROSURF)
    if (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes && !m_wasForceDecodedAsUTF8 && !m_script.isNull() && m_decoder->encoding() == PAL::UTF8Encoding())
        m_wasForceDecodedAsUTF8 = true;
#endif
    bool shouldForceRedecoding = m_wasForceDecodedAsUTF8 != (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes);
    if (!m_script || shouldForceRedecoding) {
        ASSERT(contiguousData->span().size() == encodedSize());
        String result;
        if (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes) {
            Ref forceUTF8Decoder = TextResourceDecoder::create("text/javascript"_s, PAL::UTF8Encoding());
            forceUTF8Decoder->setAlwaysUseUTF8();
            result = forceUTF8Decoder->decodeAndFlush(contiguousData->span());
        } else
            result = protect(m_decoder)->decodeAndFlush(contiguousData->span());


        if (m_decodingState == NeverDecoded || shouldForceRedecoding)
            m_scriptHash = result.hash();
        ASSERT(!m_scriptHash || m_scriptHash == result.hash());

        {
            Locker locker { m_lock };
            m_script = WTF::move(result);
            m_decodingState = DataAndDecodedStringHaveDifferentBytes;
            m_wasForceDecodedAsUTF8 = shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes;
#if defined(METROSURF)
            m_isTextOnDisk = false;
#endif
        }
        setDecodedSize(m_script.sizeInBytes());
#if defined(METROSURF)
        if (isLoaded())
            phoneMapScriptText(sharedWithOtherThread(m_script), response().url().string().isolatedCopy());
#endif
    }

#if defined(METROSURF)
    if (m_isTextOnDisk)
        return m_script;
#endif
    restartDecodedDataDeletionTimer();
    return m_script;
}

JSC::CodeBlockHash CachedScript::codeBlockHashConcurrently(int startOffset, int endOffset, JSC::CodeSpecializationKind kind, ShouldDecodeAsUTF8Only shouldDecodeAsUTF8Only)
{
    Locker locker { m_lock };
    auto data = m_data;
    if (!data)
        return JSC::CodeBlockHash { emptyString(), emptyString(), kind };

    switch (m_decodingState) {
    case NeverDecoded: {
        // This is rare, but unfortunately, when running CodeBlockHash concurrently, CachedScript was not decoding the source code.
        // Thus, we need to decode them and need to compute. This is costly, but fine as CodeBlockHash is only used for debugging.
        if (!data->isContiguous())
            data = data->makeContiguous();
        Ref contiguousData = downcast<SharedBuffer>(*data);

        if (PAL::TextEncoding(encoding()).isByteBasedEncoding() && contiguousData->size() && charactersAreAllASCII(contiguousData->span())) {
            StringView entireSource { byteCast<Latin1Character>(contiguousData->span()) };
            return JSC::CodeBlockHash { entireSource.substring(startOffset, endOffset - startOffset), entireSource, kind };
        }

        String result;
        if (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes) {
            Ref forceUTF8Decoder = TextResourceDecoder::create("text/javascript"_s, PAL::UTF8Encoding());
            forceUTF8Decoder->setAlwaysUseUTF8();
            result = forceUTF8Decoder->decodeAndFlush(contiguousData->span());
        } else {
            auto decoder = TextResourceDecoder::create(m_decoder->contentType(), m_decoder->encoding(), m_decoder->usesEncodingDetector());
            result = decoder->decodeAndFlush(contiguousData->span());
        }

        StringView entireSource { result };
        return JSC::CodeBlockHash { entireSource.substring(startOffset, endOffset - startOffset), entireSource, kind };
    }
    case DataAndDecodedStringHaveSameBytes: {
        StringView entireSource { byteCast<Latin1Character>(downcast<SharedBuffer>(*data).span()) };
        return JSC::CodeBlockHash { entireSource.substring(startOffset, endOffset - startOffset), entireSource, kind };
    }

    case DataAndDecodedStringHaveDifferentBytes: {
        StringView entireSource { m_script };
        return JSC::CodeBlockHash { entireSource.substring(startOffset, endOffset - startOffset), entireSource, kind };
    }
    }
    return { };
}

unsigned CachedScript::scriptHash(ShouldDecodeAsUTF8Only shouldDecodeAsUTF8Only)
{
    if (m_decodingState == NeverDecoded || (m_decodingState == DataAndDecodedStringHaveDifferentBytes && m_wasForceDecodedAsUTF8 != (shouldDecodeAsUTF8Only == ShouldDecodeAsUTF8Only::Yes)))
        script(shouldDecodeAsUTF8Only);
    return m_scriptHash;
}

void CachedScript::finishLoading(const FragmentedSharedBuffer* data, const NetworkLoadMetrics& metrics)
{
    if (data) {
        m_data = data->makeContiguous();
        setEncodedSize(data->size());
    } else {
        m_data = nullptr;
        setEncodedSize(0);
    }
    CachedResource::finishLoading(data, metrics);
#if defined(METROSURF)
    if (data && type() == Type::Script && (isLinkPreload() || isPreloaded()))
        compilePreloadedScript(*this);
#endif
}

void CachedScript::destroyDecodedData()
{
#if defined(METROSURF)
    if (m_isTextOnDisk)
        return;
#endif
    {
        Locker locker { m_lock };
        m_script = String();
    }
    setDecodedSize(0);
}

void CachedScript::setBodyDataFrom(const CachedResource& resource)
{
    ASSERT(resource.type() == type());
    auto& script = downcast<const CachedScript>(resource);

    CachedResource::setBodyDataFrom(resource);

    {
        Locker locker { m_lock };
        m_script = script.m_script;
        m_scriptHash = script.m_scriptHash;
        m_wasForceDecodedAsUTF8 = script.m_wasForceDecodedAsUTF8;
        m_decodingState = script.m_decodingState;
        m_decoder = script.m_decoder;
#if defined(METROSURF)
        m_isTextOnDisk = script.m_isTextOnDisk;
#endif
    }
}

} // namespace WebCore
