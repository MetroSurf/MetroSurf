/*
 * Copyright (C) 2005, 2006 Apple Inc. All rights reserved.
 * Copyright (C) 2008 Torch Mobile Inc. All rights reserved. (http://www.torchmobile.com/)
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */


#pragma once

#include <WebCore/BackForwardClient.h>
#include <WebCore/HistoryItem.h>
#include <wtf/Function.h>
#include <wtf/HashSet.h>
#include <wtf/Vector.h>

namespace WKWP {

class InProcessBackForwardList final : public WebCore::BackForwardClient {
public:
    static constexpr unsigned noCurrentItemIndex = std::numeric_limits<unsigned>::max();

    static Ref<InProcessBackForwardList> create(Function<void()>&& didChange) { return adoptRef(*new InProcessBackForwardList(WTF::move(didChange))); }

    void addItem(Ref<WebCore::HistoryItem>&&) final;
    void setChildItem(WebCore::BackForwardFrameItemIdentifier, Ref<WebCore::HistoryItem>&&) final { }
    void goToItem(WebCore::HistoryItem&) final;
    RefPtr<WebCore::HistoryItem> itemAtIndex(int, WebCore::FrameIdentifier) final;
    Vector<Ref<WebCore::HistoryItem>> allItems(WebCore::FrameIdentifier) final { return m_entries; }
    unsigned backListCount() const final;
    unsigned forwardListCount() const final;
    bool containsItem(const WebCore::HistoryItem&) const final;
    void close() final;

    struct Entries {
        Vector<Ref<WebCore::HistoryItem>> entries;
        unsigned current { noCurrentItemIndex };
    };
    Entries takeEntries();
    void setEntries(Entries&&);
    static void removeKeptPages(const Entries&);

    Vector<uint8_t> encode() const;
    bool restore(std::span<const uint8_t>, WebCore::HistoryItemClient&, WebCore::FrameIdentifier, bool fromEarlierSession, bool& currentWasLeftOut);

private:
    explicit InProcessBackForwardList(Function<void()>&& didChange)
        : m_didChange(WTF::move(didChange))
    {
    }

    const Function<void()> m_didChange;

    static constexpr unsigned capacity = 100;

    Vector<Ref<WebCore::HistoryItem>> m_entries;
    HashSet<RefPtr<WebCore::HistoryItem>> m_entryHash;
    unsigned m_current { noCurrentItemIndex };
};

}
