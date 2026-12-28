#include "config.h"
#include "LayoutRepaintDeferral.h"

#if defined(METROSURF)

#include "RenderBoxInlines.h"
#include "RenderElement.h"
#include "RenderLayerModelObject.h"
#include "RenderObjectInlines.h"
#include "RenderView.h"

namespace WebCore {

LayoutRepaintDeferral* LayoutRepaintDeferral::s_current;

LayoutRepaintDeferral::LayoutRepaintDeferral(const RenderElement& renderer)
    : m_view(renderer.view())
{
    if (!s_current) {
        s_current = this;
        m_isCurrent = true;
    }
}

void LayoutRepaintDeferral::begin(const RenderElement& renderer)
{
    if (s_current && &s_current->m_view == &renderer.view())
        s_current->m_isActive = true;
}

LayoutRepaintDeferral* LayoutRepaintDeferral::active(const RenderObject& renderer)
{
    return s_current && s_current->m_isActive && &s_current->m_view == &renderer.view() ? s_current : nullptr;
}

bool LayoutRepaintDeferral::hasRects(const RenderElement& renderer) const
{
    return m_rects.contains(renderer);
}

void LayoutRepaintDeferral::addRects(RenderElement& renderer, const RenderLayerModelObject* repaintContainer, const RenderObject::RepaintRects& oldRects, RequiresFullRepaint requiresFullRepaint, RepaintOutlineBounds outlineBounds)
{
    auto& rects = m_rects.add(renderer, Rects { repaintContainer, oldRects, requiresFullRepaint, outlineBounds }).iterator->value;
    if (requiresFullRepaint == RequiresFullRepaint::Yes)
        rects.requiresFullRepaint = RequiresFullRepaint::Yes;
}

void LayoutRepaintDeferral::noteMovedAncestor(const RenderElement& renderer)
{
    if (m_moves.isEmptyIgnoringNullReferences())
        return;
    for (CheckedPtr ancestor = renderer.parent(); ancestor; ancestor = ancestor->parent()) {
        CheckedPtr box = dynamicDowncast<RenderBox>(ancestor.get());
        if (!box)
            continue;
        auto move = m_moves.find(*box);
        if (move == m_moves.end())
            continue;
        move->value.alwaysRepaints = true;
        if (auto rects = m_rects.find(*box); rects != m_rects.end())
            rects->value.requiresFullRepaint = RequiresFullRepaint::Yes;
    }
}

void LayoutRepaintDeferral::addMove(RenderBox& box, const LayoutRect& oldRect)
{
    m_moves.add(box, Move { oldRect });
}

void LayoutRepaintDeferral::addRepaint(const RenderObject& renderer, std::optional<LayoutRect> rect, RenderObject::ClipRepaintToLayer clipToLayer, RenderObject::ForceRepaint force, std::optional<LayoutBoxExtent> outsets)
{
    m_repaints.append({ renderer, rect, clipToLayer, force, outsets });
}

void LayoutRepaintDeferral::finish()
{
    if (!std::exchange(m_isCurrent, false))
        return;
    s_current = nullptr;
    if (!std::exchange(m_isActive, false))
        return;

    for (auto [box, move] : m_moves) {
        if (move.alwaysRepaints && move.oldRect.location() == box.location())
            box.repaint();
        else
            box.repaintDuringLayoutIfMoved(move.oldRect);
    }
    for (auto [renderer, rects] : m_rects) {
        auto newRects = renderer.rectsForRepaintingAfterLayout(rects.repaintContainer.get(), rects.requiresFullRepaint == RequiresFullRepaint::Yes ? RepaintOutlineBounds::No : rects.outlineBounds);
        renderer.repaintAfterLayoutIfNeeded(SingleThreadWeakPtr<const RenderLayerModelObject> { rects.repaintContainer }, rects.requiresFullRepaint, rects.oldRects, newRects);
    }
    for (auto& repaint : m_repaints) {
        CheckedPtr renderer = repaint.renderer.get();
        if (!renderer)
            continue;
        if (repaint.rect)
            renderer->repaintRectangle(*repaint.rect, repaint.clipToLayer, repaint.force, repaint.outsets);
        else
            renderer->repaint(repaint.force);
    }
}

}

#endif
