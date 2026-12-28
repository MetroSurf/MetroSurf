
#include "config.h"
#include "Pasteboard.h"

#include "Color.h"
#include "CommonAtomStrings.h"
#include "Document.h"
#include "DocumentFragment.h"
#include "Editor.h"
#include "Element.h"
#include "FrameSelection.h"
#include "LocalFrameInlines.h"
#include "PasteboardCustomData.h"
#include "RenderThemeAdwaita.h"
#include "SharedBuffer.h"
#include "SimpleRange.h"
#include "TextSelection.h"
#include "markup.h"
#include <wtf/ListHashSet.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/URL.h>
#include <wtf/text/MakeString.h>
#include <wtf/unicode/CharacterNames.h>

namespace WebCore {

struct PhoneClipboard {
    String text;
    String markup;
    std::optional<PasteboardCustomData> customData;
    bool canSmartReplace { false };
};

static PhoneClipboard& clipboard()
{
    static NeverDestroyed<PhoneClipboard> clipboard;
    return clipboard;
}

static void (*s_clipboardChanged)(const String&);

static void replaceClipboard(PhoneClipboard&& contents)
{
    ASSERT(isMainThread());
    contents.text = makeStringByReplacingAll(contents.text, noBreakSpace, ' ');
    clipboard() = WTF::move(contents);
    if (s_clipboardChanged)
        s_clipboardChanged(clipboard().text);
}

void phoneSetClipboardText(const String& text)
{
    replaceClipboard({ text, { }, std::nullopt, false });
}

void setClipboardChangedCallback(void (*callback)(const String&))
{
    s_clipboardChanged = callback;
}

static std::optional<Color>& selectionColor()
{
    static NeverDestroyed<std::optional<Color>> color;
    return color;
}

void setSelectionColor(const Color& color)
{
    if (selectionColor() == color)
        return;
    selectionColor() = color;
    RenderTheme::singleton().platformColorsDidChange();
}

std::optional<Color> phoneSelectionColor()
{
    return selectionColor();
}

Color selectedTextColor()
{
    auto color = selectionColor();
    return color && color->luminance() > 0.5 ? Color::black : Color::white;
}

Pasteboard::Pasteboard(std::unique_ptr<PasteboardContext>&& context)
    : m_context(WTF::move(context))
    , m_owner(nullptr)
{
}

std::unique_ptr<Pasteboard> Pasteboard::createForCopyAndPaste(std::unique_ptr<PasteboardContext>&& context)
{
    return makeUnique<Pasteboard>(WTF::move(context));
}

bool Pasteboard::hasData()
{
    return !clipboard().text.isEmpty() || !clipboard().markup.isEmpty() || clipboard().customData;
}

Vector<String> Pasteboard::typesSafeForBindings(const String& origin)
{
    ListHashSet<String> types;
    if (auto& customData = clipboard().customData; customData && customData->origin() == origin) {
        for (auto& type : customData->orderedTypes())
            types.add(type);
    }
    for (auto& type : typesForLegacyUnsafeBindings())
        types.add(type);
    return copyToVector(types);
}

Vector<String> Pasteboard::typesForLegacyUnsafeBindings()
{
    Vector<String> types;
    if (!clipboard().text.isEmpty())
        types.append(textPlainContentTypeAtom());
    if (!clipboard().markup.isEmpty())
        types.append(textHTMLContentTypeAtom());
    return types;
}

String Pasteboard::readOrigin()
{
    return clipboard().customData ? clipboard().customData->origin() : String();
}

String Pasteboard::readString(const String& type)
{
    if (equalLettersIgnoringASCIICase(type, "text/plain"_s))
        return clipboard().text;
    if (equalLettersIgnoringASCIICase(type, "text/html"_s))
        return clipboard().markup;
    return clipboard().customData ? clipboard().customData->readString(type) : String();
}

String Pasteboard::readStringInCustomData(const String& type)
{
    return clipboard().customData ? clipboard().customData->readStringInCustomData(type) : String();
}

void Pasteboard::writeString(const String& type, const String& data)
{
    auto contents = clipboard();
    if (equalLettersIgnoringASCIICase(type, "text/plain"_s))
        contents.text = data;
    else if (equalLettersIgnoringASCIICase(type, "text/html"_s))
        contents.markup = data;
    else
        return;
    replaceClipboard(WTF::move(contents));
}

void Pasteboard::clear()
{
    replaceClipboard({ });
}

void Pasteboard::clear(const String& type)
{
    writeString(type, { });
}

void Pasteboard::read(PasteboardPlainText& text, PlainTextURLReadingPolicy, std::optional<size_t>)
{
    text.text = clipboard().text;
}

void Pasteboard::read(PasteboardWebContentReader&, WebContentReadingPolicy, std::optional<size_t>)
{
}

void Pasteboard::read(PasteboardFileReader&, std::optional<size_t>)
{
}

Pasteboard::FileContentState Pasteboard::fileContentState()
{
    return FileContentState::NoFileOrImageData;
}

bool Pasteboard::canSmartReplace()
{
    return clipboard().canSmartReplace;
}

RefPtr<DocumentFragment> Pasteboard::documentFragment(LocalFrame& frame, const SimpleRange& context, bool allowPlainText, bool& chosePlainText)
{
    chosePlainText = false;
    RefPtr document = frame.document();
    if (!document)
        return nullptr;
    if (!clipboard().markup.isEmpty())
        return createFragmentFromMarkup(*document, sanitizeMarkup(clipboard().markup, document.get()), emptyString(), { });
    if (!allowPlainText || clipboard().text.isEmpty())
        return nullptr;
    chosePlainText = true;
    return createFragmentFromText(context, clipboard().text);
}

void Pasteboard::writeSelection(const std::optional<SimpleRange>& range, bool canSmartCopyOrDelete, LocalFrame& frame, ShouldSerializeSelectedTextForDataTransfer kind)
{
    if (!range)
        return;
    replaceClipboard({ kind == IncludeImageAltTextForDataTransfer ? frame.editor().selectedTextForDataTransfer() : frame.editor().selectedText(),
        serializePreservingVisualAppearance(frame.selection().selection()), std::nullopt, canSmartCopyOrDelete });
}

void Pasteboard::writePlainText(const String& text, SmartReplaceOption smartReplace)
{
    replaceClipboard({ text, { }, std::nullopt, smartReplace == CanSmartReplace });
}

void Pasteboard::writeMarkup(const String& markup)
{
    writeString(textHTMLContentTypeAtom(), markup);
}

void Pasteboard::write(const PasteboardURL& url)
{
    writePlainText(url.url.string(), CannotSmartReplace);
}

void Pasteboard::writeCustomData(const Vector<PasteboardCustomData>& data)
{
    if (data.size() != 1)
        return;
    auto& item = data.first();
    replaceClipboard({ item.readString(textPlainContentTypeAtom()), item.readString(textHTMLContentTypeAtom()), item, false });
}

void Pasteboard::writeTrustworthyWebURLsPboardType(const PasteboardURL&)
{
}

void Pasteboard::writeImage(Element&, const URL&, const String&)
{
}

void Pasteboard::writeURLToWritableDataObject(const URL&, const String&)
{
}

void Pasteboard::writeImageToDataObject(Element&, const URL&)
{
}

void Pasteboard::write(const Color&)
{
}

void Pasteboard::write(const PasteboardImage&)
{
}

void Pasteboard::write(const PasteboardBuffer&)
{
}

void Pasteboard::write(const PasteboardWebContent&)
{
}

}
