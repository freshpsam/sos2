#pragma once

#include "ContainerNode.h"
#include "ExceptionOr.h"
#include "SetHTMLOptions.h"
#include "SetHTMLUnsafeOptions.h"
#include "TrustedHTMLParserOptions.h"
#include "TrustedType.h"
#include "WritableStream.h"

namespace WebCore {

class JSDOMGlobalObject;

// setHTML(), the positional HTML insertion methods and the HTML streaming
// methods. The sanitizer takes a configuration or "default", which stands for
// the built-in lists of elements and attributes that a page may insert.
class HTMLParsingMethods {
public:
    using UnsafeHTML = Variant<Ref<TrustedHTML>, String>;
    using UnsafeOptions = Variant<SetHTMLUnsafeOptions, Ref<TrustedHTMLParserOptions>>;

    static ExceptionOr<void> setHTML(ContainerNode& node, const String& html, SetHTMLOptions&& options) { return insert(node, Where::Replace, html, WTF::move(options.sanitizer)); }
    static ExceptionOr<void> appendHTML(ContainerNode& node, const String& html, SetHTMLOptions&& options) { return insert(node, Where::Append, html, WTF::move(options.sanitizer)); }
    static ExceptionOr<void> prependHTML(ContainerNode& node, const String& html, SetHTMLOptions&& options) { return insert(node, Where::Prepend, html, WTF::move(options.sanitizer)); }
    static ExceptionOr<void> appendHTMLUnsafe(ContainerNode& node, UnsafeHTML&& html, UnsafeOptions&& options) { return insertUnsafe(node, Where::Append, "appendHTMLUnsafe"_s, WTF::move(html), WTF::move(options)); }
    static ExceptionOr<void> prependHTMLUnsafe(ContainerNode& node, UnsafeHTML&& html, UnsafeOptions&& options) { return insertUnsafe(node, Where::Prepend, "prependHTMLUnsafe"_s, WTF::move(html), WTF::move(options)); }

    static ExceptionOr<void> beforeHTML(Node& node, const String& html, SetHTMLOptions&& options) { return insert(node, Where::Before, html, WTF::move(options.sanitizer)); }
    static ExceptionOr<void> afterHTML(Node& node, const String& html, SetHTMLOptions&& options) { return insert(node, Where::After, html, WTF::move(options.sanitizer)); }
    static ExceptionOr<void> replaceWithHTML(Node& node, const String& html, SetHTMLOptions&& options) { return insert(node, Where::ReplaceWith, html, WTF::move(options.sanitizer)); }
    static ExceptionOr<void> beforeHTMLUnsafe(Node& node, UnsafeHTML&& html, UnsafeOptions&& options) { return insertUnsafe(node, Where::Before, "beforeHTMLUnsafe"_s, WTF::move(html), WTF::move(options)); }
    static ExceptionOr<void> afterHTMLUnsafe(Node& node, UnsafeHTML&& html, UnsafeOptions&& options) { return insertUnsafe(node, Where::After, "afterHTMLUnsafe"_s, WTF::move(html), WTF::move(options)); }
    static ExceptionOr<void> replaceWithHTMLUnsafe(Node& node, UnsafeHTML&& html, UnsafeOptions&& options) { return insertUnsafe(node, Where::ReplaceWith, "replaceWithHTMLUnsafe"_s, WTF::move(html), WTF::move(options)); }

    static ExceptionOr<Ref<WritableStream>> streamHTML(ContainerNode& node, JSDOMGlobalObject& globalObject, SetHTMLOptions&& options) { return stream(node, Where::Replace, globalObject, WTF::move(options.sanitizer)); }
    static ExceptionOr<Ref<WritableStream>> streamAppendHTML(ContainerNode& node, JSDOMGlobalObject& globalObject, SetHTMLOptions&& options) { return stream(node, Where::Append, globalObject, WTF::move(options.sanitizer)); }
    static ExceptionOr<Ref<WritableStream>> streamPrependHTML(ContainerNode& node, JSDOMGlobalObject& globalObject, SetHTMLOptions&& options) { return stream(node, Where::Prepend, globalObject, WTF::move(options.sanitizer)); }
    static ExceptionOr<Ref<WritableStream>> streamHTMLUnsafe(ContainerNode& node, JSDOMGlobalObject& globalObject, UnsafeOptions&& options) { return streamUnsafe(node, Where::Replace, "streamHTMLUnsafe"_s, globalObject, WTF::move(options)); }
    static ExceptionOr<Ref<WritableStream>> streamAppendHTMLUnsafe(ContainerNode& node, JSDOMGlobalObject& globalObject, UnsafeOptions&& options) { return streamUnsafe(node, Where::Append, "streamAppendHTMLUnsafe"_s, globalObject, WTF::move(options)); }
    static ExceptionOr<Ref<WritableStream>> streamPrependHTMLUnsafe(ContainerNode& node, JSDOMGlobalObject& globalObject, UnsafeOptions&& options) { return streamUnsafe(node, Where::Prepend, "streamPrependHTMLUnsafe"_s, globalObject, WTF::move(options)); }

    static ExceptionOr<Ref<WritableStream>> streamBeforeHTML(Node& node, JSDOMGlobalObject& globalObject, SetHTMLOptions&& options) { return stream(node, Where::Before, globalObject, WTF::move(options.sanitizer)); }
    static ExceptionOr<Ref<WritableStream>> streamAfterHTML(Node& node, JSDOMGlobalObject& globalObject, SetHTMLOptions&& options) { return stream(node, Where::After, globalObject, WTF::move(options.sanitizer)); }
    static ExceptionOr<Ref<WritableStream>> streamReplaceWithHTML(Node& node, JSDOMGlobalObject& globalObject, SetHTMLOptions&& options) { return stream(node, Where::ReplaceWith, globalObject, WTF::move(options.sanitizer)); }
    static ExceptionOr<Ref<WritableStream>> streamBeforeHTMLUnsafe(Node& node, JSDOMGlobalObject& globalObject, UnsafeOptions&& options) { return streamUnsafe(node, Where::Before, "streamBeforeHTMLUnsafe"_s, globalObject, WTF::move(options)); }
    static ExceptionOr<Ref<WritableStream>> streamAfterHTMLUnsafe(Node& node, JSDOMGlobalObject& globalObject, UnsafeOptions&& options) { return streamUnsafe(node, Where::After, "streamAfterHTMLUnsafe"_s, globalObject, WTF::move(options)); }
    static ExceptionOr<Ref<WritableStream>> streamReplaceWithHTMLUnsafe(Node& node, JSDOMGlobalObject& globalObject, UnsafeOptions&& options) { return streamUnsafe(node, Where::ReplaceWith, "streamReplaceWithHTMLUnsafe"_s, globalObject, WTF::move(options)); }

private:
    // The first three place children of the node, the others siblings.
    enum class Where : uint8_t { Replace, Prepend, Append, Before, After, ReplaceWith };
    using Sanitizer = std::optional<Variant<SanitizerConfig, String>>;
    struct Insertion;

    static bool insertsChildren(Where where) { return where <= Where::Append; }
    static ExceptionOr<Insertion> insertionFor(Node&, Where);
    static ExceptionOr<void> insert(Node&, Where, const String&, Sanitizer&&, bool safe = true, bool runScripts = false);
    static ExceptionOr<void> insertUnsafe(Node&, Where, ASCIILiteral method, UnsafeHTML&&, UnsafeOptions&&);
    static ExceptionOr<Ref<WritableStream>> stream(Node&, Where, JSDOMGlobalObject&, Sanitizer&&, bool safe = true, bool runScripts = false);
    static ExceptionOr<Ref<WritableStream>> streamUnsafe(Node&, Where, ASCIILiteral method, JSDOMGlobalObject&, UnsafeOptions&&);
};

} // namespace WebCore
