#pragma once
#include <cstring>
#include <string>
#include <string_view>
extern "C" {
#include "shell/app.h"
#include "rabbit2/internal.h"
}

namespace AgentJson {
// Use Rabbit2's JSON codec. A response and its arguments share a short-lived
// arena: no VM code is run, so its collector keeps everything. No model data
// survives it except serialized messages and the selected project's edits.
struct Json {
    r2_vm vm;
    Json() { r2_vm_init(&vm); }
    ~Json() { r2_vm_free(&vm); }

    r2_val parse(std::string_view text) {
        r2_val value{};
        if (!r2_json_parse_str(&vm, text.data(), text.size(), &value) || vm.has_error) return {};
        return value;
    }

    std::string encode(r2_val value) {
        auto *text = r2_json_encode_val(&vm, value);
        if (!text) throw std::bad_alloc();
        // Names, compiler messages and replies can hold any bytes, JSON only UTF-8.
        std::string json(text->data, text->len);
        repair_utf8(json.data(), json.size());
        return json;
    }

    std::string quote(std::string_view text) {
        auto *s = r2_str_new(&vm, text.data(), text.size());
        if (!s) throw std::bad_alloc();
        return encode(R2_VOBJ(R2_STR, s));
    }
};

inline r2_val field(r2_val object, const char *key) {
    r2_val result{};
    if (object.type == R2_MAP) r2_map_get_cstr((r2_map *)object.obj, key, &result);
    return result;
}

inline const char *text(r2_val value) {
    if (value.type != R2_STR) return nullptr;
    auto *s = (r2_str *)value.obj;
    return std::memchr(s->data, 0, s->len) ? nullptr : s->data;
}
} // namespace AgentJson
