
#pragma once

#include <WebCore/Color.h>
#include <optional>
#include <wtf/text/WTFString.h>

namespace WebCore {

WEBCORE_EXPORT void phoneSetClipboardText(const String&);
WEBCORE_EXPORT void setClipboardChangedCallback(void (*)(const String& text));

WEBCORE_EXPORT void setSelectionColor(const Color&);
std::optional<Color> phoneSelectionColor();
Color selectedTextColor();

}
