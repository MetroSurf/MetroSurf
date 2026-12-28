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

#include "config.h"
#include "InProcessBackForwardList.h"

#include <WebCore/BackForwardCache.h>
#include <WebCore/SerializedScriptValue.h>
#include <wtf/persistence/PersistentDecoder.h>
#include <wtf/persistence/PersistentEncoder.h>

namespace WKWP {

using namespace WebCore;

void InProcessBackForwardList::addItem(Ref<HistoryItem>&& newItem)
{
    if (m_current != noCurrentItemIndex) {
        unsigned targetSize = m_current + 1;
        while (m_entries.size() > targetSize) {
            Ref item = m_entries.takeLast();
            m_entryHash.remove(item.ptr());
            BackForwardCache::singleton().remove(item);
        }
    }

    if (m_entries.size() == capacity && m_current) {
        Ref item = WTF::move(m_entries[0]);
        m_entries.removeAt(0);
        m_entryHash.remove(item.ptr());
        BackForwardCache::singleton().remove(item);
        --m_current;
    }

    m_entryHash.add(newItem.ptr());
    m_entries.insert(m_current + 1, WTF::move(newItem));
    ++m_current;
    m_didChange();
}

void InProcessBackForwardList::goToItem(HistoryItem& item)
{
    for (unsigned index = 0; index < m_entries.size(); ++index) {
        if (m_entries[index].ptr() == &item) {
            m_current = index;
            m_didChange();
            return;
        }
    }
}

unsigned InProcessBackForwardList::backListCount() const
{
    return m_current == noCurrentItemIndex ? 0 : m_current;
}

unsigned InProcessBackForwardList::forwardListCount() const
{
    return m_current == noCurrentItemIndex ? 0 : m_entries.size() - m_current - 1;
}

RefPtr<HistoryItem> InProcessBackForwardList::itemAtIndex(int index, FrameIdentifier)
{
    if (m_current == noCurrentItemIndex)
        return nullptr;
    if (index < -static_cast<int>(m_current) || index > static_cast<int>(forwardListCount()))
        return nullptr;
    return m_entries[index + m_current].copyRef();
}

bool InProcessBackForwardList::containsItem(const HistoryItem& entry) const
{
    return m_entryHash.contains(const_cast<HistoryItem*>(&entry));
}

auto InProcessBackForwardList::takeEntries() -> Entries
{
    m_entryHash.clear();
    return { std::exchange(m_entries, { }), std::exchange(m_current, noCurrentItemIndex) };
}

void InProcessBackForwardList::setEntries(Entries&& entries)
{
    close();
    m_entries = WTF::move(entries.entries);
    m_current = entries.current;
    for (auto& entry : m_entries)
        m_entryHash.add(entry.ptr());
}

void InProcessBackForwardList::removeKeptPages(const Entries& entries)
{
    for (auto& entry : entries.entries)
        BackForwardCache::singleton().remove(entry);
}

void InProcessBackForwardList::close()
{
    for (auto& entry : m_entries)
        BackForwardCache::singleton().remove(entry);
    m_entries.clear();
    m_entryHash.clear();
    m_current = noCurrentItemIndex;
}

static constexpr uint32_t encodingVersion = 1;

static void encodeState(WTF::Persistence::Encoder& encoder, SerializedScriptValue* state)
{
    static constexpr size_t maximumStateSize = 512 * 1024;
    if (!state || state->wireBytes().size() > maximumStateSize) {
        encoder << false;
        return;
    }
    encoder << true << state->wireBytes();
}

Vector<uint8_t> InProcessBackForwardList::encode() const
{
    Vector<Ref<HistoryItem>> entries;
    uint32_t current = 0;
    bool currentWasLeftOut = false;
    for (unsigned index = 0; index < m_entries.size(); ++index) {
        bool isPage = !m_entries[index]->url().protocolIsAbout();
        if (index == m_current) {
            currentWasLeftOut = !isPage;
            current = isPage || entries.isEmpty() ? entries.size() : entries.size() - 1;
        }
        if (isPage)
            entries.append(m_entries[index]);
    }

    WTF::Persistence::Encoder encoder;
    encoder << encodingVersion << static_cast<uint32_t>(entries.size()) << current << currentWasLeftOut;
    for (auto& entry : entries) {
        encoder << entry->urlString() << entry->originalURLString() << entry->title() << entry->referrer();
        encoder << static_cast<int32_t>(entry->scrollPosition().x()) << static_cast<int32_t>(entry->scrollPosition().y());
        encoder << entry->pageScaleFactor() << entry->shouldRestoreScrollPosition();
        encoder << entry->documentState();
        encoder << entry->itemSequenceNumber() << entry->documentSequenceNumber();
        encodeState(encoder, entry->stateObject());
        encodeState(encoder, entry->navigationAPIStateObject());
    }
    encoder.encodeChecksum();
    return Vector<uint8_t> { encoder.span() };
}

static bool decodeState(WTF::Persistence::Decoder& decoder, RefPtr<SerializedScriptValue>& state)
{
    std::optional<bool> hasState;
    decoder >> hasState;
    if (!hasState)
        return false;
    if (!*hasState)
        return true;
    std::optional<Vector<uint8_t>> bytes;
    decoder >> bytes;
    if (!bytes)
        return false;
    state = SerializedScriptValue::createFromWireBytes(WTF::move(*bytes));
    return true;
}

bool InProcessBackForwardList::restore(std::span<const uint8_t> bytes, HistoryItemClient& client, FrameIdentifier frameID, bool fromEarlierSession, bool& currentWasLeftOut)
{
    close();
    currentWasLeftOut = false;

    WTF::Persistence::Decoder decoder { bytes };
    std::optional<uint32_t> version, count, current;
    std::optional<bool> leftOut;
    decoder >> version >> count >> current >> leftOut;
    if (!version || *version != encodingVersion || !count || *count > capacity || !current || !leftOut)
        return false;

    Vector<Ref<HistoryItem>> entries;
    for (uint32_t index = 0; index < *count; ++index) {
        std::optional<String> url, originalURL, title, referrer;
        std::optional<int32_t> x, y;
        std::optional<float> pageScale;
        std::optional<bool> restoresScrollPosition;
        std::optional<Vector<AtomString>> documentState;
        std::optional<int64_t> itemSequenceNumber, documentSequenceNumber;
        RefPtr<SerializedScriptValue> state, navigationState;
        decoder >> url >> originalURL >> title >> referrer >> x >> y >> pageScale >> restoresScrollPosition >> documentState >> itemSequenceNumber >> documentSequenceNumber;
        if (!url || !originalURL || !title || !referrer || !x || !y || !pageScale || !restoresScrollPosition || !documentState || !itemSequenceNumber || !documentSequenceNumber)
            return false;
        if (!decodeState(decoder, state) || !decodeState(decoder, navigationState))
            return false;

        Ref entry = HistoryItem::create(client, *url, *title);
        entry->setOriginalURLString(*originalURL);
        entry->setReferrer(WTF::move(*referrer));
        entry->setFrameID(frameID);
        entry->setIsTargetItem(true);
        entry->setScrollPosition({ *x, *y });
        entry->setPageScaleFactor(*pageScale);
        entry->setShouldRestoreScrollPosition(*restoresScrollPosition);
        entry->setDocumentState(*documentState);
        entry->setItemSequenceNumber(*itemSequenceNumber);
        entry->setDocumentSequenceNumber(*documentSequenceNumber);
        entry->setStateObject(WTF::move(state));
        entry->setNavigationAPIStateObject(WTF::move(navigationState));
        entry->setWasRestoredFromSession(fromEarlierSession);
        entries.append(WTF::move(entry));
    }
    if (!decoder.verifyChecksum())
        return false;

    currentWasLeftOut = *leftOut;
    if (entries.isEmpty())
        return true;
    for (auto& entry : entries)
        m_entryHash.add(entry.ptr());
    m_current = std::min<unsigned>(*current, entries.size() - 1);
    m_entries = WTF::move(entries);
    m_didChange();
    return true;
}

}
