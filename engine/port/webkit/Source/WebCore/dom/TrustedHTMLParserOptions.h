#pragma once

#include "ScriptWrappable.h"
#include "SetHTMLUnsafeOptions.h"
#include <wtf/Ref.h>
#include <wtf/RefCounted.h>

namespace WebCore {

// https://w3c.github.io/trusted-types/dist/spec/#trustedhtmlparseroptions
// An immutable wrapper around parser options a policy vetted.
class TrustedHTMLParserOptions : public ScriptWrappable, public RefCounted<TrustedHTMLParserOptions> {
    WTF_MAKE_TZONE_ALLOCATED(TrustedHTMLParserOptions);
public:
    static Ref<TrustedHTMLParserOptions> create(SetHTMLUnsafeOptions&& options) { return adoptRef(*new TrustedHTMLParserOptions(WTF::move(options))); }

    const SetHTMLUnsafeOptions& options() const { return m_options; }

private:
    explicit TrustedHTMLParserOptions(SetHTMLUnsafeOptions&& options)
        : m_options(WTF::move(options))
    {
    }

    const SetHTMLUnsafeOptions m_options;
};

} // namespace WebCore
