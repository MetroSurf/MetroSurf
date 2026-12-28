
#pragma once

#if defined(METROSURF)

namespace WebCore {

class RenderBox;

namespace PercentageHeightBasis {

void willLayOut(const RenderBox&);
bool isUnchangedFor(const RenderBox&);
bool offeredIsUnchangedBy(const RenderBox& flexItem);

}

}

#endif
