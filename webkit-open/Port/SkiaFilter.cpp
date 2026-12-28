#include "config.h"
#include "SkiaFilter.h"

#if USE(SKIA) && defined(METROSURF)

#include "Filter.h"
#include "GraphicsContext.h"
#include "GraphicsContextSwitcher.h"
#include "CSSFilterRenderer.h"
#include "FEBlend.h"
#include "FEColorMatrix.h"
#include "FEComponentTransfer.h"
#include "FEComposite.h"
#include "FEDropShadow.h"
#include "FEFlood.h"
#include "FEGaussianBlur.h"
#include "FEMerge.h"
#include "FEOffset.h"
#include "GraphicsContextSkia.h"
#include "SVGFilterRenderer.h"
#include "SkiaRecordingResult.h"
#include "SkiaUtilities.h"
#include "SourceAlpha.h"
#include "SourceGraphic.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkCanvas.h>
#include <skia/core/SkColorFilter.h>
#include <skia/core/SkColorSpace.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkPicture.h>
#include <skia/core/SkPictureRecorder.h>
#include <skia/core/SkShader.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <skia/effects/SkImageFilters.h>
#include <wtf/HashMap.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebCore {

extern Vector<SkiaRecordingResult::PhoneGroup>* g_recordedGroups;
extern bool g_recordedGPUImage;

class SkiaFilterBuilder {
public:
    struct Node {
        sk_sp<SkImageFilter> filter;
        FloatRect subregion;
        bool isLinear { false };
        bool isTransparent { false };
    };

    static std::optional<sk_sp<SkImageFilter>> build(const Filter& filter)
    {
        Node source { SkImageFilters::Crop(filter.filterRegion(), nullptr), filter.filterRegion() };
        std::optional<Node> result;
        if (auto* svgFilter = dynamicDowncast<SVGFilterRenderer>(filter))
            result = buildSVG(*svgFilter, source);
        else if (auto* cssFilter = dynamicDowncast<CSSFilterRenderer>(filter))
            result = buildCSS(*cssFilter, source);
        if (!result)
            return std::nullopt;
        if (result->isTransparent)
            return SkImageFilters::Empty();
        return inColorSpace(*result, false);
    }

private:
    static std::optional<Node> buildCSS(const CSSFilterRenderer& filter, Node node)
    {
        for (auto& function : filter.functions()) {
            std::optional<Node> next;
            if (auto* effect = dynamicDowncast<FilterEffect>(function.get())) {
                if (effect->filterType() == FilterEffect::Type::SourceGraphic)
                    continue;
                next = buildEffect(filter, *effect, singleElementSpan(node), std::nullopt);
            } else if (auto* svgFilter = dynamicDowncast<SVGFilterRenderer>(function.get())) {
                node.subregion = svgFilter->filterRegion();
                next = buildSVG(*svgFilter, node);
            }
            if (!next)
                return std::nullopt;
            node = WTF::move(*next);
        }
        return node;
    }

    static std::optional<Node> buildSVG(const SVGFilterRenderer& filter, const Node& source)
    {
        Vector<Node> stack;
        HashMap<unsigned, Node, DefaultHash<unsigned>, WTF::UnsignedWithZeroKeyHashTraits<unsigned>> built;

        for (auto& term : filter.expression()) {
            Ref effect = filter.effects()[term.index];
            if (effect->filterType() == FilterEffect::Type::SourceGraphic) {
                stack.append(source);
                continue;
            }

            unsigned count = effect->numberOfImageInputs();
            if (stack.size() < count)
                return std::nullopt;
            Vector<Node> inputs;
            for (unsigned i = 0; i < count; ++i)
                inputs.append(stack.takeLast());

            if (auto it = built.find(term.index); it != built.end()) {
                stack.append(it->value);
                continue;
            }

            auto node = buildEffect(filter, effect, inputs.span(), term.geometry);
            if (!node)
                return std::nullopt;
            built.add(term.index, *node);
            stack.append(WTF::move(*node));
        }

        if (stack.size() != 1)
            return std::nullopt;
        return stack.takeLast();
    }

    static sk_sp<SkImageFilter> inColorSpace(const Node& node, bool linear)
    {
        if (node.isLinear == linear || node.isTransparent)
            return node.filter;
        return SkImageFilters::ColorFilter(linear ? SkColorFilters::SRGBToLinearGamma() : SkColorFilters::LinearToSRGBGamma(), node.filter);
    }

    static FloatRect subregionFor(const Filter& filter, std::span<const Node> inputs, const std::optional<FilterEffectGeometry>& geometry)
    {
        FloatRect subregion;
        for (auto& input : inputs)
            subregion.unite(input.subregion);
        if (inputs.empty())
            subregion = filter.filterRegion();
        if (geometry) {
            if (auto x = geometry->x())
                subregion.setX(*x);
            if (auto y = geometry->y())
                subregion.setY(*y);
            if (auto width = geometry->width())
                subregion.setWidth(*width);
            if (auto height = geometry->height())
                subregion.setHeight(*height);
        }
        return subregion;
    }

    static sk_sp<SkColorFilter> colorMatrix(const FEColorMatrix& effect)
    {
        auto values = FEColorMatrix::normalizedFloats(effect.values());
        std::array<float, 20> matrix { };
        switch (effect.type()) {
        case ColorMatrixType::FECOLORMATRIX_TYPE_MATRIX:
            if (values.size() != 20)
                return nullptr;
            std::ranges::copy(values, matrix.begin());
            break;
        case ColorMatrixType::FECOLORMATRIX_TYPE_SATURATE:
        case ColorMatrixType::FECOLORMATRIX_TYPE_HUEROTATE: {
            if (values.isEmpty())
                return nullptr;
            std::array<float, 9> components;
            if (effect.type() == ColorMatrixType::FECOLORMATRIX_TYPE_SATURATE)
                FEColorMatrix::calculateSaturateComponents(components, values[0]);
            else
                FEColorMatrix::calculateHueRotateComponents(components, values[0]);
            for (size_t row = 0; row < 3; ++row) {
                for (size_t column = 0; column < 3; ++column)
                    matrix[row * 5 + column] = components[row * 3 + column];
            }
            matrix[18] = 1;
            break;
        }
        case ColorMatrixType::FECOLORMATRIX_TYPE_LUMINANCETOALPHA:
            matrix[15] = 0.2125;
            matrix[16] = 0.7154;
            matrix[17] = 0.0721;
            break;
        case ColorMatrixType::FECOLORMATRIX_TYPE_UNKNOWN:
            return nullptr;
        }
        return SkColorFilters::Matrix(matrix.data());
    }

    static std::optional<Node> buildEffect(const Filter& filter, const FilterEffect& effect, std::span<const Node> inputs, const std::optional<FilterEffectGeometry>& geometry)
    {
        if (inputs.size() != effect.numberOfImageInputs())
            return std::nullopt;

        bool linear = effect.operatingColorSpace() == DestinationColorSpace::LinearSRGB();
        if (!linear && effect.operatingColorSpace() != DestinationColorSpace::SRGB())
            return std::nullopt;

        Node result;
        result.subregion = subregionFor(filter, inputs, geometry);
        result.isLinear = linear;
        SkRect crop = filter.maxEffectRect(result.subregion);

        auto input = [&](size_t index) {
            return inColorSpace(inputs[index], linear);
        };
        auto passThrough = [&](const Node& node) {
            result.isLinear = node.isLinear;
            result.isTransparent = node.isTransparent;
            result.filter = node.isTransparent ? nullptr : SkImageFilters::Crop(crop, node.filter);
            return result;
        };
        auto blend = [&](SkBlendMode mode) {
            result.filter = SkImageFilters::Blend(mode, input(1), input(0), crop);
            return result;
        };
        auto inputIsTransparent = [&] {
            return !inputs.empty() && inputs[0].isTransparent;
        };

        switch (effect.filterType()) {
        case FilterEffect::Type::SourceAlpha: {
            if (inputIsTransparent())
                return passThrough(inputs[0]);
            std::array<float, 20> alphaOnly { };
            alphaOnly[18] = 1;
            result.filter = SkImageFilters::ColorFilter(SkColorFilters::Matrix(alphaOnly.data()), inputs[0].filter, crop);
            return result;
        }
        case FilterEffect::Type::FEFlood: {
            auto& flood = downcast<FEFlood>(effect);
            auto color = flood.floodColor().colorWithAlphaMultipliedBy(flood.floodOpacity());
            result.isLinear = false;
            if (!color.isVisible())
                result.isTransparent = true;
            else
                result.filter = SkImageFilters::Shader(SkShaders::Color(SkColor4f(color), nullptr), crop);
            return result;
        }
        case FilterEffect::Type::FEBlend:
            if (inputs[1].isTransparent)
                return passThrough(inputs[0]);
            if (inputs[0].isTransparent)
                return passThrough(inputs[1]);
            return blend(SkiaUtilities::toSkiaBlendMode(downcast<FEBlend>(effect).blendMode(), CompositeOperator::SourceOver));
        case FilterEffect::Type::FEComposite: {
            if (inputs[0].isTransparent || inputs[1].isTransparent)
                return std::nullopt;
            auto& composite = downcast<FEComposite>(effect);
            switch (composite.operation()) {
            case CompositeOperationType::FECOMPOSITE_OPERATOR_OVER:
                return blend(SkBlendMode::kSrcOver);
            case CompositeOperationType::FECOMPOSITE_OPERATOR_IN:
                return blend(SkBlendMode::kSrcIn);
            case CompositeOperationType::FECOMPOSITE_OPERATOR_OUT:
                return blend(SkBlendMode::kSrcOut);
            case CompositeOperationType::FECOMPOSITE_OPERATOR_ATOP:
                return blend(SkBlendMode::kSrcATop);
            case CompositeOperationType::FECOMPOSITE_OPERATOR_XOR:
                return blend(SkBlendMode::kXor);
            case CompositeOperationType::FECOMPOSITE_OPERATOR_LIGHTER:
                return blend(SkBlendMode::kPlus);
            case CompositeOperationType::FECOMPOSITE_OPERATOR_ARITHMETIC:
                result.filter = SkImageFilters::Arithmetic(composite.k1(), composite.k2(), composite.k3(), composite.k4(), true, input(1), input(0), crop);
                return result;
            case CompositeOperationType::FECOMPOSITE_OPERATOR_UNKNOWN:
                break;
            }
            return std::nullopt;
        }
        case FilterEffect::Type::FEMerge: {
            Vector<sk_sp<SkImageFilter>> layers;
            for (size_t i = 0; i < inputs.size(); ++i) {
                if (!inputs[i].isTransparent)
                    layers.append(input(i));
            }
            if (layers.isEmpty())
                result.isTransparent = true;
            else
                result.filter = SkImageFilters::Merge(layers.mutableSpan().data(), layers.size(), crop);
            return result;
        }
        case FilterEffect::Type::FEOffset: {
            if (inputIsTransparent())
                return passThrough(inputs[0]);
            auto& offset = downcast<FEOffset>(effect);
            auto distance = filter.resolvedSize({ offset.dx(), offset.dy() });
            result.isLinear = inputs[0].isLinear;
            result.filter = SkImageFilters::Offset(distance.width(), distance.height(), inputs[0].filter, crop);
            return result;
        }
        case FilterEffect::Type::FEGaussianBlur: {
            auto& blur = downcast<FEGaussianBlur>(effect);
            if (blur.edgeMode() != EdgeModeType::None)
                return std::nullopt;
            auto sigma = filter.resolvedSize({ blur.stdDeviationX(), blur.stdDeviationY() });
            if (inputIsTransparent() || sigma.isZero())
                return passThrough(inputs[0]);
            result.filter = SkImageFilters::Blur(sigma.width(), sigma.height(), input(0), crop);
            return result;
        }
        case FilterEffect::Type::FEDropShadow: {
            if (inputIsTransparent())
                return passThrough(inputs[0]);
            auto& shadow = downcast<FEDropShadow>(effect);
            auto offset = filter.resolvedSize({ shadow.dx(), shadow.dy() });
            auto sigma = filter.resolvedSize({ shadow.stdDeviationX(), shadow.stdDeviationY() });
            SkColor4f color(shadow.shadowColor().colorWithAlphaMultipliedBy(shadow.shadowOpacity()));
            if (linear)
                color = SkColorFilters::SRGBToLinearGamma()->filterColor4f(color, nullptr, nullptr);
            result.filter = SkImageFilters::DropShadow(offset.width(), offset.height(), sigma.width(), sigma.height(), color, nullptr, input(0), crop);
            return result;
        }
        case FilterEffect::Type::FEColorMatrix: {
            if (inputIsTransparent())
                return std::nullopt;
            auto colorFilter = colorMatrix(downcast<FEColorMatrix>(effect));
            if (!colorFilter)
                return std::nullopt;
            result.filter = SkImageFilters::ColorFilter(WTF::move(colorFilter), input(0), crop);
            return result;
        }
        case FilterEffect::Type::FEComponentTransfer: {
            if (inputIsTransparent())
                return std::nullopt;
            auto& transfer = downcast<FEComponentTransfer>(effect);
            auto alpha = FEComponentTransfer::computeLookupTable(transfer.alphaFunction());
            auto red = FEComponentTransfer::computeLookupTable(transfer.redFunction());
            auto green = FEComponentTransfer::computeLookupTable(transfer.greenFunction());
            auto blue = FEComponentTransfer::computeLookupTable(transfer.blueFunction());
            result.filter = SkImageFilters::ColorFilter(SkColorFilters::TableARGB(alpha.data(), red.data(), green.data(), blue.data()), input(0), crop);
            return result;
        }
        default:
            return std::nullopt;
        }
    }
};

static float blurRadius(const Filter& filter)
{
    auto* cssFilter = dynamicDowncast<CSSFilterRenderer>(filter);
    if (!cssFilter)
        return 0;
    float radius = 0;
    for (auto& function : cssFilter->functions()) {
        auto* effect = dynamicDowncast<FilterEffect>(function.get());
        if (!effect)
            return 0;
        switch (effect->filterType()) {
        case FilterEffect::Type::FEGaussianBlur: {
            auto& blur = downcast<FEGaussianBlur>(*effect);
            auto sigma = filter.resolvedSize({ blur.stdDeviationX(), blur.stdDeviationY() });
            radius = std::max(radius, std::min(sigma.width(), sigma.height()));
            break;
        }
        case FilterEffect::Type::FEColorMatrix:
        case FilterEffect::Type::FEComponentTransfer:
        case FilterEffect::Type::SourceGraphic:
            break;
        default:
            return 0;
        }
    }
    return radius;
}

class SkiaFilterContextSwitcher final : public GraphicsContextSwitcher {
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(SkiaFilterContextSwitcher);
public:
    SkiaFilterContextSwitcher(RefPtr<Filter>&& filter, sk_sp<SkImageFilter>&& imageFilter)
        : GraphicsContextSwitcher(WTF::move(filter))
        , m_imageFilter(WTF::move(imageFilter))
        , m_blurRadius(blurRadius(*m_filter))
    {
    }

    ~SkiaFilterContextSwitcher()
    {
        if (m_recorder)
            endRecording();
    }

private:
    GraphicsContext* drawingContext(GraphicsContext& context) const final
    {
        return m_recordingContext ? m_recordingContext.get() : &context;
    }

    void beginClipAndDrawSourceImage(GraphicsContext& context, const FloatRect&, const FloatRect& clipRect, NOESCAPE const Function<void(GraphicsContext&)>& applyAdditionalDestinationClip) final
    {
        context.save();
        context.clip(clipRect);
        if (applyAdditionalDestinationClip)
            applyAdditionalDestinationClip(context);
        if (!beginRecording(context))
            beginLayer(context, 1);
    }

    void endClipAndDrawSourceImage(GraphicsContext& context, const DestinationColorSpace& colorSpace) final
    {
        endDrawSourceImage(context, colorSpace);
    }

    void beginDrawSourceImage(GraphicsContext& context, float opacity) final
    {
        context.save();
        beginLayer(context, opacity);
    }

    void endDrawSourceImage(GraphicsContext& context, const DestinationColorSpace&) final
    {
        if (m_recorder)
            drawRecording(context);
        else
            context.platformContext()->restore();
        context.restore();
    }

    bool beginRecording(GraphicsContext& context)
    {
        static constexpr int64_t mostPixels = 1 << 20;
        static constexpr int longestSide = 2048;

        ASSERT(!m_recorder);
        if (!m_blurRadius || context.compositeOperation() != CompositeOperator::SourceOver || context.blendMode() != BlendMode::Normal)
            return false;
        auto& canvas = *context.platformContext();
        auto matrix = canvas.getTotalMatrix();
        if (!matrix.isScaleTranslate() || matrix.getScaleX() <= 0 || matrix.getScaleY() <= 0)
            return false;
        float radius = m_blurRadius * std::min(matrix.getScaleX(), matrix.getScaleY());
        int reduction = radius >= 48 ? 8 : radius >= 24 ? 4 : radius >= 4 ? 2 : 0;
        if (!reduction)
            return false;

        auto source = matrix.mapRect(SkRect(m_filter->filterRegion())).roundOut();
        auto bounds = source;
        if (!bounds.intersect(canvas.getDeviceClipBounds()))
            return false;
        auto size = [&] {
            return SkISize::Make((bounds.width() + reduction - 1) / reduction + 2, (bounds.height() + reduction - 1) / reduction + 2);
        };
        while (size().area() > mostPixels || std::max(size().width(), size().height()) > longestSide) {
            reduction *= 2;
            if (radius < 4 * reduction)
                return false;
        }
        m_size = size();
        m_bounds = SkIRect::MakeXYWH(bounds.x() - reduction, bounds.y() - reduction, m_size.width() * reduction, m_size.height() * reduction);
        m_reduction = reduction;
        m_matrix = matrix;

        m_recorder = makeUniqueWithoutFastMallocCheck<SkPictureRecorder>();
        auto* recordingCanvas = m_recorder->beginRecording(SkRect::Make(source));
        recordingCanvas->setMatrix(matrix);
        m_recordingContext = makeUnique<GraphicsContextSkia>(*recordingCanvas, RenderingMode::Accelerated, RenderingPurpose::LayerBacking);
        m_recordingContext->beginRecording(GraphicsContextSkia::RecordingMode::Tile, sk_ref_sp(static_cast<GraphicsContextSkia&>(context).tileGrContext()));
        m_outerGroups = std::exchange(g_recordedGroups, nullptr);
        m_outerRecordedGPUImage = std::exchange(g_recordedGPUImage, false);
        return true;
    }

    std::pair<sk_sp<SkPicture>, bool> endRecording()
    {
        m_recordingContext->endRecording();
        m_recordingContext = nullptr;
        auto picture = m_recorder->finishRecordingAsPicture();
        m_recorder = nullptr;
        bool hasGPUImage = g_recordedGPUImage;
        g_recordedGPUImage = hasGPUImage || m_outerRecordedGPUImage;
        g_recordedGroups = m_outerGroups;
        return { WTF::move(picture), hasGPUImage };
    }

    void drawRecording(GraphicsContext& context)
    {
        auto [picture, hasGPUImage] = endRecording();
        SkMatrix inverse;
        if (!picture || !m_matrix.invert(&inverse))
            return;
        auto drawFiltered = [&](SkCanvas& canvas) {
            SkPaint paint;
            paint.setImageFilter(m_imageFilter);
            canvas.saveLayer(nullptr, &paint);
            canvas.concat(inverse);
            picture->playback(&canvas);
            canvas.restore();
        };
        auto& canvas = *context.platformContext();
        if (hasGPUImage) {
            drawFiltered(canvas);
            return;
        }

        SkPictureRecorder recorder;
        auto* reduced = recorder.beginRecording(SkRect::Make(m_size));
        reduced->scale(1.f / m_reduction, 1.f / m_reduction);
        reduced->translate(-m_bounds.x(), -m_bounds.y());
        reduced->concat(m_matrix);
        drawFiltered(*reduced);
        auto image = SkImages::DeferredFromPicture(recorder.finishRecordingAsPicture(), m_size, nullptr, nullptr, SkImages::BitDepth::kU8, SkColorSpace::MakeSRGB());
        if (!image)
            return;
        canvas.drawImageRect(image, inverse.mapRect(SkRect::Make(m_bounds)), SkSamplingOptions(SkFilterMode::kLinear));
    }

    void beginLayer(GraphicsContext& context, float opacity)
    {
        SkPaint paint;
        paint.setAlphaf(opacity);
        paint.setBlendMode(SkiaUtilities::toSkiaBlendMode(context.blendMode(), context.compositeOperation()));
        paint.setImageFilter(m_imageFilter);
        context.platformContext()->saveLayer(nullptr, &paint);

        context.setCompositeOperation(CompositeOperator::SourceOver, BlendMode::Normal);
        context.setAlpha(1);
        context.clearDropShadow();
    }

    sk_sp<SkImageFilter> m_imageFilter;
    float m_blurRadius { 0 };

    std::unique_ptr<SkPictureRecorder> m_recorder;
    std::unique_ptr<GraphicsContextSkia> m_recordingContext;
    SkMatrix m_matrix;
    SkIRect m_bounds { };
    SkISize m_size { };
    int m_reduction { 1 };
    Vector<SkiaRecordingResult::PhoneGroup>* m_outerGroups { nullptr };
    bool m_outerRecordedGPUImage { false };
};

std::unique_ptr<GraphicsContextSwitcher> createSkiaFilterSwitcher(Filter& filter)
{
    auto imageFilter = SkiaFilterBuilder::build(filter);
    if (!imageFilter)
        return nullptr;
    return makeUnique<SkiaFilterContextSwitcher>(RefPtr { &filter }, WTF::move(*imageFilter));
}

}

#endif
