/*
 * Copyright (C) 2004, 2006, 2007 Apple Inc. All rights reserved.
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
#include "RenderHTMLCanvas.h"

#include "CanvasRenderingContext2DBase.h"
#include "CanvasRenderingContext.h"
#include "Document.h"
#include "GraphicsContext.h"
#include "HTMLCanvasElement.h"
#include "HTMLNames.h"
#include "ImageQualityController.h"
#include "LocalFrame.h"
#include "LocalFrameView.h"
#include "Page.h"
#include "PaintInfo.h"
#include "RenderBoxInlines.h"
#include "RenderBoxModelObjectInlines.h"
#include "RenderLayer.h"
#include "RenderLayerBacking.h"
#include "RenderLayerCompositor.h"
#include "RenderObjectInlines.h"
#include "RenderView.h"
#include "StyleComputedStyle+GettersInlines.h"
#include <wtf/NeverDestroyed.h>
#include <wtf/SetForScope.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/WeakHashSet.h>

namespace WebCore {

using namespace HTMLNames;

WTF_MAKE_TZONE_ALLOCATED_IMPL(RenderHTMLCanvas);

RenderHTMLCanvas::RenderHTMLCanvas(HTMLCanvasElement& element, Style::ComputedStyle&& style)
    : RenderReplaced(Type::HTMLCanvas, element, WTF::move(style), element.size())
{
    ASSERT(isRenderHTMLCanvas());
}

RenderHTMLCanvas::~RenderHTMLCanvas() = default;

HTMLCanvasElement& NODELETE RenderHTMLCanvas::canvasElement() const
{
    return downcast<HTMLCanvasElement>(nodeForNonAnonymous());
}

bool RenderHTMLCanvas::requiresLayer() const
{
    if (RenderReplaced::requiresLayer())
        return true;

    return canvasCompositingStrategy(*this) != CanvasPaintedToEnclosingLayer;
}

void RenderHTMLCanvas::paintReplaced(PaintInfo& paintInfo, const LayoutPoint& paintOffset)
{
    ASSERT(!isSkippedContentRoot(*this));

    GraphicsContext& context = paintInfo.context();

    LayoutRect contentBoxRect = this->contentBoxRect();

    if (context.detectingContentfulPaint()) {
        if (!context.contentfulPaintDetected() && protect(canvasElement())->renderingContext())
            context.setContentfulPaintDetected();
        return;
    }

#if defined(METROSURF)
    m_wasPainted = true;
#endif

    contentBoxRect.moveBy(paintOffset);
    LayoutRect replacedContentRect = this->replacedContentRect();
    replacedContentRect.moveBy(paintOffset);

    LayoutRect paintRect = computePaintRectForObjectViewBox(replacedContentRect);

    // Not allowed to overflow the content box. Snap before testing containment so that
    // pixel-snapping can't push paintRect outside contentBoxRect without a clip being applied
    // (or vice versa).
    IntRect snappedContentBoxRect = snappedIntRect(contentBoxRect);
    bool clip = !snappedContentBoxRect.contains(snappedIntRect(paintRect));
    GraphicsContextStateSaver stateSaver(context, clip);
    if (clip)
        context.clip(snappedContentBoxRect);

    if (paintInfo.phase == PaintPhase::Foreground)
        protect(page())->addRelevantRepaintedObject(*this, intersection(replacedContentRect, contentBoxRect));

    InterpolationQualityMaintainer interpolationMaintainer(context, ImageQualityController::interpolationQualityFromStyle(style()));

    Ref canvasEl = canvasElement();
    canvasEl->setIsSnapshotting(paintInfo.paintBehavior.contains(PaintBehavior::Snapshotting));
    canvasEl->paint(context, paintRect);
    canvasEl->setIsSnapshotting(false);
}

#if defined(METROSURF)
bool RenderHTMLCanvas::paintsNothing(const RenderObject& object)
{
    auto* renderer = dynamicDowncast<RenderHTMLCanvas>(object);
    if (!renderer)
        return false;

    if (renderer->hasVisibleBoxDecorations() || renderer->hasOutline() || renderer->hasFilter() || renderer->hasBackdropFilter()
        || renderer->hasMask() || renderer->hasReflection() || renderer->pseudoElementRenderer(PseudoElementType::Backdrop) || renderer->selectionState() != HighlightState::None)
        return false;

    RefPtr context = renderer->canvasElement().renderingContext();
    if (!context)
        return true;
    RefPtr context2D = dynamicDowncast<CanvasRenderingContext2DBase>(*context);
    return context2D && !context2D->hasEverDrawn();
}

static SingleThreadWeakHashSet<RenderHTMLCanvas>& deferredRepaints()
{
    static NeverDestroyed<SingleThreadWeakHashSet<RenderHTMLCanvas>> canvases;
    return canvases.get();
}

static bool isIssuingDeferredRepaints;

bool RenderHTMLCanvas::deferFirstRepaint(const RenderObject& object, const RenderLayerModelObject* repaintContainer)
{
    auto* canvas = dynamicDowncast<RenderHTMLCanvas>(object);
    if (!canvas || canvas->m_wasPainted || isIssuingDeferredRepaints || repaintContainer == canvas)
        return false;
    if (!canvas->hasLayer() || canvas->renderTreeBeingDestroyed() || canvas->view().printing())
        return false;
    if (canvas->hasVisibleBoxDecorations() || canvas->hasOutline() || canvas->hasReflection())
        return false;
    deferredRepaints().add(const_cast<RenderHTMLCanvas&>(*canvas));
    canvas->view().compositor().scheduleCompositingLayerUpdate();
    return true;
}

void RenderHTMLCanvas::issueDeferredRepaints(const RenderView& view)
{
    if (isIssuingDeferredRepaints || deferredRepaints().isEmptyIgnoringNullReferences())
        return;
    Vector<SingleThreadWeakPtr<RenderHTMLCanvas>> canvases;
    for (auto& canvas : deferredRepaints()) {
        if (&canvas.view() == &view)
            canvases.append(canvas);
    }
    SetForScope issuing(isIssuingDeferredRepaints, true);
    for (auto& canvas : canvases) {
        if (!canvas)
            continue;
        deferredRepaints().remove(*canvas);
        bool hasOwnTiles = canvas->hasLayer() && canvas->layer()->isComposited() && !canvas->layer()->backing()->paintsIntoCompositedAncestor() && !canvas->layer()->backing()->paintsIntoWindow();
        if (!hasOwnTiles)
            canvas->repaint();
    }
}
#endif

void RenderHTMLCanvas::canvasSizeChanged()
{
    IntSize canvasSize = canvasElement().size();
    LayoutSize zoomedSize(canvasSize.width() * style().usedZoom(), canvasSize.height() * style().usedZoom());

    if (zoomedSize == intrinsicSize())
        return;

    setIntrinsicSize(zoomedSize);

    if (!parent())
        return;
    setNeedsLayoutIfNeededAfterIntrinsicSizeChange();
}

void RenderHTMLCanvas::styleDidChange(Style::Difference difference, const Style::ComputedStyle* oldStyle)
{
    RenderReplaced::styleDidChange(difference, oldStyle);

    if (!oldStyle || style().dynamicRangeLimit() != oldStyle->dynamicRangeLimit())
        protect(canvasElement())->dynamicRangeLimitDidChange(style().dynamicRangeLimit().toPlatformDynamicRangeLimit());
}

} // namespace WebCore
