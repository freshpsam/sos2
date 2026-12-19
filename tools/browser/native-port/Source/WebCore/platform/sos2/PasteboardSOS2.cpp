#include "config.h"
#include "Pasteboard.h"
#include "PasteboardContext.h"
#include "PasteboardCustomData.h"
#include "StaticPasteboard.h"
#include <sos2/system.h>
#include <wtf/HashMap.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/text/StringHash.h>

namespace WebCore {
// Copy and paste go through the system's clipboard, UTF-8 text that every
// page and app shares (SYS_CLIPBOARD_WRITE). The rest of a copy (its HTML, a
// URL list, a page's own types) stays in this process, and counts only while
// the system's text is still the text written with it: another program's
// copy since makes it stale.
struct Clipboard {
    String text = emptyString(); // what this process last set the system's text to
    HashMap<String, String> others;
};

static Clipboard &clipboard() {
    static NeverDestroyed<Clipboard> data;
    return data.get();
}

static bool isText(const String &type) {
    return type == "text/plain"_s || type == "text/plain;charset=utf-8"_s;
}

static String systemText() {
    Vector<char> buffer(4096);
    for (;;) {
        int length = sos2_clipboard_read(buffer.mutableSpan().data(), buffer.size());
        if (length <= 0) return emptyString();
        if (size_t(length) <= buffer.size())
            return String::fromUTF8ReplacingInvalidSequences(
                byteCast<char8_t>(buffer.span().first(length)));
        buffer.grow(length);
    }
}

static void setSystemText(const String &text) {
    auto encoded = text.utf8();
    size_t length = std::min<size_t>(encoded.length(), USER_CLIPBOARD_MAX);
    while (length < encoded.length() && length && (encoded.data()[length] & 0xc0) == 0x80)
        --length;
    if (sos2_clipboard_write(encoded.data(), length) < 0) return;
    clipboard().text = length
        ? String::fromUTF8ReplacingInvalidSequences(
            byteCast<char8_t>(std::span { encoded.data(), length }))
        : emptyString();
}

static HashMap<String, String> &others() {
    auto &data = clipboard();
    if (!data.others.isEmpty() && systemText() != data.text) data.others.clear();
    return data.others;
}

Pasteboard::Pasteboard(std::unique_ptr<PasteboardContext> &&context)
    : m_context(WTF::move(context)) { }

std::unique_ptr<Pasteboard>
Pasteboard::createForCopyAndPaste(std::unique_ptr<PasteboardContext> &&context) {
    return makeUnique<Pasteboard>(WTF::move(context));
}

bool Pasteboard::hasData() { return !systemText().isEmpty() || !others().isEmpty(); }

static Vector<String> types(bool safeOnly) {
    Vector<String> result;
    if (!systemText().isEmpty()) result.append("text/plain"_s);
    for (auto &type : others().keys())
        if (!safeOnly || Pasteboard::isSafeTypeForDOMToReadAndWrite(type)) result.append(type);
    return result;
}

Vector<String> Pasteboard::typesSafeForBindings(const String &) { return types(true); }

Vector<String> Pasteboard::typesForLegacyUnsafeBindings() { return types(false); }

String Pasteboard::readOrigin() { return {}; }

String Pasteboard::readString(const String &type) {
    return isText(type) ? systemText() : others().get(type);
}

String Pasteboard::readStringInCustomData(const String &) { return {}; }

// Every copy clears first, then writes its types, in any order.
void Pasteboard::writeString(const String &type, const String &text) {
    if (isText(type)) setSystemText(text);
    else others().set(type, text);
}

void Pasteboard::clear() {
    clipboard().others.clear();
    setSystemText(emptyString());
}

void Pasteboard::clear(const String &type) {
    if (isText(type)) setSystemText(emptyString());
    else others().remove(type);
}

void Pasteboard::read(PasteboardPlainText &text, PlainTextURLReadingPolicy, std::optional<size_t>) {
    text.text = systemText();
}

// The native editor consumes text/HTML via readString; platform rich-content
// readers and file/image clipboard transport are not available.
void Pasteboard::read(PasteboardWebContentReader &, WebContentReadingPolicy,
                      std::optional<size_t>) { }

void Pasteboard::read(PasteboardFileReader &, std::optional<size_t>) { }

void Pasteboard::write(const Color &) { }

void Pasteboard::write(const PasteboardURL &url) {
    clear();
    writeString("text/uri-list"_s, url.url.string());
    writePlainText(url.url.string(), CannotSmartReplace);
}

void Pasteboard::writeTrustworthyWebURLsPboardType(const PasteboardURL &) { }

void Pasteboard::write(const PasteboardImage &) { }

void Pasteboard::write(const PasteboardBuffer &) { }

void Pasteboard::write(const PasteboardWebContent &content) {
    clear();
    writePlainText(content.text, CannotSmartReplace);
    writeMarkup(content.markup);
}

// The Clipboard API's writes, and a copy event's data where WebCore keeps
// pages' custom types.
void Pasteboard::writeCustomData(const Vector<PasteboardCustomData> &data) {
    clear();
    for (auto &item : data) {
        item.forEachPlatformString([&](auto &type, auto &string) { writeString(type, string); });
        item.forEachCustomString([&](auto &type, auto &string) { writeString(type, string); });
    }
}

Pasteboard::FileContentState Pasteboard::fileContentState() {
    return FileContentState::NoFileOrImageData;
}

bool Pasteboard::canSmartReplace() { return false; }

void Pasteboard::writeMarkup(const String &markup) { writeString("text/html"_s, markup); }

void Pasteboard::writePlainText(const String &text, SmartReplaceOption) {
    writeString("text/plain"_s, text);
}
#if ENABLE(DRAG_SUPPORT)
// System transfers are not exposed. Give each attempted drag an independent
// empty pasteboard, never access the renderer's copy/paste contents implicitly.
std::unique_ptr<Pasteboard>
Pasteboard::createForDragAndDrop(std::unique_ptr<PasteboardContext> &&) {
    return makeUnique<StaticPasteboard>();
}

std::unique_ptr<Pasteboard> Pasteboard::create(const DragData &) {
    return makeUnique<StaticPasteboard>();
}

void Pasteboard::setDragImage(DragImage, const IntPoint &) { }
#endif
}
