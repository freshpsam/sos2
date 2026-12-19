// The system settings directory is outside the project tree and hidden
// from FTP. All Shells, including Telnet, can read this plain-text file.
#include "agent_config.h"
#include "agent_json.h"
#include <charconv>
#include <cerrno>
#include <cstdio>
extern "C" {
#include "shell.h"
}

using std::string;
using std::string_view;
using SOS2::HTTP::Request;
using namespace AgentJson;

namespace {
// Accept a provider base (including its API version) or a complete URL.
// Never follow a redirect with credentials or project files.
bool endpoint(string_view url, Request &request) {
    request.tls = url.starts_with("https://");
    if (!request.tls && !url.starts_with("http://")) return false;
    url.remove_prefix(request.tls ? 8 : 7);
    if (url.find_first_of(" #?@\\") != string_view::npos) return false;
    auto slash = url.find('/');
    auto host = url.substr(0, slash);
    request.port = request.tls ? 443 : 80;
    auto colon = host.find(':');
    if (colon != string_view::npos) {
        auto port = host.substr(colon + 1);
        auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), request.port);
        if (error != std::errc() || end != port.data() + port.size() ||
            !request.port || request.port > 65535) return false;
        host = host.substr(0, colon);
    }
    if (!user_net_host_valid(host.data(), host.size())) return false;
    request.host = host;
    request.target = slash == string_view::npos ? "" : url.substr(slash);
    while (request.target.ends_with('/')) request.target.pop_back();
    if (!request.target.ends_with("/chat/completions")) request.target += "/chat/completions";
    request.method = "POST";
    request.headers.emplace_back("Content-Type", "application/json");
    request.stallMs = 180000;
    request.timeoutMs = 300000;
    return true;
}

bool setting(r2_val object, const char *name, string &value) {
    r2_val item;
    if (!r2_map_get_cstr((r2_map *)object.obj, name, &item)) return true;
    const char *s = text(item);
    if (!s || strlen(s) > 4096) return false;
    for (const char *c = s; *c; ++c)
        if (*c < ' ' || *c > '~') return false;
    value = s;
    return true;
}
} // namespace

const char *AgentConfig::load() {
    FILE *file = fopen(SHELL_CONFIG, "r");
    if (!file) return errno == ENOENT ? "Missing Shell config." : "Cannot open Shell config.";
    char data[32768 + 1]; // Shell editor limit
    size_t size = fread(data, 1, sizeof(data), file);
    bool failed = ferror(file);
    fclose(file);
    if (failed) return "Cannot read Shell config.";
    if (size == sizeof(data)) return "Shell config exceeds 32 KiB.";

    Json json;
    auto root = json.parse(string_view(data, size));
    if (root.type != R2_MAP) return "Shell config must be a JSON object.";
    auto agent = field(root, "agent");
    if (agent.type != R2_MAP) return "Shell config needs an agent object.";
    if (!setting(agent, "api_base", base) || !endpoint(base, request))
        return "agent.api_base must be a valid HTTP or HTTPS URL.";
    if (!setting(agent, "model", model) || model.find_first_not_of(' ') == string::npos)
        return "agent.model must be a nonempty model name.";

    string key, keyFor;
    if (!setting(agent, "api_key", key) || key.find(' ') != string::npos)
        return "agent.api_key must be a string without spaces or control characters.";
    if (!setting(agent, "key_for", keyFor))
        return "agent.key_for must be a string.";
    if (!key.empty()) {
        if (!request.tls) return "agent.api_key requires HTTPS. Remove the key or change agent.api_base.";
        // Earlier Shell versions recorded the URL with the saved key.
        if (!keyFor.empty() && keyFor != base) return "agent.key_for does not match agent.api_base.";
        request.headers.emplace_back("Authorization", "Bearer " + key);
    }
    return nullptr;
}
