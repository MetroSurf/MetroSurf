#pragma once

#if USE(SKIA) && defined(METROSURF)

#include <memory>

namespace WebCore {

class Filter;
class GraphicsContextSwitcher;

std::unique_ptr<GraphicsContextSwitcher> createSkiaFilterSwitcher(Filter&);

}

#endif
