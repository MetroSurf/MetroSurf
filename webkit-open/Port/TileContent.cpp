#include "config.h"
#include "TileContent.h"

#if USE(SKIA) && USE(COORDINATED_GRAPHICS) && defined(METROSURF)

WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkBlender.h>
#include <skia/core/SkCanvas.h>
#include <skia/core/SkColorFilter.h>
#include <skia/core/SkImage.h>
#include <skia/core/SkPath.h>
#include <skia/core/SkPicture.h>
#include <skia/core/SkRRect.h>
#include <skia/core/SkRegion.h>
#include <skia/core/SkShader.h>
#include <skia/utils/SkNWayCanvas.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#include <wtf/Vector.h>

namespace WebCore {

class TileContentDetector final : public SkNWayCanvas, public SkPicture::AbortCallback {
public:
    TileContentDetector(const IntSize& size, const SkRect& area, bool wantsOpacity)
        : SkNWayCanvas(size.width(), size.height())
        , m_area(area.makeInset(0.01f, 0.01f))
        , m_wantsOpacity(wantsOpacity)
    {
    }

    CoordinatedAcceleratedTileBuffer::PhoneContent content() const
    {
        return { !m_draws, m_isCovered && !m_mayUncover, m_draws || !m_isCovered ? 0 : m_color };
    }
    bool abort() final { return m_draws && (!m_wantsOpacity || m_mayUncover); }

private:
    struct State {
        bool isInLayer { false };
        bool isClipped { false };
    };

    void draws(bool keepsOpacity)
    {
        m_draws = true;
        if (!keepsOpacity)
            m_mayUncover = true;
    }
    void draws(const SkPaint* paint) { draws(!paint || paint->isSrcOver()); }
    void drawsIn(const SkRect& bounds, const SkPaint* paint)
    {
        if (paint && paint->nothingToDraw())
            return;
        SkRect storage;
        if (!paint)
            storage = bounds;
        else if (paint->canComputeFastBounds())
            storage = paint->computeFastBounds(bounds, &storage);
        else
            return draws(paint);
        if (!quickReject(storage))
            draws(paint);
    }

    bool fills(const SkPaint& paint) const
    {
        auto mode = paint.asBlendMode();
        return !m_state.isInLayer && !m_state.isClipped && mode && (*mode == SkBlendMode::kSrcOver || *mode == SkBlendMode::kSrc)
            && paint.getStyle() == SkPaint::kFill_Style && SkColorGetA(paint.getColor()) == 255 && paint.getAlphaf() == 1
            && !paint.getShader() && !paint.getColorFilter() && !paint.getMaskFilter() && !paint.getPathEffect() && !paint.getImageFilter();
    }
    void covers(const SkPaint& paint)
    {
        m_color = paint.getColor();
        m_isCovered = true;
        m_draws = false;
        m_mayUncover = false;
    }
    static bool erases(const SkPaint& paint)
    {
        auto mode = paint.asBlendMode();
        return mode && (*mode == SkBlendMode::kClear || (*mode == SkBlendMode::kSrc && !paint.getAlphaf()))
            && paint.getStyle() == SkPaint::kFill_Style
            && !paint.getShader() && !paint.getColorFilter() && !paint.getMaskFilter() && !paint.getPathEffect() && !paint.getImageFilter();
    }
    void erase(bool all)
    {
        if (all && !m_state.isInLayer && !m_state.isClipped) {
            m_color = 0;
            m_isCovered = false;
            m_draws = false;
            m_mayUncover = false;
        } else if (m_draws || m_isCovered)
            draws(false);
    }
    bool containsArea(const SkRect& rect) const
    {
        auto matrix = getTotalMatrix();
        return matrix.isScaleTranslate() && matrix.mapRect(rect).contains(m_area);
    }
    bool containsArea(const SkRRect& rect) const
    {
        SkRRect mapped;
        auto matrix = getTotalMatrix();
        return matrix.isScaleTranslate() && rect.transform(matrix, &mapped) && mapped.contains(m_area);
    }

    void willSave() final
    {
        m_states.append(m_state);
        SkNWayCanvas::willSave();
    }
    void willRestore() final
    {
        if (!m_states.isEmpty())
            m_state = m_states.takeLast();
        SkNWayCanvas::willRestore();
    }
    SaveLayerStrategy getSaveLayerStrategy(const SaveLayerRec& rec) final
    {
        m_states.append(m_state);
        m_state.isInLayer = true;
        if (rec.fBackdrop || (rec.fPaint && (rec.fPaint->getImageFilter() || rec.fPaint->getColorFilter() || !rec.fPaint->isSrcOver())))
            draws(false);
        return SkNWayCanvas::getSaveLayerStrategy(rec);
    }
    bool onDoSaveBehind(const SkRect* bounds) final
    {
        draws(false);
        return SkNWayCanvas::onDoSaveBehind(bounds);
    }

    void onClipRect(const SkRect& rect, SkClipOp op, ClipEdgeStyle style) final
    {
        if (op != SkClipOp::kIntersect || !containsArea(rect))
            m_state.isClipped = true;
        SkNWayCanvas::onClipRect(rect, op, style);
    }
    void onClipRRect(const SkRRect& rect, SkClipOp op, ClipEdgeStyle style) final
    {
        if (op != SkClipOp::kIntersect || !containsArea(rect))
            m_state.isClipped = true;
        SkNWayCanvas::onClipRRect(rect, op, style);
    }
    void onClipPath(const SkPath& path, SkClipOp op, ClipEdgeStyle style) final
    {
        m_state.isClipped = true;
        SkNWayCanvas::onClipPath(path, op, style);
    }
    void onClipShader(sk_sp<SkShader> shader, SkClipOp op) final
    {
        m_state.isClipped = true;
        SkNWayCanvas::onClipShader(WTF::move(shader), op);
    }
    void onClipRegion(const SkRegion& region, SkClipOp op) final
    {
        m_state.isClipped = true;
        SkNWayCanvas::onClipRegion(region, op);
    }
    void onResetClip() final
    {
        m_state.isClipped = true;
        SkNWayCanvas::onResetClip();
    }

    void onDrawPaint(const SkPaint& paint) final
    {
        if (paint.nothingToDraw())
            return;
        if (fills(paint))
            covers(paint);
        else if (erases(paint))
            erase(true);
        else
            draws(&paint);
    }
    void onDrawRect(const SkRect& rect, const SkPaint& paint) final
    {
        if (fills(paint) && containsArea(rect))
            covers(paint);
        else if (erases(paint))
            erase(containsArea(rect));
        else
            drawsIn(rect, &paint);
    }
    void onDrawRRect(const SkRRect& rect, const SkPaint& paint) final
    {
        if (fills(paint) && containsArea(rect))
            covers(paint);
        else
            drawsIn(rect.getBounds(), &paint);
    }
    void onDrawDRRect(const SkRRect& outer, const SkRRect&, const SkPaint& paint) final { drawsIn(outer.getBounds(), &paint); }
    void onDrawOval(const SkRect& rect, const SkPaint& paint) final { drawsIn(rect, &paint); }
    void onDrawImageRect2(const SkImage*, const SkRect&, const SkRect& rect, const SkSamplingOptions&, const SkPaint* paint, SrcRectConstraint) final { drawsIn(rect, paint); }

    void onDrawArc(const SkRect&, SkScalar, SkScalar, bool, const SkPaint& paint) final { draws(&paint); }
    void onDrawAtlas2(const SkImage*, const SkRSXform[], const SkRect[], const SkColor[], int, SkBlendMode, const SkSamplingOptions&, const SkRect*, const SkPaint*) final { draws(false); }
    void onDrawBehind(const SkPaint&) final { draws(false); }
    void onDrawDrawable(SkDrawable*, const SkMatrix*) final { draws(false); }
    void onDrawEdgeAAImageSet2(const ImageSetEntry[], int, const SkPoint[], const SkMatrix[], const SkSamplingOptions&, const SkPaint* paint, SrcRectConstraint) final { draws(paint); }
    void onDrawEdgeAAQuad(const SkRect&, const SkPoint[4], QuadAAFlags, const SkColor4f&, SkBlendMode mode) final { draws(mode == SkBlendMode::kSrcOver); }
    void onDrawGlyphRunList(const sktext::GlyphRunList&, const SkPaint& paint) final { draws(&paint); }
    void onDrawImage2(const SkImage*, SkScalar, SkScalar, const SkSamplingOptions&, const SkPaint* paint) final { draws(paint); }
    void onDrawImageLattice2(const SkImage*, const Lattice&, const SkRect&, SkFilterMode, const SkPaint* paint) final { draws(paint); }
    void onDrawPatch(const SkPoint[12], const SkColor[4], const SkPoint[4], SkBlendMode, const SkPaint&) final { draws(false); }
    void onDrawPath(const SkPath&, const SkPaint& paint) final { draws(&paint); }
    void onDrawPicture(const SkPicture*, const SkMatrix*, const SkPaint*) final { draws(false); }
    void onDrawPoints(PointMode, size_t, const SkPoint[], const SkPaint& paint) final { draws(&paint); }
    void onDrawRegion(const SkRegion&, const SkPaint& paint) final { draws(&paint); }
    void onDrawShadowRec(const SkPath&, const SkDrawShadowRec&) final { draws(true); }
    void onDrawSlug(const sktext::gpu::Slug*, const SkPaint& paint) final { draws(&paint); }
    void onDrawTextBlob(const SkTextBlob*, SkScalar, SkScalar, const SkPaint& paint) final { draws(&paint); }
    void onDrawVerticesObject(const SkVertices*, SkBlendMode, const SkPaint&) final { draws(false); }
    void onDrawMesh(const SkMesh&, sk_sp<SkBlender>, const SkPaint&) final { draws(false); }

    SkRect m_area;
    bool m_wantsOpacity { false };
    bool m_draws { false };
    bool m_isCovered { false };
    bool m_mayUncover { false };
    uint32_t m_color { 0 };
    State m_state;
    Vector<State, 16> m_states;
};

CoordinatedAcceleratedTileBuffer::PhoneContent tileContent(const SkPicture& picture, const IntSize& tileSize, const SkRect& area, const IntSize& offset, bool wantsOpacity)
{
    TileContentDetector detector(tileSize, area, wantsOpacity);
    detector.clipRect(area);
    detector.translate(offset.width(), offset.height());
    picture.playback(&detector, &detector);
    return detector.content();
}

}

#endif
