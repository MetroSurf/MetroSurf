#include "config.h"
#include "PhoneGraphics.h"

#if USE(SKIA) && USE(COORDINATED_GRAPHICS) && defined(METROSURF)

#include "BitmapTexture.h"
#include "BitmapTexturePool.h"
#include "FontCache.h"
#include "GLContext.h"
#include "PlatformDisplay.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkBlurTypes.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkColorFilter.h>
#include <skia/core/SkFont.h>
#include <skia/core/SkFontMgr.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkMaskFilter.h>
#include <skia/core/SkPaint.h>
#include <skia/core/SkPathBuilder.h>
#include <skia/core/SkRRect.h>
#include <skia/core/SkShader.h>
#include <skia/core/SkSurface.h>
#include <skia/core/SkTypeface.h>
#include <skia/effects/SkGradient.h>
#include <skia/effects/SkImageFilters.h>
#include <skia/gpu/ganesh/GrDirectContext.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/NeverDestroyed.h>

namespace WebCore {

static sk_sp<SkTypeface>& warmUpTypeface()
{
    static NeverDestroyed<sk_sp<SkTypeface>> typeface;
    return typeface.get();
}

void prepareTileProgramWarmUp()
{
    for (auto* family : std::initializer_list<const char*> { nullptr, "Segoe WP", "Segoe UI" }) {
        warmUpTypeface() = FontCache::forCurrentThread().fontManager().matchFamilyStyle(family, SkFontStyle::Normal());
        if (warmUpTypeface())
            break;
    }
}

static sk_sp<SkImage> warmUpImage(bool opaque)
{
    auto surface = SkSurfaces::Raster(SkImageInfo::MakeN32(64, 64, opaque ? kOpaque_SkAlphaType : kPremul_SkAlphaType));
    if (!surface)
        return nullptr;
    surface->getCanvas()->clear(opaque ? SK_ColorGRAY : SK_ColorTRANSPARENT);
    SkPaint paint;
    paint.setColor(SK_ColorBLUE);
    surface->getCanvas()->drawRect(SkRect::MakeXYWH(8, 8, 40, 40), paint);
    return surface->makeImageSnapshot();
}

static constexpr unsigned warmUpStepCount = 34;

static void drawWarmUpStep(SkCanvas& canvas, unsigned step)
{
    SkPaint solid;
    solid.setAntiAlias(true);
    solid.setColor(SkColorSetRGB(32, 33, 36));
    SkPaint translucent(solid);
    translucent.setColor(SkColorSetARGB(128, 200, 40, 40));
    const auto box = SkRect::MakeXYWH(10, 10, 100, 80);
    const auto unaligned = SkRect::MakeXYWH(10.3f, 10.4f, 100.5f, 80.6f);
    const auto rounded = SkRRect::MakeRectXY(box, 12, 12);
    const SkSamplingOptions linear(SkFilterMode::kLinear, SkMipmapMode::kNone);
    auto inTwoColors = [&](auto&& draw) {
        draw(solid);
        canvas.translate(3, 5);
        draw(translucent);
    };
    auto drawText = [&](float size, const SkPaint& paint) {
        if (!warmUpTypeface())
            return;
        SkFont font(warmUpTypeface(), size);
        font.setEdging(SkFont::Edging::kAntiAlias);
        font.setSubpixel(true);
        canvas.drawSimpleText("MetroSurf", 9, SkTextEncoding::kUTF8, 12, 60, font, paint);
    };
    auto drawImage = [&](bool opaque, const SkRect& destination, SkCanvas::SrcRectConstraint constraint) {
        SkPaint paint;
        paint.setAntiAlias(true);
        if (auto image = warmUpImage(opaque))
            canvas.drawImageRect(image, SkRect::MakeXYWH(4, 4, 48, 48), destination, linear, &paint, constraint);
    };

    auto gradient = [&](bool opaque, size_t colorCount) {
        const std::array<SkPoint, 2> points { SkPoint::Make(10, 10), SkPoint::Make(10, 90) };
        std::array<SkColor4f, 5> colors;
        std::array<float, 5> positions;
        for (size_t i = 0; i < colorCount; ++i) {
            float position = static_cast<float>(i) / (colorCount - 1);
            positions[i] = position * position;
            colors[i] = { position, 0.5f * (i % 2), 1 - position, opaque || i ? 1.f : 0.f };
        }
        SkGradient::Interpolation interpolation;
        interpolation.fInPremul = SkGradient::Interpolation::InPremul::kYes;
        interpolation.fColorSpace = SkGradient::Interpolation::ColorSpace::kSRGB;
        SkPaint paint;
        paint.setAntiAlias(true);
        SkMatrix matrix = SkMatrix::I();
        paint.setShader(SkShaders::LinearGradient(points.data(), { { std::span { colors }.first(colorCount), std::span { positions }.first(colorCount), SkTileMode::kClamp }, interpolation }, &matrix));
        return paint;
    };
    SkRRect unevenCorners;
    unevenCorners.setNinePatch(box, 20, 10, 19, 11);

    switch (step) {
    case 0:
        inTwoColors([&](const SkPaint& paint) { canvas.drawRect(box, paint); });
        break;
    case 1:
        inTwoColors([&](const SkPaint& paint) { drawText(16, paint); });
        break;
    case 2:
        inTwoColors([&](const SkPaint& paint) { canvas.drawRect(unaligned, paint); });
        break;
    case 3:
        drawImage(true, box, SkCanvas::kFast_SrcRectConstraint);
        drawImage(false, box, SkCanvas::kFast_SrcRectConstraint);
        break;
    case 4:
        drawImage(true, unaligned, SkCanvas::kStrict_SrcRectConstraint);
        drawImage(false, box, SkCanvas::kStrict_SrcRectConstraint);
        break;
    case 5:
        inTwoColors([&](const SkPaint& paint) { canvas.drawRRect(rounded, paint); });
        break;
    case 6: {
        const std::array<SkVector, 4> radii { SkVector { 12, 12 }, SkVector { 12, 12 }, SkVector { 0, 0 }, SkVector { 0, 0 } };
        SkRRect topOnly;
        topOnly.setRectRadii(box, radii.data());
        canvas.drawRRect(topOnly, solid);
        break;
    }
    case 7:
        canvas.drawDRRect(SkRRect::MakeRect(box), SkRRect::MakeRect(box.makeInset(1, 1)), solid);
        break;
    case 8: {
        SkPaint shadow(translucent);
        shadow.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, 4, true));
        canvas.drawRect(box, shadow);
        break;
    }
    case 9: {
        SkPathBuilder path;
        path.moveTo(20, 20);
        path.lineTo(60, 24);
        path.lineTo(40, 70);
        path.close();
        canvas.drawPath(path.detach(), solid);
        break;
    }
    case 10:
        canvas.saveLayerAlphaf(&box, 0.5f);
        canvas.drawRect(box, solid);
        drawImage(true, box, SkCanvas::kFast_SrcRectConstraint);
        canvas.restore();
        break;
    case 11:
        canvas.drawRRect(SkRRect::MakeRectXY(box, 20, 10), solid);
        break;
    case 12: {
        SkPaint shadow(translucent);
        shadow.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, 4, true));
        canvas.drawRRect(rounded, shadow);
        break;
    }
    case 13:
        if (auto image = warmUpImage(false)) {
            SkPaint paint(solid);
            paint.setShader(image->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat, linear));
            canvas.drawRect(SkRect::MakeXYWH(0, 0, 200, 200), paint);
        }
        break;
    case 14:
        if (auto image = warmUpImage(false)) {
            SkPaint paint(solid);
            paint.setAlphaf(0.5f);
            paint.setShader(image->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat, linear));
            canvas.drawRect(SkRect::MakeXYWH(0, 0, 200, 200), paint);
        }
        break;
    case 15:
    case 16: {
        SkPathBuilder star;
        star.moveTo(60, 8);
        star.lineTo(85, 90);
        star.lineTo(12, 38);
        star.lineTo(108, 38);
        star.lineTo(35, 90);
        star.close();
        canvas.clipPath(star.detach(), true);
        if (step == 16)
            canvas.clipRRect(SkRRect::MakeRectXY(box, 20, 10), true);
        drawImage(false, unaligned, SkCanvas::kFast_SrcRectConstraint);
        break;
    }
    case 17:
        canvas.clipRRect(SkRRect::MakeRectXY(box, 20, 10), SkClipOp::kDifference, true);
        canvas.drawRRect(SkRRect::MakeRectXY(box.makeOutset(6, 6), 26, 16), solid);
        break;
    case 18:
        canvas.clipRRect(SkRRect::MakeOval(SkRect::MakeXYWH(10, 10, 80, 80)), true);
        canvas.clipRRect(SkRRect::MakeOval(SkRect::MakeXYWH(14, 12, 80, 80)), true);
        canvas.drawRRect(SkRRect::MakeRectXY(box, 20, 10), solid);
        break;
    case 19:
        canvas.clipRect(unaligned, SkClipOp::kDifference, true);
        inTwoColors([&](const SkPaint& paint) { canvas.drawRect(box.makeOutset(8, 8), paint); });
        break;
    case 20:
    case 21: {
        auto tileMode = step == 20 ? SkTileMode::kDecal : SkTileMode::kClamp;
        for (float sigma : { 2.f, 10.f }) {
            SkPaint blur;
            blur.setImageFilter(SkImageFilters::Blur(sigma, sigma, tileMode, nullptr));
            canvas.saveLayer(nullptr, &blur);
            drawImage(true, box, SkCanvas::kFast_SrcRectConstraint);
            canvas.restore();
        }
        break;
    }
    case 22:
        for (auto& destination : { box, unaligned }) {
            if (auto image = warmUpImage(false)) {
                SkPaint paint;
                paint.setAntiAlias(true);
                paint.setColorFilter(SkColorFilters::Blend(SkColorSetRGB(32, 33, 36), SkBlendMode::kSrcIn));
                canvas.drawImageRect(image, SkRect::MakeXYWH(4, 4, 48, 48), destination, linear, &paint, SkCanvas::kFast_SrcRectConstraint);
            }
        }
        break;
    case 23: {
        SkPaint shadow(translucent);
        shadow.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, 4, true));
        canvas.clipRRect(rounded, SkClipOp::kDifference, true);
        canvas.drawRRect(rounded.makeOffset(0, 3), shadow);
        break;
    }
    case 24:
        canvas.clipRRect(SkRRect::MakeOval(SkRect::MakeXYWH(10, 10, 80, 80)), true);
        drawImage(true, box, SkCanvas::kFast_SrcRectConstraint);
        drawImage(false, unaligned, SkCanvas::kStrict_SrcRectConstraint);
        break;
    case 25: {
        SkPathBuilder shape;
        shape.moveTo(60, 8);
        shape.lineTo(85, 90);
        shape.lineTo(12, 38);
        shape.lineTo(108, 38);
        shape.close();
        canvas.clipPath(shape.detach(), true);
        if (auto image = warmUpImage(false)) {
            SkPaint paint(solid);
            paint.setShader(image->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat, linear));
            canvas.drawRect(unaligned, paint);
        }
        break;
    }
    case 26:
        canvas.clipRRect(SkRRect::MakeRectXY(box, 20, 10), SkClipOp::kDifference, true);
        if (auto image = warmUpImage(false)) {
            SkPaint paint(solid);
            paint.setShader(image->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat, linear));
            canvas.drawRRect(SkRRect::MakeRectXY(box.makeOutset(6, 6), 26, 16), paint);
        }
        break;
    case 27: {
        const std::array<SkVector, 4> radii { SkVector { 12, 8 }, SkVector { 6, 8 }, SkVector { 6, 14 }, SkVector { 12, 14 } };
        SkRRect uneven;
        uneven.setRectRadii(box, radii.data());
        const auto oval = SkRRect::MakeRectXY(box, 20, 10);
        SkPaint shadow(translucent);
        shadow.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, 4, true));
        for (auto& [shape, clip] : { std::pair { oval, rounded }, std::pair { oval, oval }, std::pair { uneven, uneven } }) {
            canvas.save();
            canvas.clipRRect(clip, SkClipOp::kDifference, true);
            canvas.drawRRect(shape.makeOffset(0, 3), shadow);
            canvas.restore();
        }
        break;
    }
    case 28:
    case 29:
        canvas.scale(1.6f, 1.6f);
        for (unsigned colorCount : { 2, 3, 5 })
            canvas.drawRect(step == 28 ? box : unaligned, gradient(true, colorCount));
        canvas.drawRect(step == 28 ? box : unaligned, gradient(false, 2));
        break;
    case 30:
    case 31:
        canvas.scale(1.6f, 1.6f);
        if (step == 31)
            drawImage(true, unaligned, SkCanvas::kFast_SrcRectConstraint);
        canvas.clipRRect(unevenCorners, true);
        drawImage(true, step == 30 ? box : unaligned, SkCanvas::kFast_SrcRectConstraint);
        drawImage(false, step == 30 ? box : unaligned, SkCanvas::kFast_SrcRectConstraint);
        inTwoColors([&](const SkPaint& paint) { canvas.drawRect(step == 30 ? box : unaligned, paint); });
        if (step == 30)
            drawText(16, solid);
        break;
    case 32: {
        canvas.scale(1.6f, 1.6f);
        inTwoColors([&](const SkPaint& paint) { canvas.drawOval(SkRect::MakeXYWH(10, 10, 60, 60), paint); });
        inTwoColors([&](const SkPaint& paint) { canvas.drawOval(SkRect::MakeXYWH(10, 10, 80, 50), paint); });
        SkPaint frame(solid);
        frame.setAntiAlias(false);
        frame.setStyle(SkPaint::kStroke_Style);
        frame.setStrokeWidth(1);
        canvas.drawRect(box, frame);
        break;
    }
    case 33: {
        canvas.scale(1.6f, 1.6f);
        SkPaint shadow(translucent);
        shadow.setMaskFilter(SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, 5, true));
        canvas.clipRRect(unevenCorners, SkClipOp::kDifference, true);
        canvas.drawRRect(unevenCorners.makeOffset(0, 3), shadow);
        break;
    }
    }
}

bool warmUpTilePrograms(unsigned stepIndex)
{
    if (stepIndex >= warmUpStepCount)
        return false;
    auto& display = PlatformDisplay::sharedDisplay();
    auto* skiaContext = display.skiaGLContext();
    auto* compositorContext = GLContext::current();
    if (!skiaContext || !compositorContext || !skiaContext->makeContextCurrent())
        return false;
    auto* grContext = display.skiaGrContext();
    Ref texture = BitmapTexturePool::singleton().acquireTexture({ 256, 256 }, { BitmapTexture::Flags::SupportsAlpha });
    phoneBeginSkiaGL(grContext);
    auto surface = texture->createSkiaSurface(grContext);
    if (surface) {
        auto& canvas = *surface->getCanvas();
        canvas.save();
        canvas.clipRect(SkRect::MakeWH(256, 256));
        canvas.clear(SkColors::kTransparent);
        drawWarmUpStep(canvas, stepIndex);
        canvas.restoreToCount(1);
        grContext->flushAndSubmit(GrSyncCpu::kNo);
    }
    phoneEndSkiaGL(grContext);
    compositorContext->makeContextCurrent();
    if (stepIndex + 1 == warmUpStepCount)
        warmUpTypeface() = nullptr;
    return surface && stepIndex + 1 < warmUpStepCount;
}

}

#endif
