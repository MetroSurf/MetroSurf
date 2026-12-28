#include "config.h"
#include "PercentageHeightBasis.h"

#if defined(METROSURF)

#include "LocalFrameView.h"
#include "LocalFrameViewLayoutContext.h"
#include "RenderBlock.h"
#include "RenderBoxInlines.h"
#include "RenderElementInlines.h"
#include "RenderElementStyleInlines.h"
#include "RenderObjectInlines.h"
#include "RenderView.h"
#include <wtf/NeverDestroyed.h>
#include <wtf/WeakHashMap.h>

namespace WebCore {

namespace PercentageHeightBasis {

using Basis = std::optional<std::optional<LayoutUnit>>;

struct Remembered {
    Basis own;
    Basis offered;
};

static SingleThreadWeakHashMap<const RenderBox, Remembered>& rememberedBases()
{
    static NeverDestroyed<SingleThreadWeakHashMap<const RenderBox, Remembered>> map;
    return map;
}

static bool canRemember(const RenderBox& box)
{
    return !box.document().inQuirksMode() && box.isHorizontalWritingMode() && box.fragmentedFlowState() == RenderObject::FragmentedFlowState::NotInsideFlow;
}

static Basis ownBasis(const RenderBox& box)
{
    if (!canRemember(box) || box.isOutOfFlowPositioned() || box.isGridItem() || box.isRenderTableCell())
        return { };
    auto& style = box.style();
    if (style.logicalHeight().isStretch() || style.logicalMinHeight().isStretch() || style.logicalMaxHeight().isStretch())
        return { };

    CheckedPtr container = box.containingBlock();
    while (container && !is<RenderView>(*container) && container->shouldSkipForPercentageResolution()) {
        if (container->style().display() != Style::DisplayType::BlockFlow && container->style().display() != Style::DisplayType::InlineFlowRoot)
            return { };
        container = container->containingBlock();
    }
    if (!container || !container->isHorizontalWritingMode() || container->isRenderTableCell())
        return { };
    if (is<RenderView>(*container) && box.view().frameView().isAutoSizeEnabled())
        return { };

    if (box.isRenderReplaced()) {
        for (CheckedPtr ancestor = container; ancestor && !is<RenderView>(*ancestor) && (ancestor->style().logicalHeight().isAuto() || ancestor->style().logicalHeight().isPercentOrCalculated()); ancestor = ancestor->containingBlock()) {
            if (ancestor->isRenderTableCell())
                return { };
        }
    }

    if (box.isFlexItem() && box.view().frameView().layoutContext().isPercentHeightResolveDisabledFor(box))
        return Basis { std::in_place, std::nullopt };
    return Basis { std::in_place, container->availableLogicalHeightForPercentageComputation() };
}

static Basis offeredBasis(const RenderBox& flexItem)
{
    CheckedPtr block = dynamicDowncast<RenderBlock>(flexItem);
    if (!block || !canRemember(flexItem) || flexItem.shouldComputeLogicalHeightFromAspectRatio())
        return { };
    return Basis { std::in_place, block->availableLogicalHeightForPercentageComputation() };
}

void willLayOut(const RenderBox& box)
{
    bool hasOwn = box.hasRelativeLogicalHeight();
    bool isFlexItem = box.isFlexItem();
    if (!hasOwn && !isFlexItem)
        return;
    Remembered remembered;
    if (hasOwn)
        remembered.own = ownBasis(box);
    if (isFlexItem)
        remembered.offered = offeredBasis(box);
    if (remembered.own || remembered.offered)
        rememberedBases().set(box, remembered);
    else
        rememberedBases().remove(box);
}

bool isUnchangedFor(const RenderBox& box)
{
    if (!box.everHadLayout())
        return false;
    auto iterator = rememberedBases().find(box);
    if (iterator == rememberedBases().end() || !iterator->value.own)
        return false;
    auto last = iterator->value.own;
    return ownBasis(box) == last;
}

bool offeredIsUnchangedBy(const RenderBox& flexItem)
{
    if (!flexItem.everHadLayout())
        return false;
    auto iterator = rememberedBases().find(flexItem);
    if (iterator == rememberedBases().end() || !iterator->value.offered)
        return false;
    auto last = iterator->value.offered;
    return offeredBasis(flexItem) == last;
}

}

}

#endif
