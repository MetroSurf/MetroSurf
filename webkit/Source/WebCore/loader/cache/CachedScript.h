/*
    Copyright (C) 1998 Lars Knoll (knoll@mpi-hd.mpg.de)
    Copyright (C) 2001 Dirk Mueller <mueller@kde.org>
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

#pragma once

#include "CachedResource.h"
#if defined(METROSURF)
#include <JavaScriptCore/CachedBytecode.h>
#endif
#include <JavaScriptCore/CodeBlockHash.h>

namespace WebCore {

class TextResourceDecoder;

enum class ScriptTrackingPrivacyProtectionsEnabled : bool { No, Yes };

class CachedScript final : public CachedResource {
public:
    CachedScript(CachedResourceRequest&&, PAL::SessionID, const CookieJar*, ScriptTrackingPrivacyProtectionsEnabled);
    virtual ~CachedScript();

    enum class ShouldDecodeAsUTF8Only : bool { No, Yes };
    WEBCORE_EXPORT StringView script(ShouldDecodeAsUTF8Only = ShouldDecodeAsUTF8Only::No);
    WEBCORE_EXPORT unsigned scriptHash(ShouldDecodeAsUTF8Only = ShouldDecodeAsUTF8Only::No);
    WEBCORE_EXPORT JSC::CodeBlockHash codeBlockHashConcurrently(int startOffset, int endOffset, JSC::CodeSpecializationKind, ShouldDecodeAsUTF8Only);

    bool requiresPrivacyProtections() const { return m_requiresPrivacyProtections; }

#if defined(METROSURF)
    enum class CodeKind : bool { Classic, Module };
    void setBytecode(CodeKind kind, RefPtr<JSC::CachedBytecode>&& bytecode, bool isFromDisk)
    {
        m_bytecode = WTF::move(bytecode);
        m_codeKind = kind;
        m_isCodeOnDisk = isFromDisk;
    }
    bool hasBytecode(CodeKind kind) const { return m_bytecode && m_codeKind == kind; }
    bool isCodeOnDisk(CodeKind kind) const { return m_isCodeOnDisk && m_codeKind == kind; }
    RefPtr<JSC::CachedBytecode> takeBytecode(CodeKind kind) { return m_codeKind == kind ? std::exchange(m_bytecode, nullptr) : nullptr; }
    void setModuleAnalysis(Vector<uint8_t>&& analysis) { m_moduleAnalysis = WTF::move(analysis); }
    const Vector<uint8_t>& moduleAnalysis() const LIFETIME_BOUND { return m_moduleAnalysis; }
    void setIsPreloadedModule() { m_isPreloadedModule = true; }
    bool isPreloadedModule() const { return m_isPreloadedModule || isLinkModulePreload(); }
    String textForOtherThread(ShouldDecodeAsUTF8Only);
    void replaceData(Ref<SharedBuffer>&&);
    void replaceText(const String&, unsigned hash);
#endif

private:
    bool mayTryReplaceEncodedData() const final { return true; }

    void setEncoding(const String&) final;
    ASCIILiteral encoding() const final;
    const TextResourceDecoder* textResourceDecoder() const final { return m_decoder.get(); }
    void finishLoading(const FragmentedSharedBuffer*, const NetworkLoadMetrics&) final;

    void destroyDecodedData() final;

    void setBodyDataFrom(const CachedResource&) final;

    String m_script;
    unsigned m_scriptHash { 0 };
    bool m_wasForceDecodedAsUTF8 { false };
    bool m_requiresPrivacyProtections { false };

    enum DecodingState : uint8_t { NeverDecoded, DataAndDecodedStringHaveSameBytes, DataAndDecodedStringHaveDifferentBytes };
    DecodingState m_decodingState { NeverDecoded };

    mutable Lock m_lock;

    RefPtr<TextResourceDecoder> m_decoder;
#if defined(METROSURF)
    RefPtr<JSC::CachedBytecode> m_bytecode;
    Vector<uint8_t> m_moduleAnalysis;
    CodeKind m_codeKind { CodeKind::Classic };
    bool m_isPreloadedModule { false };
    bool m_isCodeOnDisk { false };
    bool m_isTextOnDisk { false };
#endif
};

} // namespace WebCore

SPECIALIZE_TYPE_TRAITS_BEGIN(WebCore::CachedScript) \
    static bool isType(const WebCore::CachedResource& resource) { return resource.type() == WebCore::CachedResource::Type::Script || resource.type() == WebCore::CachedResource::Type::JSON; } \
SPECIALIZE_TYPE_TRAITS_END()
