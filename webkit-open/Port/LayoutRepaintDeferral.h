/*
 * Copyright (C) 2000 Lars Knoll (knoll@kde.org)
 *           (C) 2000 Antti Koivisto (koivisto@kde.org)
 *           (C) 2000 Dirk Mueller (mueller@kde.org)
 *           (C) 2004 Allan Sandfeld Jensen (kde@carewolf.com)
 * Copyright (C) 2003-2025 Apple Inc. All rights reserved.
 * Copyright (C) 2009 Google Inc. All rights reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 *
 */

#pragma once

#if defined(METROSURF)

#include "RenderBox.h"
#include <wtf/WeakHashMap.h>

namespace WebCore {

class RenderLayerModelObject;
class RenderView;

class LayoutRepaintDeferral {
    WTF_MAKE_NONCOPYABLE(LayoutRepaintDeferral);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    explicit LayoutRepaintDeferral(const RenderElement&);
    ~LayoutRepaintDeferral() { finish(); }
    void finish();

    static void begin(const RenderElement&);
    static LayoutRepaintDeferral* active(const RenderObject&);

    bool hasRects(const RenderElement&) const;
    void addRects(RenderElement&, const RenderLayerModelObject* repaintContainer, const RenderObject::RepaintRects&, RequiresFullRepaint, RepaintOutlineBounds);
    void noteMovedAncestor(const RenderElement&);
    void addMove(RenderBox&, const LayoutRect& oldRect);
    void addRepaint(const RenderObject&, std::optional<LayoutRect>, RenderObject::ClipRepaintToLayer, RenderObject::ForceRepaint, std::optional<LayoutBoxExtent>);

private:
    struct Rects {
        SingleThreadWeakPtr<const RenderLayerModelObject> repaintContainer;
        RenderObject::RepaintRects oldRects;
        RequiresFullRepaint requiresFullRepaint { RequiresFullRepaint::No };
        RepaintOutlineBounds outlineBounds { RepaintOutlineBounds::Yes };
    };
    struct Move {
        LayoutRect oldRect;
        bool alwaysRepaints { false };
    };
    struct Repaint {
        SingleThreadWeakPtr<const RenderObject> renderer;
        std::optional<LayoutRect> rect;
        RenderObject::ClipRepaintToLayer clipToLayer;
        RenderObject::ForceRepaint force;
        std::optional<LayoutBoxExtent> outsets;
    };

    static LayoutRepaintDeferral* s_current;

    const RenderView& m_view;
    bool m_isCurrent { false };
    bool m_isActive { false };
    SingleThreadWeakHashMap<RenderElement, Rects> m_rects;
    SingleThreadWeakHashMap<RenderBox, Move> m_moves;
    Vector<Repaint> m_repaints;
};

}

#endif
