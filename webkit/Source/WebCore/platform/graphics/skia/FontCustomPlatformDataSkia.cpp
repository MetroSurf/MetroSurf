/*
 * Copyright (C) 2024 Igalia S.L.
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
#include "FontCustomPlatformData.h"

#include "FontCache.h"
#include "FontCreationContext.h"
#include "FontDescription.h"
#include "FontVariationsSkia.h"
#if defined(METROSURF)
#include "FontInstance.h"
#endif
#include "NotImplemented.h"
#include <skia/core/SkData.h>
#include <skia/core/SkFont.h>
#include <skia/core/SkTypeface.h>

namespace WebCore {

#if defined(METROSURF)
struct FontCustomPlatformData::VariableFont {
    WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(VariableFont);

    static constexpr size_t maximumSize = 2 * MB;

    static std::unique_ptr<VariableFont> create(const sk_sp<SkData>& data)
    {
        if (data->size() > maximumSize)
            return nullptr;
        auto font = makeUnique<VariableFont>();
        auto* blob = hb_blob_create(static_cast<const char*>(data->data()), data->size(), HB_MEMORY_MODE_READONLY, SkSafeRef(data.get()), [](void* data) {
            static_cast<SkData*>(data)->unref();
        });
        font->face = hb_face_create(blob, 0);
        hb_blob_destroy(blob);
        if (!isVariableFont(font->face))
            return nullptr;

        unsigned count = hb_ot_var_get_axis_count(font->face);
        Vector<hb_ot_var_axis_info_t> infos(count);
        hb_ot_var_get_axis_infos(font->face, 0, &count, infos.mutableSpan().data());
        for (auto& info : infos.span().first(count)) {
            FontTag tag = { { static_cast<char>(info.tag >> 24), static_cast<char>(info.tag >> 16), static_cast<char>(info.tag >> 8), static_cast<char>(info.tag) } };
            font->axes.set(tag, FontVariationDefaults { { }, info.default_value, info.min_value, info.max_value });
            font->defaults.append({ info.tag, info.default_value });
        }
        return font;
    }
    ~VariableFont() { hb_face_destroy(face); }

    static float snapped(const FontVariationDefaults& axis, float value)
    {
        value = axis.clamp(value);
        float range = axis.maximumValue - axis.minimumValue;
        if (range <= 0 || value == axis.defaultValue)
            return value;
        float step = range >= 400 ? 10 : range >= 40 ? 1 : range / 40;
        return axis.clamp(axis.minimumValue + std::round((value - axis.minimumValue) / step) * step);
    }

    bool isDefault(std::span<const SkFontArguments::VariationPosition::Coordinate> position) const
    {
        return std::ranges::all_of(position, [&](auto& coordinate) {
            return defaults.containsIf([&](auto& axis) { return axis.tag == coordinate.axis && axis.value == coordinate.value; });
        });
    }

    sk_sp<SkTypeface> typeface(std::span<const SkFontArguments::VariationPosition::Coordinate> position) const
    {
        Vector<hb_variation_t> variations;
        for (auto& coordinate : position)
            variations.append({ coordinate.axis, coordinate.value });
        auto* blob = createFontInstance(face, variations.span().data(), variations.size());
        if (!blob)
            return nullptr;
        unsigned length = 0;
        auto* bytes = hb_blob_get_data(blob, &length);
        return FontCache::forCurrentThread().fontManager().makeFromData(SkData::MakeWithProc(bytes, length, [](const void*, void* blob) {
            hb_blob_destroy(static_cast<hb_blob_t*>(blob));
        }, blob));
    }

    hb_face_t* face { nullptr };
    FontVariationDefaultsMap axes;
    Vector<hb_variation_t> defaults;
};
#endif

FontCustomPlatformData::FontCustomPlatformData(sk_sp<SkTypeface>&& typeface, FontPlatformData::CreationData&& data)
    : m_typeface(WTF::move(typeface))
    , creationData(WTF::move(data))
    , m_renderingResourceIdentifier(RenderingResourceIdentifier::generate())
{
}

FontCustomPlatformData::~FontCustomPlatformData() = default;

#if defined(METROSURF)
struct VariationAxes {
    bool hasWeight { false };
    bool hasFill { false };
};

static VariationAxes phoneVariationAxes(const SkTypeface& typeface)
{
    VariationAxes axes;
    constexpr SkFontTableTag fvarTag = SkSetFourByteTag('f', 'v', 'a', 'r');
    Vector<uint8_t> fvar(typeface.getTableSize(fvarTag));
    if (fvar.isEmpty())
        return axes;
    if (fvar.size() < 16 || typeface.getTableData(fvarTag, 0, fvar.size(), fvar.mutableSpan().data()) != fvar.size()) {
        axes.hasWeight = true;
        return axes;
    }

    auto readUInt16 = [&](size_t offset) -> size_t { return (fvar[offset] << 8) | fvar[offset + 1]; };
    size_t axesOffset = readUInt16(4);
    size_t axisCount = readUInt16(8);
    size_t axisSize = readUInt16(10);
    for (size_t i = 0; i < axisCount && axisSize >= 12 && axesOffset + (i + 1) * axisSize <= fvar.size(); ++i) {
        size_t record = axesOffset + i * axisSize;
        auto tag = SkSetFourByteTag(fvar[record], fvar[record + 1], fvar[record + 2], fvar[record + 3]);
        if (tag == SkSetFourByteTag('F', 'I', 'L', 'L'))
            axes.hasFill = true;
        else if (tag == SkSetFourByteTag('w', 'g', 'h', 't'))
            axes.hasWeight = true;
    }
    return axes;
}

static bool isIconFont(const sk_sp<SkTypeface>& typeface)
{
    int unitsPerEm = typeface->getUnitsPerEm();
    if (unitsPerEm <= 0)
        return false;

    SkFont font(typeface, unitsPerEm);
    font.setSubpixel(true);
    font.setLinearMetrics(true);
    unsigned letters = 0;
    for (SkUnichar letter = 'a'; letter <= 'z'; ++letter) {
        SkGlyphID glyph = typeface->unicharToGlyph(letter);
        if (!glyph)
            continue;
        if (std::abs(font.getWidth(glyph) - unitsPerEm) > unitsPerEm * 0.02f)
            return false;
        ++letters;
    }
    return letters >= 2;
}
#endif

FontPlatformData FontCustomPlatformData::fontPlatformData(const FontDescription& description, const FontCreationContext& fontCreationContext)
{
    sk_sp<SkTypeface> typeface = m_typeface;

#if defined(METROSURF)
    auto defaultValues = m_variableFont ? m_variableFont->axes : defaultFontVariationValues(*typeface);
#else
    auto defaultValues = defaultFontVariationValues(*typeface);
#endif
    bool hasWeightVariationAxis = defaultValues.contains(FontVariationAxisTag::wght);
    bool hasSlopeVariationAxis = defaultValues.contains(FontVariationAxisTag::slnt) || defaultValues.contains(FontVariationAxisTag::ital);
    if (!defaultValues.isEmpty()) {
        Vector<SkFontArguments::VariationPosition::Coordinate> variationsToBeApplied;
        auto applyVariation = [&](const FontTag& tag, float value) {
            auto iterator = defaultValues.find(tag);
            if (iterator == defaultValues.end())
                return;

#if defined(METROSURF)
            if (m_variableFont)
                value = VariableFont::snapped(iterator->value, value);
#endif
            variationsToBeApplied.append({ SkSetFourByteTag(tag[0], tag[1], tag[2], tag[3]), iterator->value.clamp(value) });
        };

        float weight = description.weight();
        if (auto weightValue = fontCreationContext.fontFaceCapabilities().weight)
            weight = std::max(std::min(weight, static_cast<float>(weightValue->maximum)), static_cast<float>(weightValue->minimum));
        applyVariation(FontVariationAxisTag::wght, weight);

        float width = description.width();
        if (auto widthValue = fontCreationContext.fontFaceCapabilities().width)
            width = std::max(std::min(width, static_cast<float>(widthValue->maximum)), static_cast<float>(widthValue->minimum));
        applyVariation(FontVariationAxisTag::wdth, width);

        if (variationStyleAxis(description, fontCreationContext.fontFaceCapabilities()) == FontStyleAxis::ital)
            applyVariation(FontVariationAxisTag::ital, 1);
        else {
            float slope = description.fontStyleSlope().value_or(normalItalicValue());
            if (auto slopeValue = fontCreationContext.fontFaceCapabilities().slope)
                slope = std::max(std::min(slope, static_cast<float>(slopeValue->maximum)), static_cast<float>(slopeValue->minimum));
            // The 'slnt' axis is positive counter-clockwise; a CSS oblique angle is positive clockwise.
            applyVariation(FontVariationAxisTag::slnt, -slope);
        }

        // FIXME: optical sizing.

        const auto& variations = description.variationSettings();
        for (auto& variation : variations)
            applyVariation(variation.tag(), variation.value());

        if (!variationsToBeApplied.isEmpty())
            typeface = retrieveOrAddCachedTypeface(variationsToBeApplied);
    }
#if defined(METROSURF)
    else if (!description.variationSettings().isEmpty() && typeface->getTableSize(SkSetFourByteTag('f', 'v', 'a', 'r'))) {
        Vector<SkFontArguments::VariationPosition::Coordinate> variationsToBeApplied;
        for (auto& variation : description.variationSettings()) {
            auto tag = variation.tag();
            variationsToBeApplied.append({ SkSetFourByteTag(tag[0], tag[1], tag[2], tag[3]), variation.value() });
        }
        typeface = retrieveOrAddCachedTypeface(variationsToBeApplied);
    }
#endif

    auto size = description.adjustedSizeForFontFace(fontCreationContext.sizeAdjust());
    auto features = FontCache::computeFeatures(description, fontCreationContext);

    FontPlatformData platformData(WTF::move(typeface), size, computeSyntheticBold(hasWeightVariationAxis, description, fontCreationContext), computeSyntheticItalic(hasSlopeVariationAxis, description, fontCreationContext), description.orientation(), description.widthVariant(), description.textRenderingMode(), WTF::move(features), this);
    platformData.updateSizeWithFontSizeAdjust(description.fontSizeAdjust(), description.computedSize());
    return platformData;
}

RefPtr<FontCustomPlatformData> FontCustomPlatformData::create(SharedBuffer& buffer, const String& itemInCollection)
{
    sk_sp<SkTypeface> typeface;
    SkString familyName;

    const auto bufferData = buffer.createSkData();
    bool isCollection = spanHasPrefix(buffer.span(), "ttcf"_span);
#if defined(METROSURF)
    std::unique_ptr<VariableFont> variableFont;
    if (!isCollection)
        variableFont = VariableFont::create(bufferData);
    if (variableFont) {
        typeface = variableFont->typeface({ });
        if (!typeface)
            variableFont = nullptr;
    }
    if (typeface) {
    } else
#endif
    if (itemInCollection.isNull() || !isCollection)
        typeface = FontCache::forCurrentThread().fontManager().makeFromData(bufferData);
    else {
        size_t index = 0;
        while (true) {
            typeface = FontCache::forCurrentThread().fontManager().makeFromData(bufferData, index++);
            if (!typeface)
                break;
            typeface->getFamilyName(&familyName);
            if (equalIgnoringASCIICase(itemInCollection, String::fromLatin1(familyName.c_str())))
                break;
        }
    }

    if (!typeface)
        return nullptr;

#if defined(METROSURF)
    if (!variableFont && typeface->getVariationDesignParameters({ }) <= 0) {
        auto axes = phoneVariationAxes(*typeface);
        if (axes.hasWeight && !axes.hasFill && !isIconFont(typeface))
            return nullptr;
    }
#endif

    FontPlatformData::CreationData creationData = { buffer, itemInCollection };
    Ref data = adoptRef(*new FontCustomPlatformData(WTF::move(typeface), WTF::move(creationData)));
#if defined(METROSURF)
    data->m_variableFont = WTF::move(variableFont);
#endif
    return data;
}

RefPtr<FontCustomPlatformData> FontCustomPlatformData::createMemorySafe(SharedBuffer&, const String&)
{
    return nullptr;
}

bool FontCustomPlatformData::supportsFormat(const String& format)
{
    return equalLettersIgnoringASCIICase(format, "truetype"_s)
        || equalLettersIgnoringASCIICase(format, "opentype"_s)
#if HAVE(WOFF_SUPPORT) || USE(WOFF2)
        || equalLettersIgnoringASCIICase(format, "woff2"_s)
#if ENABLE(VARIATION_FONTS)
        || equalLettersIgnoringASCIICase(format, "woff2-variations"_s)
#endif
#endif
#if ENABLE(VARIATION_FONTS)
        || equalLettersIgnoringASCIICase(format, "woff-variations"_s)
        || equalLettersIgnoringASCIICase(format, "truetype-variations"_s)
        || equalLettersIgnoringASCIICase(format, "opentype-variations"_s)
#endif
        || equalLettersIgnoringASCIICase(format, "woff"_s)
        || equalLettersIgnoringASCIICase(format, "svg"_s);
}

bool FontCustomPlatformData::supportsTechnology(const FontTechnology&)
{
    // FIXME: define supported technologies for this platform (webkit.org/b/256310).
    notImplemented();
    return true;
}

std::optional<Ref<FontCustomPlatformData>> FontCustomPlatformData::tryMakeFromSerializationData(FontCustomPlatformSerializedData&& data, bool)
{
    RefPtr fontCustomPlatformData = FontCustomPlatformData::create(WTF::move(data.fontFaceData), data.itemInCollection);
    if (!fontCustomPlatformData)
        return std::nullopt;
    fontCustomPlatformData->m_renderingResourceIdentifier = data.renderingResourceIdentifier;
    return fontCustomPlatformData.releaseNonNull();
}

FontCustomPlatformSerializedData FontCustomPlatformData::serializedData() const
{
    return FontCustomPlatformSerializedData { creationData.fontFaceData, creationData.itemInCollection, m_renderingResourceIdentifier };
}

sk_sp<SkTypeface> FontCustomPlatformData::retrieveOrAddCachedTypeface(const Vector<SkFontArguments::VariationPosition::Coordinate>& variationsToBeApplied)
{
#if defined(METROSURF)
    if (m_variableFont && m_variableFont->isDefault(variationsToBeApplied.span()))
        return m_typeface;
#endif
    WTF::Hasher variationHasher;
    for (auto& coordinate : variationsToBeApplied) {
        WTF::add(variationHasher, coordinate.axis);
        WTF::add(variationHasher, coordinate.value);
    }
    constexpr size_t variationTypefacesCacheMaximumSize = 8;
    if (m_variationTypefacesCache.size() >= variationTypefacesCacheMaximumSize)
        m_variationTypefacesCache.remove(m_variationTypefacesCache.random());
    auto addResult = m_variationTypefacesCache.ensure(variationHasher.hash(), [&]() -> sk_sp<SkTypeface> {
#if defined(METROSURF)
        if (m_variableFont)
            return m_variableFont->typeface(variationsToBeApplied.span());
#endif
        SkFontArguments fontArgs;
        fontArgs.setVariationDesignPosition({ variationsToBeApplied.span().data(), static_cast<int>(variationsToBeApplied.size()) });
        if (auto variationTypeface = m_typeface->makeClone(fontArgs))
            return variationTypeface;
        return m_typeface;
    });
    if (addResult.iterator->value)
        return addResult.iterator->value;
    return m_typeface;
}

void FontCustomPlatformData::clearVariationTypefacesCache() const
{
    m_variationTypefacesCache.clear();
}

void FontCustomPlatformData::clearUnusedVariationTypefacesCacheEntries() const
{
    m_variationTypefacesCache.removeIf([](const auto& entry) {
        return entry.value->unique();
    });
}

}
