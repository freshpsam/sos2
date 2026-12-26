#include "config.h"
#include "HTMLParsingMethods.h"

#include "Comment.h"
#include "ContentSecurityPolicy.h"
#include "CustomElementRegistry.h"
#include "DocumentFragment.h"
#include "DocumentParser.h"
#include "DocumentSettingsValues.h"
#include "ElementInlines.h"
#include "HTMLConstructionSite.h"
#include "HTMLDocumentParser.h"
#include "HTMLNames.h"
#include "HTMLTemplateElement.h"
#include "JSDOMConvertStrings.h"
#include "JSDOMExceptionHandling.h"
#include "JSDOMPromiseDeferred.h"
#include "LocalDOMWindow.h"
#include "MathMLNames.h"
#include "ParserContentPolicy.h"
#include "ProcessingInstruction.h"
#include "SVGElementInlines.h"
#include "SVGNames.h"
#include "ScriptElement.h"
#include "ShadowRoot.h"
#include "TemplateContentDocumentFragment.h"
#include "TrustedTypePolicy.h"
#include "TrustedTypePolicyFactory.h"
#include "WindowOrWorkerGlobalScopeTrustedTypes.h"
#include "WritableStreamSink.h"
#include "markup.h"
#include <JavaScriptCore/JSCJSValueInlines.h>
#include <JavaScriptCore/StrongInlines.h>
#include <wtf/ASCIICType.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/SetForScope.h>
#include <wtf/SortedArrayMap.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>

namespace WebCore {

namespace {

struct Sanitizing {
    std::optional<SanitizerConfig> config; // None for "default".
    bool safe;
    bool comments;
    bool dataAttributes;
};

} // namespace

static bool sameNamespace(const AtomString& namespaceURI, const String& configured)
{
    return namespaceURI.isEmpty() ? configured.isEmpty() : namespaceURI == configured;
}

// Elements in a configuration default to HTML's namespace, attributes to none.
static const String& namespaceOf(const SanitizerElementNamespace& entry) { return entry.namespaceURI ? *entry.namespaceURI : HTMLNames::xhtmlNamespaceURI.get().string(); }
static const String& namespaceOf(const SanitizerElementNamespaceWithAttributes& entry) { return entry.namespaceURI ? *entry.namespaceURI : HTMLNames::xhtmlNamespaceURI.get().string(); }
static const String& namespaceOf(const SanitizerAttributeNamespace& entry) { return entry.namespaceURI ? *entry.namespaceURI : nullString(); }

template<typename Entry> static bool matches(const QualifiedName& element, const Variant<String, Entry>& entry)
{
    return WTF::switchOn(entry, [&](const String& name) {
        return element.localName() == name && element.namespaceURI() == HTMLNames::xhtmlNamespaceURI;
    }, [&](const Entry& entry) {
        return element.localName() == entry.name && sameNamespace(element.namespaceURI(), namespaceOf(entry));
    });
}

static bool matches(const Attribute& attribute, const SanitizerAttribute& entry)
{
    return WTF::switchOn(entry, [&](const String& name) {
        return attribute.localName() == name && attribute.namespaceURI().isEmpty();
    }, [&](const SanitizerAttributeNamespace& entry) {
        return attribute.localName() == entry.name && sameNamespace(attribute.namespaceURI(), namespaceOf(entry));
    });
}

template<typename Item, typename List> static bool listContains(const std::optional<List>& list, const Item& item)
{
    return list && std::ranges::any_of(*list, [&](auto& entry) { return matches(item, entry); });
}

// None when nothing is to be sanitized.
static ExceptionOr<std::optional<Sanitizing>> sanitizingFor(std::optional<Variant<SanitizerConfig, String>>&& sanitizer, bool safe)
{
    if (!sanitizer && !safe)
        return std::optional<Sanitizing> { };
    auto* config = sanitizer ? std::get_if<SanitizerConfig>(&*sanitizer) : nullptr;
    if (!config) {
        if (sanitizer && std::get<String>(*sanitizer) != "default"_s)
            return Exception { ExceptionCode::TypeError, "The sanitizer preset must be \"default\""_s };
        return std::optional { Sanitizing { std::nullopt, true, false, true } };
    }
    if ((config->elements && config->removeElements) || (config->attributes && config->removeAttributes))
        return Exception { ExceptionCode::TypeError, "A sanitizer configuration cannot both allow and remove"_s };
    bool comments = config->comments.value_or(!safe);
    bool dataAttributes = config->dataAttributes.value_or(!safe);
    return std::optional { Sanitizing { WTF::move(*config), safe, comments, dataAttributes } };
}

static bool isUnsafeElement(const QualifiedName& element)
{
    using namespace HTMLNames;
    return element.matches(scriptTag) || element.matches(frameTag) || element.matches(iframeTag) || element.matches(objectTag)
        || element.matches(embedTag) || element.matches(baseTag) || element.matches(appletTag) || element.matches(metaTag)
        || element.matches(SVGNames::scriptTag) || element.matches(SVGNames::useTag) || element.matches(SVGNames::foreignObjectTag)
        || element.matches(SVGNames::animateTag) || element.matches(SVGNames::animateMotionTag)
        || element.matches(SVGNames::animateTransformTag) || element.matches(SVGNames::setTag)
        || (element.namespaceURI() == SVGNames::svgNamespaceURI && element.localName() == "handler"_s)
        || (element.namespaceURI() == MathMLNames::mathmlNamespaceURI && element.localName() == "annotation-xml"_s);
}

static bool isDefaultAllowedElement(const QualifiedName& element)
{
    if (element.namespaceURI() != HTMLNames::xhtmlNamespaceURI)
        return false;
    static constexpr SortedArraySet allowed { WTF::toArray<ComparableASCIILiteral>({
        "a"_s, "abbr"_s, "address"_s, "area"_s, "article"_s, "aside"_s, "audio"_s, "b"_s, "bdi"_s, "bdo"_s,
        "blockquote"_s, "body"_s, "br"_s, "button"_s, "canvas"_s, "caption"_s, "cite"_s, "code"_s, "col"_s, "colgroup"_s,
        "data"_s, "datalist"_s, "dd"_s, "del"_s, "details"_s, "dfn"_s, "dialog"_s, "dir"_s, "div"_s, "dl"_s,
        "dt"_s, "em"_s, "fieldset"_s, "figcaption"_s, "figure"_s, "footer"_s, "form"_s, "h1"_s, "h2"_s, "h3"_s,
        "h4"_s, "h5"_s, "h6"_s, "head"_s, "header"_s, "hgroup"_s, "hr"_s, "html"_s, "i"_s, "img"_s, "input"_s, "ins"_s, "kbd"_s,
        "label"_s, "legend"_s, "li"_s, "main"_s, "map"_s, "mark"_s, "menu"_s, "meter"_s, "nav"_s, "ol"_s,
        "optgroup"_s, "option"_s, "output"_s, "p"_s, "picture"_s, "pre"_s, "progress"_s, "q"_s, "rp"_s, "rt"_s,
        "ruby"_s, "s"_s, "samp"_s, "search"_s, "section"_s, "select"_s, "slot"_s, "small"_s, "source"_s, "span"_s,
        "strong"_s, "sub"_s, "summary"_s, "sup"_s, "table"_s, "tbody"_s, "td"_s, "template"_s, "textarea"_s,
        "tfoot"_s, "th"_s, "thead"_s, "time"_s, "title"_s, "tr"_s, "track"_s, "u"_s, "ul"_s, "var"_s, "video"_s, "wbr"_s,
    }) };
    return allowed.contains(element.localName());
}

static bool hasScriptableURLScheme(StringView value)
{
    StringBuilder normalized;
    for (unsigned i = 0; i < value.length(); ++i) {
        char16_t c = value[i];
        if (c <= 0x20 || c == 0x7f)
            continue;
        normalized.append(toASCIILower(c));
        if (normalized.length() >= 11)
            break;
    }
    StringView scheme = normalized;
    return scheme.startsWith("javascript:"_s) || scheme.startsWith("vbscript:"_s);
}

static bool isURLAttribute(const Attribute& attribute)
{
    const auto& name = attribute.localName();
    return name == "href"_s || name == "src"_s || name == "action"_s || name == "formaction"_s
        || name == "data"_s || name == "poster"_s || name == "cite"_s || name == "background"_s;
}

static bool isUnsafeAttribute(const Attribute& attribute)
{
    const auto& name = attribute.localName();
    if (attribute.namespaceURI().isEmpty()) {
        if (name.startsWithIgnoringASCIICase("on"_s))
            return true;
        if (equalLettersIgnoringASCIICase(name, "srcdoc"_s) || equalLettersIgnoringASCIICase(name, "is"_s))
            return true;
    }
    if (isURLAttribute(attribute) && hasScriptableURLScheme(attribute.value()))
        return true;
    return false;
}

static bool isDefaultAllowedAttribute(const Attribute& attribute, bool allowDataAttributes)
{
    if (!attribute.namespaceURI().isEmpty())
        return false;
    const auto& name = attribute.localName();
    if (name.startsWith("data-"_s))
        return allowDataAttributes;
    if (name.startsWith("aria-"_s))
        return true;
    static constexpr SortedArraySet allowed { WTF::toArray<ComparableASCIILiteral>({
        "abbr"_s, "accept"_s, "accept-charset"_s, "action"_s, "align"_s, "alt"_s, "autocapitalize"_s,
        "autocomplete"_s, "axis"_s, "bgcolor"_s, "border"_s, "cellpadding"_s, "cellspacing"_s, "checked"_s,
        "cite"_s, "class"_s, "clear"_s, "color"_s, "cols"_s, "colspan"_s, "controls"_s, "coords"_s, "datetime"_s,
        "decoding"_s, "default"_s, "dir"_s, "dirname"_s, "disabled"_s, "download"_s, "enctype"_s, "face"_s,
        "for"_s, "headers"_s, "height"_s, "hidden"_s, "high"_s, "href"_s, "hreflang"_s, "id"_s, "inert"_s,
        "inputmode"_s, "ismap"_s, "kind"_s, "label"_s, "lang"_s, "list"_s, "loading"_s, "loop"_s, "low"_s,
        "max"_s, "maxlength"_s, "media"_s, "method"_s, "min"_s, "minlength"_s, "multiple"_s, "muted"_s, "name"_s,
        "novalidate"_s, "open"_s, "optimum"_s, "pattern"_s, "placeholder"_s, "playsinline"_s, "popover"_s,
        "popovertarget"_s, "popovertargetaction"_s, "poster"_s, "preload"_s, "readonly"_s, "rel"_s, "required"_s,
        "reversed"_s, "role"_s, "rows"_s, "rowspan"_s, "rules"_s, "scope"_s, "selected"_s, "shape"_s, "size"_s,
        "sizes"_s, "slot"_s, "span"_s, "spellcheck"_s, "src"_s, "srclang"_s, "srcset"_s, "start"_s, "step"_s,
        "summary"_s, "tabindex"_s, "target"_s, "title"_s, "translate"_s, "type"_s, "usemap"_s, "valign"_s,
        "value"_s, "width"_s, "wrap"_s,
    }) };
    return allowed.contains(name);
}

using ElementAction = HTMLStreamingClient::ElementAction;

// What becomes of an element; for one the configuration lists with attributes, sets entry.
static ElementAction elementAction(const QualifiedName& element, const Sanitizing& sanitizing, const SanitizerElementNamespaceWithAttributes*& entry)
{
    auto& config = sanitizing.config;
    entry = nullptr;
    if (sanitizing.safe && isUnsafeElement(element))
        return ElementAction::Remove;
    if (!config && !isDefaultAllowedElement(element))
        return ElementAction::Remove;
    if (config && listContains(config->replaceWithChildrenElements, element))
        return ElementAction::ReplaceWithChildren;
    if (config && config->elements) {
        auto found = std::ranges::find_if(*config->elements, [&](auto& item) { return matches(element, item); });
        if (found == config->elements->end())
            return ElementAction::Remove;
        entry = std::get_if<SanitizerElementNamespaceWithAttributes>(&*found);
    }
    if (config && listContains(config->removeElements, element))
        return ElementAction::Remove;
    return ElementAction::Keep;
}

static bool keepsAttribute(const Attribute& attribute, const SanitizerElementNamespaceWithAttributes* entry, const Sanitizing& sanitizing)
{
    auto& config = sanitizing.config;
    if (sanitizing.safe && isUnsafeAttribute(attribute))
        return false;
    if (!config)
        return isDefaultAllowedAttribute(attribute, sanitizing.dataAttributes);
    bool keep;
    bool isDataAttribute = attribute.namespaceURI().isEmpty() && attribute.localName().startsWith("data-"_s);
    if (config->attributes) {
        keep = listContains(config->attributes, attribute) || (entry && listContains(entry->attributes, attribute))
            || (sanitizing.dataAttributes && isDataAttribute);
    } else {
        keep = !listContains(config->removeAttributes, attribute)
            && (!entry || !entry->attributes || listContains(entry->attributes, attribute))
            && (sanitizing.dataAttributes || !isDataAttribute || (entry && listContains(entry->attributes, attribute)));
    }
    return keep && !(entry && listContains(entry->removeAttributes, attribute));
}

static bool keepsNode(const Node& node, const Sanitizing& sanitizing)
{
    if (is<ProcessingInstruction>(node))
        return !sanitizing.safe && sanitizing.comments;
    return !is<Comment>(node) || sanitizing.comments;
}

// Whether a <template shadowrootmode> survives sanitizing, so parsing may attach its shadow root.
static bool keepsDeclarativeShadowRoots(const Sanitizing& sanitizing)
{
    const SanitizerElementNamespaceWithAttributes* entry;
    return elementAction(HTMLNames::templateTag, sanitizing, entry) == ElementAction::Keep
        && keepsAttribute(Attribute(HTMLNames::shadowrootmodeAttr, "open"_s), entry, sanitizing);
}

static void sanitize(ContainerNode&, const Sanitizing&);

static void sanitizeElement(ContainerNode& parent, Element& element, const Sanitizing& sanitizing)
{
    const SanitizerElementNamespaceWithAttributes* entry;
    switch (elementAction(element.tagQName(), sanitizing, entry)) {
    case ElementAction::Remove:
        element.remove();
        return;
    case ElementAction::ReplaceWithChildren:
        sanitize(element, sanitizing);
        while (RefPtr child = element.firstChild())
            parent.insertBefore(*child, &element);
        element.remove();
        return;
    case ElementAction::Keep:
        break;
    }
    if (RefPtr templateElement = dynamicDowncast<HTMLTemplateElement>(element))
        sanitize(protect(templateElement->content()), sanitizing);
    if (RefPtr shadowRoot = element.shadowRoot())
        sanitize(*shadowRoot, sanitizing);
    if (element.hasAttributes()) {
        Vector<QualifiedName> removed;
        for (auto& attribute : element.attributes()) {
            if (!keepsAttribute(attribute, entry, sanitizing))
                removed.append(attribute.name());
        }
        for (auto& name : removed)
            element.removeAttribute(name);
    }
    sanitize(element, sanitizing);
}

static void sanitize(ContainerNode& node, const Sanitizing& sanitizing)
{
    RefPtr child = node.firstChild();
    while (child) {
        RefPtr next = child->nextSibling();
        if (RefPtr element = dynamicDowncast<Element>(*child))
            sanitizeElement(node, *element, sanitizing);
        else if (!keepsNode(*child, sanitizing))
            child->remove();
        child = WTF::move(next);
    }
}

// The new nodes, parsed as the content of context, go into parent before one of its children or,
// if that is null, at the end. All are null for a sibling of a node without a parent.
struct HTMLParsingMethods::Insertion {
    RefPtr<ContainerNode> parent;
    RefPtr<Node> before;
    RefPtr<Element> context;
};

// https://html.spec.whatwg.org/multipage/dynamic-markup-insertion.html#target-for-html-insertion
// https://html.spec.whatwg.org/multipage/dynamic-markup-insertion.html#parent-for-html-streaming
auto HTMLParsingMethods::insertionFor(Node& node, Where where) -> ExceptionOr<Insertion>
{
    RefPtr<ContainerNode> parent;
    RefPtr<Node> before;
    if (insertsChildren(where)) {
        parent = &downcast<ContainerNode>(node);
        if (RefPtr templateElement = dynamicDowncast<HTMLTemplateElement>(node))
            parent = &templateElement->content();
        if (where == Where::Prepend)
            before = parent->firstChild();
    } else {
        parent = node.parentNode();
        if (!parent)
            return Insertion { };
        before = where == Where::Before ? &node : node.nextSibling();
    }

    RefPtr<Element> context;
    if (RefPtr shadowRoot = dynamicDowncast<ShadowRoot>(*parent))
        context = shadowRoot->host();
    else if (RefPtr templateContent = dynamicDowncast<TemplateContentDocumentFragment>(*parent))
        context = const_cast<HTMLTemplateElement*>(templateContent->host());
    else if (!is<HTMLTemplateElement>(*parent))
        context = dynamicDowncast<Element>(*parent);
    if (!context || (where != Where::Replace && context->hasTagName(HTMLNames::htmlTag)))
        return Exception { ExceptionCode::HierarchyRequestError };
    return Insertion { WTF::move(parent), WTF::move(before), WTF::move(context) };
}

ExceptionOr<void> HTMLParsingMethods::insert(Node& node, Where where, const String& html, Sanitizer&& sanitizer, bool safe, bool runScripts)
{
    auto insertion = insertionFor(node, where);
    if (insertion.hasException())
        return insertion.releaseException();
    auto [insertionParent, before, insertionContext] = insertion.releaseReturnValue();
    if (!insertionParent)
        return { };
    auto sanitizingOrException = sanitizingFor(WTF::move(sanitizer), safe);
    if (sanitizingOrException.hasException())
        return sanitizingOrException.releaseException();
    auto sanitizing = sanitizingOrException.releaseReturnValue();
    Ref parent = insertionParent.releaseNonNull();
    Ref context = insertionContext.releaseNonNull();
    if (sanitizing && sanitizing->safe && isScriptElement(context))
        return { };

    OptionSet<ParserContentPolicy> policy { ParserContentPolicy::AlwaysParseAsHTML };
    // The sanitizer runs after parsing here, so a declarative shadow root is allowed only if it would keep one.
    if (!sanitizing || keepsDeclarativeShadowRoots(*sanitizing))
        policy.add(ParserContentPolicy::AllowDeclarativeShadowRoots);
    if (!sanitizing || !sanitizing->safe) {
        policy.add(ParserContentPolicy::AllowScriptingContent);
        if (runScripts)
            policy.add(ParserContentPolicy::DoNotMarkAlreadyStarted);
    }
    Ref document = context->hasTagName(HTMLNames::templateTag) ? protect(context->document())->ensureTemplateDocument() : context->document();
    Ref fragment = DocumentFragment::create(document);
    if (parent->usesNullCustomElementRegistry())
        fragment->setUsesNullCustomElementRegistry();
    fragment->parseHTML(html, context, policy, protect(CustomElementRegistry::registryForNodeOrTreeScope(parent, protect(parent->treeScope()))));
    if (sanitizing)
        sanitize(fragment, *sanitizing);

    if (where == Where::Replace)
        return replaceChildrenWithFragment(parent, WTF::move(fragment));
    if (where == Where::ReplaceWith)
        return parent->replaceChild(fragment, node);
    return parent->insertBefore(fragment, WTF::move(before));
}

// https://w3c.github.io/trusted-types/dist/spec/#needs-vetting
static bool needsVetting(const SetHTMLUnsafeOptions& options)
{
    if (options.runScripts)
        return true;
    if (!options.sanitizer)
        return false;
    auto* config = std::get_if<SanitizerConfig>(&*options.sanitizer);
    return !config || config->elements || config->removeElements || config->replaceWithChildrenElements
        || config->attributes || config->removeAttributes || config->comments || config->dataAttributes;
}

static bool allowsMissingParserOptions(Document& document, const String& sink)
{
    return protect(document.contentSecurityPolicy())->allowMissingTrustedTypesForSinkGroup("TrustedHTMLParserOptions"_s, sink, "script"_s, emptyString());
}

// https://w3c.github.io/trusted-types/dist/spec/#get-trusted-type-compliant-parser-options
// Also says whether a policy vetted the options (then the markup needs no createHTML).
static ExceptionOr<std::pair<SetHTMLUnsafeOptions, bool>> compliantParserOptions(Document& document, HTMLParsingMethods::UnsafeOptions&& input, bool throwIfMissing, const String& sink)
{
    if (auto* trusted = std::get_if<Ref<TrustedHTMLParserOptions>>(&input))
        return std::pair { (*trusted)->options(), true };
    auto& options = std::get<SetHTMLUnsafeOptions>(input);
    if (!document.settingsValues().trustedTypesEnabled || !document.requiresTrustedTypes())
        return std::pair { WTF::move(options), false };
    bool requirePolicy = throwIfMissing || needsVetting(options);
    RefPtr<TrustedTypePolicy> policy;
    if (RefPtr window = document.window())
        policy = WindowOrWorkerGlobalScopeTrustedTypes::trustedTypes(*window)->defaultPolicy();
    if (!policy || !policy->hasCreateParserOptions()) {
        if (requirePolicy && !allowsMissingParserOptions(document, sink))
            return Exception { ExceptionCode::TypeError, "This sink requires TrustedHTMLParserOptions"_s };
        return std::pair { WTF::move(options), false };
    }
    auto& vm = document.vm();
    JSC::JSLockHolder locker(vm);
    FixedVector<JSC::Strong<JSC::Unknown>> arguments({ { vm, JSC::jsString(vm, String("TrustedHTMLParserOptions"_s)) }, { vm, JSC::jsString(vm, sink) } });
    auto value = policy->getParserOptionsValue(options, WTF::move(arguments));
    if (value.hasException())
        return value.releaseException();
    auto vetted = value.releaseReturnValue();
    if (!vetted) {
        if (!allowsMissingParserOptions(document, sink))
            return Exception { ExceptionCode::TypeError, "createParserOptions returned null"_s };
        return std::pair { WTF::move(options), false };
    }
    return std::pair { WTF::move(*vetted), true };
}

// https://w3c.github.io/trusted-types/dist/spec/#get-trusted-type-compliant-input
static ExceptionOr<std::pair<String, SetHTMLUnsafeOptions>> compliantInput(Document& document, HTMLParsingMethods::UnsafeHTML&& html, HTMLParsingMethods::UnsafeOptions&& options, const String& sink)
{
    auto compliant = compliantParserOptions(document, WTF::move(options), false, sink);
    if (compliant.hasException())
        return compliant.releaseException();
    auto [compliantOptions, vetted] = compliant.releaseReturnValue();
    if (vetted) {
        auto string = WTF::switchOn(html, [](const String& string) { return string; }, [](const Ref<TrustedHTML>& html) { return html->toString(); });
        return std::pair { WTF::move(string), WTF::move(compliantOptions) };
    }
    auto string = trustedTypeCompliantString(document, WTF::move(html), sink);
    if (string.hasException())
        return string.releaseException();
    return std::pair { string.releaseReturnValue(), WTF::move(compliantOptions) };
}

static String sinkName(Node& node, bool insertsChildren, ASCIILiteral method)
{
    return makeString(insertsChildren ? (is<ShadowRoot>(node) ? "ShadowRoot "_s : "Element "_s) : "Node "_s, method);
}

ExceptionOr<void> HTMLParsingMethods::insertUnsafe(Node& node, Where where, ASCIILiteral method, UnsafeHTML&& html, UnsafeOptions&& options)
{
    auto input = compliantInput(protect(node.document().contextDocument()), WTF::move(html), WTF::move(options), sinkName(node, insertsChildren(where), method));
    if (input.hasException())
        return input.releaseException();
    auto [string, compliantOptions] = input.releaseReturnValue();
    return insert(node, where, string, WTF::move(compliantOptions.sanitizer), false, compliantOptions.runScripts);
}

namespace {

// https://html.spec.whatwg.org/multipage/dynamic-markup-insertion.html#stream-html
// Feeds the chunks written to the stream to a fragment parser that inserts
// into the target before the reference child, sanitizing as it parses.
class HTMLStreamSink final : public WritableStreamSink, public HTMLStreamingClient {
public:
    static Ref<HTMLStreamSink> create(ContainerNode& target, Node* referenceChild, std::optional<Sanitizing>&& sanitizing)
    {
        return adoptRef(*new HTMLStreamSink(target, referenceChild, WTF::move(sanitizing)));
    }

    ~HTMLStreamSink()
    {
        if (RefPtr parser = std::exchange(m_parser, nullptr))
            static_cast<DocumentParser&>(*parser).detach();
    }

    void setParser(Ref<HTMLDocumentParser>&& parser) { m_parser = WTF::move(parser); }

    void ref() const final { WritableStreamSink::ref(); }
    void deref() const final { WritableStreamSink::deref(); }

private:
    HTMLStreamSink(ContainerNode& target, Node* referenceChild, std::optional<Sanitizing>&& sanitizing)
        : m_target(target)
        , m_referenceChild(referenceChild)
        , m_sanitizing(WTF::move(sanitizing))
    {
    }

    // WritableStreamSink.
    void write(ScriptExecutionContext&, JSC::JSValue, DOMPromiseDeferred<void>&&) final;
    void close(JSDOMGlobalObject&, DOMPromiseDeferred<void>&&) final;
    void abort(JSDOMGlobalObject&, JSC::JSValue, DOMPromiseDeferred<void>&&) final;

    // HTMLStreamingClient.
    ElementAction sanitizeElement(const QualifiedName&, Vector<Attribute>&) final;
    bool keepsNode(const Node& node) final { return !m_sanitizing || WebCore::keepsNode(node, *m_sanitizing); }
    void checkReferenceChild() final;
    void didFinishParsing() final;

    void abortParser()
    {
        if (RefPtr parser = m_parser)
            parser->abortStream();
    }
    void releaseParserIfDone();

    RefPtr<HTMLDocumentParser> m_parser;
    const Ref<ContainerNode> m_target;
    const RefPtr<Node> m_referenceChild;
    const std::optional<Sanitizing> m_sanitizing;
    JSC::JSGlobalObject* m_globalObject { nullptr }; // While writing or closing.
    std::unique_ptr<DOMPromiseDeferred<void>> m_closePromise;
    bool m_failed { false };
    bool m_finished { false };
};

void HTMLStreamSink::write(ScriptExecutionContext& context, JSC::JSValue chunk, DOMPromiseDeferred<void>&& promise)
{
    Ref protectedThis { *this };
    auto* globalObject = context.globalObject();
    if (!globalObject)
        return promise.reject(Exception { ExceptionCode::InvalidStateError });
    auto scope = DECLARE_THROW_SCOPE(globalObject->vm());
    auto string = convert<IDLDOMString>(*globalObject, chunk);
    if (string.hasException(scope)) {
        m_failed = true;
        abortParser();
        releaseParserIfDone();
        return promise.settle(Exception { ExceptionCode::ExistingExceptionError });
    }
    {
        SetForScope currentGlobalObject(m_globalObject, globalObject);
        checkReferenceChild();
        if (RefPtr parser = m_parser; parser && !m_failed)
            parser->appendToStream(string.releaseReturnValue());
    }
    releaseParserIfDone();
    if (m_failed)
        return promise.reject(Exception { ExceptionCode::HierarchyRequestError });
    promise.resolve();
}

void HTMLStreamSink::close(JSDOMGlobalObject& globalObject, DOMPromiseDeferred<void>&& promise)
{
    Ref protectedThis { *this };
    if (m_failed)
        return promise.reject(Exception { ExceptionCode::HierarchyRequestError });
    m_closePromise = makeUnique<DOMPromiseDeferred<void>>(WTF::move(promise));
    {
        SetForScope currentGlobalObject(m_globalObject, &globalObject);
        if (RefPtr parser = m_parser)
            parser->closeStream();
        else
            didFinishParsing();
    }
    releaseParserIfDone();
}

void HTMLStreamSink::abort(JSDOMGlobalObject&, JSC::JSValue, DOMPromiseDeferred<void>&& promise)
{
    Ref protectedThis { *this };
    m_failed = true;
    abortParser();
    releaseParserIfDone();
    promise.resolve();
}

void HTMLStreamSink::releaseParserIfDone()
{
    RefPtr parser = m_parser;
    if (!parser || !(m_failed || m_finished))
        return;
    Ref<DocumentParser> documentParser = *parser;
    if (documentParser->processingData())
        return;
    if (m_failed)
        parser->abortStream();
    m_parser = nullptr;
    documentParser->detach();
}

// https://html.spec.whatwg.org/multipage/parsing.html#invalid-reference-child-steps
void HTMLStreamSink::checkReferenceChild()
{
    if (m_failed || !m_referenceChild || m_referenceChild->parentNode() == m_target.ptr())
        return;
    m_failed = true;
    // Parsing resumes without a write or close after a parser-blocking script.
    if (auto* globalObject = m_globalObject ? m_globalObject : protect(m_target->document())->globalObject()) {
        JSC::JSLockHolder lock(globalObject->vm());
        errorIfNeeded(*globalObject, createDOMException(globalObject, ExceptionCode::HierarchyRequestError));
    }
    if (auto closePromise = std::exchange(m_closePromise, nullptr))
        closePromise->reject(Exception { ExceptionCode::HierarchyRequestError });
    abortParser();
}

void HTMLStreamSink::didFinishParsing()
{
    m_finished = true;
    if (auto closePromise = std::exchange(m_closePromise, nullptr))
        closePromise->resolve();
}

HTMLStreamingClient::ElementAction HTMLStreamSink::sanitizeElement(const QualifiedName& name, Vector<Attribute>& attributes)
{
    if (!m_sanitizing)
        return ElementAction::Keep;
    const SanitizerElementNamespaceWithAttributes* entry;
    auto action = elementAction(name, *m_sanitizing, entry);
    // A template's contents are not its children, so they go with it.
    if (action == ElementAction::ReplaceWithChildren && name.matches(HTMLNames::templateTag))
        return ElementAction::Remove;
    if (action == ElementAction::Keep)
        attributes.removeAllMatching([&](auto& attribute) { return !keepsAttribute(attribute, entry, *m_sanitizing); });
    return action;
}

} // namespace

// https://html.spec.whatwg.org/multipage/dynamic-markup-insertion.html#stream-html
ExceptionOr<Ref<WritableStream>> HTMLParsingMethods::stream(Node& node, Where where, JSDOMGlobalObject& globalObject, Sanitizer&& sanitizer, bool safe, bool runScripts)
{
    auto insertion = insertionFor(node, where);
    if (insertion.hasException())
        return insertion.releaseException();
    auto [parent, before, context] = insertion.releaseReturnValue();
    if (!parent)
        return Exception { ExceptionCode::HierarchyRequestError };
    if (isScriptElement(*context))
        return Exception { ExceptionCode::NotSupportedError };
    auto sanitizingOrException = sanitizingFor(WTF::move(sanitizer), safe);
    if (sanitizingOrException.hasException())
        return sanitizingOrException.releaseException();
    auto sanitizing = sanitizingOrException.releaseReturnValue();

    // Streams sanitize each template as it is parsed, before its shadow root would attach.
    OptionSet<ParserContentPolicy> policy { ParserContentPolicy::AlwaysParseAsHTML, ParserContentPolicy::AllowDeclarativeShadowRoots };
    bool allowsScripts = !sanitizing || !sanitizing->safe;
    if (allowsScripts)
        policy.add(ParserContentPolicy::AllowScriptingContent);
    Ref root = DocumentFragment::create(protect(parent->document()));
    if (parent->usesNullCustomElementRegistry())
        root->setUsesNullCustomElementRegistry();
    Ref sink = HTMLStreamSink::create(*parent, before.get(), WTF::move(sanitizing));
    RefPtr registry = CustomElementRegistry::registryForNodeOrTreeScope(*parent, protect(parent->treeScope()));
    sink->setParser(HTMLDocumentParser::createForStreaming(root, *context, policy, registry.get(), sink, *parent, before.get(), runScripts && allowsScripts));
    auto result = WritableStream::create(globalObject, WTF::move(sink));
    if (result.hasException())
        return result;
    if (where == Where::Replace)
        parent->replaceAll(nullptr);
    else if (where == Where::ReplaceWith)
        node.remove();
    return result;
}

ExceptionOr<Ref<WritableStream>> HTMLParsingMethods::streamUnsafe(Node& node, Where where, ASCIILiteral method, JSDOMGlobalObject& globalObject, UnsafeOptions&& options)
{
    auto compliant = compliantParserOptions(protect(node.document().contextDocument()), WTF::move(options), true, sinkName(node, insertsChildren(where), method));
    if (compliant.hasException())
        return compliant.releaseException();
    auto compliantOptions = compliant.releaseReturnValue().first;
    return stream(node, where, globalObject, WTF::move(compliantOptions.sanitizer), false, compliantOptions.runScripts);
}

} // namespace WebCore
