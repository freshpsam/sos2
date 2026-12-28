#pragma once
#include <WebCore/CertificateSummary.h>
#include <optional>

namespace WebCore {
// Certificates are verified while connecting (programs/http) and then forgotten: nothing shows them.
class CertificateInfo {
public:
    CertificateInfo isolatedCopy() const { return *this; }

    bool isEmpty() const { return true; }

    std::optional<CertificateSummary> summary() const { return std::nullopt; }

    bool operator==(const CertificateInfo &) const = default;
};
}
