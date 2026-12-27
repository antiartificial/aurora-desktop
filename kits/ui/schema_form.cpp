#include "schema_form.h"
#include "components/number_box.h"
#include "text_util.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <unordered_set>
#include <utility>

namespace aurora {
namespace ui {

namespace {

constexpr size_t kMaxSchemaBytes = 256 * 1024;
constexpr size_t kMaxSchemaFields = 128;
constexpr int kMaxJsonDepth = 32;

// ---- Self-contained strict JSON parser (keeps aurora_ui_tk bus-free) ---------------------------

struct JVal {
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    bool b = false;
    double num = 0.0;
    std::string raw_num;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;  // preserves declaration order

    const JVal* get(const std::string& key) const {
        if (type != Object) return nullptr;
        for (const auto& kv : obj) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& s) : s_(s) {}

    bool parse(JVal* out, std::string* err) {
        if (s_.size() > kMaxSchemaBytes) {
            *err = "schema exceeds 256 KiB size limit";
            return false;
        }
        skip_ws();
        if (!parse_value(out, 0, err)) return false;
        skip_ws();
        if (pos_ != s_.size()) {
            *err = "unexpected trailing content after JSON value";
            return false;
        }
        return true;
    }

private:
    void skip_ws() {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    static void append_utf8(std::string* out, uint32_t cp) {
        if (cp <= 0x7Fu) {
            out->push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out->push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out->push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out->push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out->push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out->push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out->push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool parse_hex4(uint32_t* out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + c - 'A');
            else return false;
        }
        *out = v;
        return true;
    }

    bool parse_string(std::string* out, std::string* err) {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            *err = "expected '\"'";
            return false;
        }
        ++pos_;
        out->clear();
        while (pos_ < s_.size()) {
            const unsigned char c = static_cast<unsigned char>(s_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20u) {
                *err = "unescaped control character in JSON string";
                return false;
            }
            if (c != '\\') {
                out->push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= s_.size()) {
                *err = "unterminated escape in JSON string";
                return false;
            }
            const char esc = s_[pos_++];
            switch (esc) {
                case '"': out->push_back('"'); break;
                case '\\': out->push_back('\\'); break;
                case '/': out->push_back('/'); break;
                case 'b': out->push_back('\b'); break;
                case 'f': out->push_back('\f'); break;
                case 'n': out->push_back('\n'); break;
                case 'r': out->push_back('\r'); break;
                case 't': out->push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(&cp)) {
                        *err = "invalid \\uXXXX escape in JSON string";
                        return false;
                    }
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                            *err = "unpaired UTF-16 high surrogate";
                            return false;
                        }
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!parse_hex4(&low) || low < 0xDC00u || low > 0xDFFFu) {
                            *err = "invalid UTF-16 low surrogate";
                            return false;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        *err = "unexpected UTF-16 low surrogate";
                        return false;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    *err = "unknown escape sequence in JSON string";
                    return false;
            }
        }
        *err = "unterminated JSON string";
        return false;
    }

    bool parse_number(JVal* out, std::string* err) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) {
            *err = "truncated JSON number";
            return false;
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        } else {
            *err = "invalid JSON number";
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                *err = "invalid fractional JSON number";
                return false;
            }
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                *err = "invalid exponent in JSON number";
                return false;
            }
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        const std::string raw = s_.substr(start, pos_ - start);
        char* endptr = nullptr;
        errno = 0;
        const double d = std::strtod(raw.c_str(), &endptr);
        if (errno == ERANGE || endptr != raw.c_str() + raw.size() || !std::isfinite(d)) {
            *err = "JSON number out of finite range";
            return false;
        }
        out->type = JVal::Number;
        out->num = d;
        out->raw_num = raw;
        return true;
    }

    bool parse_value(JVal* out, int depth, std::string* err) {
        if (depth > kMaxJsonDepth) {
            *err = "JSON nesting depth exceeds limit";
            return false;
        }
        skip_ws();
        if (pos_ >= s_.size()) {
            *err = "unexpected end of JSON input";
            return false;
        }
        const char c = s_[pos_];
        if (c == '"') {
            out->type = JVal::String;
            return parse_string(&out->str, err);
        }
        if (c == '{') {
            ++pos_;
            out->type = JVal::Object;
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            for (;;) {
                skip_ws();
                std::string key;
                if (!parse_string(&key, err)) return false;
                skip_ws();
                if (pos_ >= s_.size() || s_[pos_] != ':') {
                    *err = "expected ':' after object key";
                    return false;
                }
                ++pos_;
                JVal val;
                if (!parse_value(&val, depth + 1, err)) return false;
                out->obj.emplace_back(std::move(key), std::move(val));
                skip_ws();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == '}') {
                    ++pos_;
                    return true;
                }
                *err = "expected ',' or '}' in JSON object";
                return false;
            }
        }
        if (c == '[') {
            ++pos_;
            out->type = JVal::Array;
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            for (;;) {
                JVal elem;
                if (!parse_value(&elem, depth + 1, err)) return false;
                out->arr.push_back(std::move(elem));
                skip_ws();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == ']') {
                    ++pos_;
                    return true;
                }
                *err = "expected ',' or ']' in JSON array";
                return false;
            }
        }
        if (s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out->type = JVal::Bool;
            out->b = true;
            return true;
        }
        if (s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out->type = JVal::Bool;
            out->b = false;
            return true;
        }
        if (s_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out->type = JVal::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return parse_number(out, err);
        }
        *err = "unexpected character in JSON input";
        return false;
    }

    const std::string& s_;
    size_t pos_ = 0;
};

// ---- Helpers for parsing, validation, and serialization ----------------------------------------

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim_ascii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

bool has_control_or_nul(const std::string& s) {
    for (unsigned char c : s) {
        if (c < 0x20u || c == 0x7Fu) return true;
    }
    return false;
}

bool parse_kind_token(const std::string& raw, FieldKind* out) {
    const std::string lc = to_lower_ascii(trim_ascii(raw));
    if (lc == "string" || lc == "str" || lc == "text") {
        *out = FieldKind::String;
        return true;
    }
    if (lc == "int" || lc == "integer") {
        *out = FieldKind::Int;
        return true;
    }
    if (lc == "float" || lc == "number" || lc == "double") {
        *out = FieldKind::Float;
        return true;
    }
    if (lc == "bool" || lc == "boolean") {
        *out = FieldKind::Bool;
        return true;
    }
    if (lc == "enum" || lc == "choice") {
        *out = FieldKind::Enum;
        return true;
    }
    if (lc == "path" || lc == "file" || lc == "dir" || lc == "directory") {
        *out = FieldKind::Path;
        return true;
    }
    return false;
}

bool parse_strict_int64(const std::string& raw, int64_t* out) {
    if (raw.empty()) return false;
    size_t pos = 0;
    if (raw[pos] == '+' || raw[pos] == '-') ++pos;
    if (pos >= raw.size()) return false;
    for (size_t i = pos; i < raw.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(raw[i]))) return false;
    }
    int64_t v = 0;
    const char* begin = raw.data() + (raw[0] == '+' ? 1 : 0);
    const char* end = raw.data() + raw.size();
    const auto res = std::from_chars(begin, end, v);
    if (res.ec != std::errc() || res.ptr != end) return false;
    if (out) *out = v;
    return true;
}

bool parse_strict_finite_double(const std::string& raw, double* out) {
    if (raw.empty()) return false;
    for (unsigned char c : raw) {
        if (std::isspace(c)) return false;
    }
    // Reject hex floats and NaN/Inf spellings explicitly.
    for (char c : raw) {
        const char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!std::isdigit(static_cast<unsigned char>(c)) && c != '+' && c != '-' && c != '.' &&
            lc != 'e') {
            return false;
        }
    }
    char* endptr = nullptr;
    errno = 0;
    const double d = std::strtod(raw.c_str(), &endptr);
    if (errno == ERANGE || endptr != raw.c_str() + raw.size() || !std::isfinite(d)) return false;
    if (out) *out = d;
    return true;
}

std::string format_double_canonical(double v) {
    if (v == 0.0) return "0";
    char buf[64];
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    if (res.ec == std::errc()) {
        return std::string(buf, res.ptr);
    }
    std::snprintf(buf, sizeof(buf), "%.12g", v);
    return std::string(buf);
}

const char* kHex = "0123456789abcdef";

void put_u_escape(std::string* out, uint32_t cp) {
    out->append("\\u");
    out->push_back(kHex[(cp >> 12) & 0xf]);
    out->push_back(kHex[(cp >> 8) & 0xf]);
    out->push_back(kHex[(cp >> 4) & 0xf]);
    out->push_back(kHex[cp & 0xf]);
}

void put_json_string(std::string* out, const std::string& s) {
    out->push_back('"');
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"': out->append("\\\""); break;
            case '\\': out->append("\\\\"); break;
            case '\b': out->append("\\b"); break;
            case '\f': out->append("\\f"); break;
            case '\n': out->append("\\n"); break;
            case '\r': out->append("\\r"); break;
            case '\t': out->append("\\t"); break;
            default:
                if (c < 0x20u) {
                    put_u_escape(out, c);
                } else {
                    out->push_back(static_cast<char>(c));
                }
        }
    }
    out->push_back('"');
}

bool parse_field_object(const JVal& obj, const std::string& implicit_name, bool default_required,
                        FieldSpec* out, std::string* err) {
    if (obj.type != JVal::Object) {
        *err = "field definition must be a JSON object";
        return false;
    }
    FieldSpec spec;
    if (!implicit_name.empty()) {
        spec.name = implicit_name;
    } else {
        const JVal* n = obj.get("name");
        if (!n || n->type != JVal::String || n->str.empty()) {
            *err = "field definition is missing a non-empty string 'name'";
            return false;
        }
        spec.name = n->str;
    }
    if (has_control_or_nul(spec.name)) {
        *err = "field name contains control characters";
        return false;
    }

    if (const JVal* lbl = obj.get("label")) {
        if (lbl->type != JVal::String) {
            *err = "field '" + spec.name + "' has non-string 'label'";
            return false;
        }
        spec.label = lbl->str;
    } else if (const JVal* title = obj.get("title")) {
        if (title->type != JVal::String) {
            *err = "field '" + spec.name + "' has non-string 'title'";
            return false;
        }
        spec.label = title->str;
    }
    if (spec.label.empty()) spec.label = spec.name;

    if (const JVal* desc = obj.get("description")) {
        if (desc->type != JVal::String) {
            *err = "field '" + spec.name + "' has non-string 'description'";
            return false;
        }
        spec.description = desc->str;
    }

    const JVal* enum_arr = obj.get("enum");
    if (!enum_arr) enum_arr = obj.get("enum_values");
    if (!enum_arr) enum_arr = obj.get("values");
    if (enum_arr) {
        if (enum_arr->type != JVal::Array || enum_arr->arr.empty()) {
            *err = "field '" + spec.name + "' has invalid or empty enum values";
            return false;
        }
        for (const JVal& item : enum_arr->arr) {
            if (item.type != JVal::String || item.str.empty()) {
                *err = "field '" + spec.name + "' enum values must be non-empty strings";
                return false;
            }
            spec.enum_values.push_back(item.str);
        }
    }

    const JVal* type_val = obj.get("type");
    if (!type_val) type_val = obj.get("kind");
    if (type_val) {
        if (type_val->type != JVal::String) {
            *err = "field '" + spec.name + "' has non-string 'type'";
            return false;
        }
        if (!parse_kind_token(type_val->str, &spec.kind)) {
            *err = "field '" + spec.name + "' has unsupported type '" + type_val->str + "'";
            return false;
        }
        if (spec.kind == FieldKind::String) {
            if (!spec.enum_values.empty()) {
                spec.kind = FieldKind::Enum;
            } else if (const JVal* fmt = obj.get("format")) {
                if (fmt->type != JVal::String) {
                    *err = "field '" + spec.name + "' has non-string 'format'";
                    return false;
                }
                const std::string flc = to_lower_ascii(fmt->str);
                if (flc == "path" || flc == "file" || flc == "directory") {
                    spec.kind = FieldKind::Path;
                }
            }
        }
    } else if (!spec.enum_values.empty()) {
        spec.kind = FieldKind::Enum;
    } else {
        *err = "field '" + spec.name + "' is missing 'type'";
        return false;
    }

    if (spec.kind == FieldKind::Enum && spec.enum_values.empty()) {
        *err = "enum field '" + spec.name + "' requires non-empty enum values";
        return false;
    }

    spec.required = default_required;
    if (const JVal* req = obj.get("required")) {
        if (req->type != JVal::Bool) {
            *err = "field '" + spec.name + "' has non-boolean 'required'";
            return false;
        }
        spec.required = req->b;
    }

    const JVal* def = obj.get("default");
    if (!def) def = obj.get("default_value");
    if (def && def->type != JVal::Null) {
        switch (def->type) {
            case JVal::String: spec.default_value = def->str; break;
            case JVal::Bool: spec.default_value = def->b ? "true" : "false"; break;
            case JVal::Number: spec.default_value = def->raw_num; break;
            default:
                *err = "field '" + spec.name + "' has unsupported default value type";
                return false;
        }
    }

    const JVal* min_v = obj.get("min");
    if (!min_v) min_v = obj.get("minimum");
    if (min_v && min_v->type != JVal::Null) {
        if (min_v->type != JVal::Number) {
            *err = "field '" + spec.name + "' has non-numeric 'min'";
            return false;
        }
        spec.min_val = min_v->num;
    }

    const JVal* max_v = obj.get("max");
    if (!max_v) max_v = obj.get("maximum");
    if (max_v && max_v->type != JVal::Null) {
        if (max_v->type != JVal::Number) {
            *err = "field '" + spec.name + "' has non-numeric 'max'";
            return false;
        }
        spec.max_val = max_v->num;
    }

    if (spec.min_val && spec.max_val && *spec.min_val > *spec.max_val) {
        *err = "field '" + spec.name + "' has min > max";
        return false;
    }

    *out = std::move(spec);
    return true;
}

bool parse_compact_input_entry(const std::string& name, const JVal& val, FieldSpec* out,
                               std::string* err) {
    if (name.empty() || has_control_or_nul(name)) {
        *err = "invalid input parameter name";
        return false;
    }
    if (val.type == JVal::Object) {
        return parse_field_object(val, name, false, out, err);
    }
    if (val.type != JVal::String || val.str.empty()) {
        *err = "input parameter '" + name + "' must be a type string or field object";
        return false;
    }
    FieldSpec spec;
    spec.name = name;
    spec.label = name;
    const std::string raw = trim_ascii(val.str);
    if (raw.rfind("enum:", 0) == 0) {
        spec.kind = FieldKind::Enum;
        std::string rest = raw.substr(5);
        size_t start = 0;
        while (start <= rest.size()) {
            const size_t comma = rest.find(',', start);
            const std::string item =
                trim_ascii(rest.substr(start, comma == std::string::npos ? std::string::npos
                                                                         : comma - start));
            if (!item.empty()) spec.enum_values.push_back(item);
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        if (spec.enum_values.empty()) {
            *err = "enum parameter '" + name + "' has no choices";
            return false;
        }
    } else if (!parse_kind_token(raw, &spec.kind)) {
        *err = "input parameter '" + name + "' has unsupported type '" + raw + "'";
        return false;
    }
    *out = std::move(spec);
    return true;
}

// ---- Inline validation note widget (0 px tall when valid, red caption when invalid) ------------

class ValidationNoteNode final : public Node {
public:
    explicit ValidationNoteNode(State<std::string>* error_state) : error_(error_state) {
        if (error_) error_->attach(this);
    }

    const char* Role() const override { return "alert"; }

    Size Measure(const Env& e, Constraints c) override {
        const std::string msg = error_ ? error_->get() : std::string();
        if (msg.empty()) return Size{c.max_w >= 0 ? c.max_w : 0.0f, 0.0f};
        const TextStyle st{Ratio(0.85f), false, false, true, e.destructive};
        const float h = TextHeight(e, st) + 2.0f;
        const float w = au_text_width(e.face(st), e.sized(st), msg.c_str(), -1);
        return Size{c.max_w >= 0 ? std::min(c.max_w, w) : w, h};
    }

    void Draw(au_surface* s, const Env& e) override {
        const std::string msg = error_ ? error_->get() : std::string();
        if (msg.empty() || frame.w <= 0 || frame.h <= 0) return;
        const TextStyle st{Ratio(0.85f), false, false, true, e.destructive};
        const std::string shown = elide_end(e.face(st), e.sized(st), msg, frame.w);
        const float base = BaselineIn(e, frame, st);
        au_text_draw(s, e.face(st), e.sized(st), shown.c_str(), -1, frame.x, base, e.destructive);
    }

private:
    State<std::string>* error_ = nullptr;
};

// ---- SchemaFormNode: owns per-field reactive State cells safely ahead of the Desc tree ---------

struct FieldBinding {
    std::string name;
    FieldKind kind = FieldKind::String;
    std::unique_ptr<State<std::string>> text_state;
    std::unique_ptr<State<double>> num_state;
    std::unique_ptr<State<bool>> bool_state;
    std::unique_ptr<State<int>> enum_state;
    std::unique_ptr<State<std::string>> error_state;
};

class SchemaFormNode final : public Node {
public:
    SchemaFormNode(SchemaFormModel* model, SchemaFormOptions opts)
        : model_(model), opts_(std::move(opts)) {
        build();
    }

    const char* Role() const override { return "form"; }

    Size Measure(const Env& e, Constraints c) override {
        return root_ ? root_->Measure(e, shrink(c)) : Size{};
    }

    void Place(Rect r) override {
        frame = r;
        if (root_) {
            root_->parent = this;
            root_->Place(inner());
        }
    }

    void Draw(au_surface* s, const Env& e) override {
        if (root_) root_->Draw(s, e);
    }

    Node* HitTest(float x, float y) override {
        if (!frame.has(x, y)) return nullptr;
        return root_ ? root_->HitTest(x, y) : this;
    }

    void Children(std::vector<Node*>* out) override {
        if (root_) out->push_back(root_.get());
    }

    void Attached(Window* w) override {
        window_ = w;
        for (FieldBinding& b : bindings_) {
            if (b.text_state) b.text_state->bind(w);
            if (b.num_state) b.num_state->bind(w);
            if (b.bool_state) b.bool_state->bind(w);
            if (b.enum_state) b.enum_state->bind(w);
            if (b.error_state) b.error_state->bind(w);
        }
        if (form_error_) form_error_->bind(w);
    }

private:
    void refresh_errors() {
        if (!model_) return;
        for (FieldBinding& b : bindings_) {
            if (b.error_state) b.error_state->set(model_->ErrorFor(b.name));
        }
        if (window_) window_->Invalidate();
    }

    void build() {
        std::vector<Desc> rows;
        if (!opts_.title.empty()) {
            rows.push_back(Label(opts_.title).style(TextStyle{Ratio(1.15f), true}));
        }

        if (model_) {
            bindings_.reserve(model_->Fields().size());
            for (const FieldSpec& spec : model_->Fields()) {
                FieldBinding fb;
                fb.name = spec.name;
                fb.kind = spec.kind;
                fb.error_state = std::make_unique<State<std::string>>(model_->ErrorFor(spec.name));
                State<std::string>* err_ptr = fb.error_state.get();
                const std::string field_name = spec.name;
                const std::string initial = model_->Value(spec.name);

                std::vector<Desc> field_rows;
                const std::string heading =
                    (spec.label.empty() ? spec.name : spec.label) + (spec.required ? " *" : "");
                if (spec.kind != FieldKind::Bool) {
                    field_rows.push_back(Label(heading).style(TextStyle{Ratio(0.95f), true}));
                }

                Desc control;
                switch (spec.kind) {
                    case FieldKind::String:
                    case FieldKind::Path: {
                        fb.text_state = std::make_unique<State<std::string>>(initial);
                        FieldOpts fopts;
                        fopts.placeholder = !spec.description.empty()
                                                ? spec.description
                                                : (spec.kind == FieldKind::Path ? "/path/to/file"
                                                                                : spec.default_value);
                        control = TextField(
                            *fb.text_state,
                            [this, field_name, err_ptr](const std::string& val) {
                                if (!model_) return;
                                model_->SetValue(field_name, val);
                                err_ptr->set(model_->ErrorFor(field_name));
                                if (opts_.on_change) opts_.on_change();
                            },
                            nullptr, nullptr, fopts);
                        break;
                    }
                    case FieldKind::Int:
                    case FieldKind::Float: {
                        double lo = spec.min_val.value_or(-1.0e9);
                        double hi = spec.max_val.value_or(1.0e9);
                        double start_v = lo > 0.0 ? lo : (hi < 0.0 ? hi : 0.0);
                        double parsed = 0.0;
                        if (parse_strict_finite_double(initial, &parsed)) {
                            start_v = ClampNumber(parsed, lo, hi);
                        }
                        const double step = spec.kind == FieldKind::Int
                                                ? 1.0
                                                : ((hi - lo) <= 2.0 ? 0.05 : 0.1);
                        fb.num_state = std::make_unique<State<double>>(start_v);
                        const bool is_int = spec.kind == FieldKind::Int;
                        control = NumberBox(
                            *fb.num_state, lo, hi, step,
                            [this, field_name, is_int, err_ptr](double val) {
                                if (!model_) return;
                                const std::string encoded =
                                    is_int ? std::to_string(static_cast<int64_t>(std::llround(val)))
                                           : format_double_canonical(val);
                                model_->SetValue(field_name, encoded);
                                err_ptr->set(model_->ErrorFor(field_name));
                                if (opts_.on_change) opts_.on_change();
                            });
                        break;
                    }
                    case FieldKind::Bool: {
                        const bool on = initial == "true";
                        fb.bool_state = std::make_unique<State<bool>>(on);
                        control = Switch(
                            heading, *fb.bool_state,
                            [this, field_name, err_ptr](bool next) {
                                if (!model_) return;
                                model_->SetValue(field_name, next ? "true" : "false");
                                err_ptr->set(model_->ErrorFor(field_name));
                                if (opts_.on_change) opts_.on_change();
                            });
                        break;
                    }
                    case FieldKind::Enum: {
                        int chosen = -1;
                        for (size_t i = 0; i < spec.enum_values.size(); ++i) {
                            if (spec.enum_values[i] == initial) {
                                chosen = static_cast<int>(i);
                                break;
                            }
                        }
                        fb.enum_state = std::make_unique<State<int>>(chosen);
                        const bool horizontal = spec.enum_values.size() <= 4;
                        std::vector<std::string> choices = spec.enum_values;
                        control = RadioGroup(
                            choices, *fb.enum_state,
                            [this, field_name, choices, err_ptr](int idx) {
                                if (!model_) return;
                                if (idx >= 0 && static_cast<size_t>(idx) < choices.size()) {
                                    model_->SetValue(field_name, choices[static_cast<size_t>(idx)]);
                                }
                                err_ptr->set(model_->ErrorFor(field_name));
                                if (opts_.on_change) opts_.on_change();
                            },
                            horizontal);
                        break;
                    }
                }

                if (control) {
                    control = control.name("field:" + spec.name);
                    field_rows.push_back(std::move(control));
                }
                if (!spec.description.empty()) {
                    field_rows.push_back(
                        Label(spec.description).style(TextStyle{Ratio(0.85f), false, false, false}));
                }
                field_rows.push_back(Desc(std::make_shared<ValidationNoteNode>(err_ptr)));
                bindings_.push_back(std::move(fb));
                rows.push_back(VStack(std::move(field_rows), 0.35f));
            }
        }

        if (!opts_.submit_label.empty()) {
            form_error_ = std::make_unique<State<std::string>>(std::string());
            rows.push_back(Desc(std::make_shared<ValidationNoteNode>(form_error_.get())));
            rows.push_back(Button(opts_.submit_label, [this] {
                               if (!model_) return;
                               refresh_errors();
                               std::string err;
                               const std::string json = model_->ToArgsJson(&err);
                               if (json.empty()) {
                                   if (form_error_) form_error_->set(err);
                                   return;
                               }
                               if (form_error_) form_error_->set({});
                               if (opts_.on_submit) opts_.on_submit(json);
                           }).name("schema-form-submit"));
        }

        root_ = VStack(std::move(rows), 1.0f).padding(1.0f);
    }

    SchemaFormModel* model_ = nullptr;
    SchemaFormOptions opts_;
    Window* window_ = nullptr;
    // Declared BEFORE `root_` so child nodes detach before State cells are destroyed.
    std::vector<FieldBinding> bindings_;
    std::unique_ptr<State<std::string>> form_error_;
    Desc root_;
};

}  // namespace

const char* FieldKindName(FieldKind kind) {
    switch (kind) {
        case FieldKind::String: return "string";
        case FieldKind::Int: return "int";
        case FieldKind::Float: return "float";
        case FieldKind::Bool: return "bool";
        case FieldKind::Enum: return "enum";
        case FieldKind::Path: return "path";
    }
    return "string";
}

SchemaParseResult ParseFieldSpecsFromJson(const std::string& json_str) {
    SchemaParseResult result;
    JVal root;
    JsonParser parser(json_str);
    if (!parser.parse(&root, &result.error)) {
        return result;
    }

    std::vector<FieldSpec> specs;
    std::unordered_set<std::string> seen;

    auto add_spec = [&](FieldSpec spec) -> bool {
        if (specs.size() >= kMaxSchemaFields) {
            result.error = "schema exceeds maximum field count";
            return false;
        }
        if (!seen.insert(spec.name).second) {
            result.error = "duplicate field name '" + spec.name + "'";
            return false;
        }
        specs.push_back(std::move(spec));
        return true;
    };

    auto parse_array = [&](const JVal& arr) -> bool {
        if (arr.type != JVal::Array) {
            result.error = "fields list must be a JSON array";
            return false;
        }
        for (const JVal& elem : arr.arr) {
            FieldSpec spec;
            if (!parse_field_object(elem, {}, false, &spec, &result.error)) return false;
            if (!add_spec(std::move(spec))) return false;
        }
        return true;
    };

    if (root.type == JVal::Array) {
        if (!parse_array(root)) return result;
    } else if (root.type == JVal::Object) {
        const JVal* arr = root.get("fields");
        if (!arr) arr = root.get("params");
        if (!arr) arr = root.get("parameters");
        if (arr) {
            if (!parse_array(*arr)) return result;
        } else if (const JVal* props = root.get("properties")) {
            if (props->type != JVal::Object) {
                result.error = "'properties' must be a JSON object";
                return result;
            }
            std::unordered_set<std::string> req_set;
            if (const JVal* req = root.get("required")) {
                if (req->type != JVal::Array) {
                    result.error = "'required' must be an array of field names";
                    return result;
                }
                for (const JVal& item : req->arr) {
                    if (item.type != JVal::String || item.str.empty()) {
                        result.error = "'required' entries must be non-empty strings";
                        return result;
                    }
                    req_set.insert(item.str);
                }
            }
            for (const auto& kv : props->obj) {
                FieldSpec spec;
                const bool is_req = req_set.count(kv.first) > 0;
                if (!parse_field_object(kv.second, kv.first, is_req, &spec, &result.error)) {
                    return result;
                }
                if (!add_spec(std::move(spec))) return result;
            }
        } else if (const JVal* input = root.get("input")) {
            if (input->type != JVal::Object) {
                result.error = "'input' must be a JSON object";
                return result;
            }
            for (const auto& kv : input->obj) {
                FieldSpec spec;
                if (!parse_compact_input_entry(kv.first, kv.second, &spec, &result.error)) {
                    return result;
                }
                if (!add_spec(std::move(spec))) return result;
            }
        } else {
            result.error =
                "schema object must contain 'fields', 'params', 'parameters', 'properties', or 'input'";
            return result;
        }
    } else {
        result.error = "schema JSON root must be an object or array";
        return result;
    }

    result.ok = true;
    result.fields = std::move(specs);
    return result;
}

SchemaFormModel::SchemaFormModel(std::vector<FieldSpec> fields) : fields_(std::move(fields)) {
    index_by_name_.reserve(fields_.size());
    values_.resize(fields_.size());
    for (size_t i = 0; i < fields_.size(); ++i) {
        if (fields_[i].label.empty()) fields_[i].label = fields_[i].name;
        index_by_name_[fields_[i].name] = i;
        values_[i] = default_for(fields_[i]);
    }
}

std::optional<SchemaFormModel> SchemaFormModel::FromJson(const std::string& json_str,
                                                         std::string* error) {
    SchemaParseResult parsed = ParseFieldSpecsFromJson(json_str);
    if (!parsed.ok) {
        if (error) *error = parsed.error;
        return std::nullopt;
    }
    return SchemaFormModel(std::move(parsed.fields));
}

const FieldSpec* SchemaFormModel::FindField(const std::string& name) const {
    const auto it = index_by_name_.find(name);
    if (it == index_by_name_.end()) return nullptr;
    return &fields_[it->second];
}

bool SchemaFormModel::SetValue(const std::string& name, std::string val) {
    const auto it = index_by_name_.find(name);
    if (it == index_by_name_.end()) return false;
    values_[it->second] = std::move(val);
    return true;
}

std::string SchemaFormModel::Value(const std::string& name) const {
    const auto it = index_by_name_.find(name);
    if (it == index_by_name_.end()) return {};
    return values_[it->second];
}

std::string SchemaFormModel::default_for(const FieldSpec& spec) const {
    if (!spec.default_value.empty()) return spec.default_value;
    if (spec.kind == FieldKind::Bool) return "false";
    return {};
}

void SchemaFormModel::ResetDefaults() {
    for (size_t i = 0; i < fields_.size(); ++i) {
        values_[i] = default_for(fields_[i]);
    }
}

std::string SchemaFormModel::validate_field(const FieldSpec& spec, const std::string& raw) const {
    if (raw.empty()) {
        if (spec.required) return "Required field";
        return {};
    }

    switch (spec.kind) {
        case FieldKind::String:
            return {};

        case FieldKind::Int: {
            int64_t v = 0;
            if (!parse_strict_int64(raw, &v)) {
                return "Must be a whole integer";
            }
            if (spec.min_val && static_cast<double>(v) < *spec.min_val) {
                return "Must be at least " + format_double_canonical(*spec.min_val);
            }
            if (spec.max_val && static_cast<double>(v) > *spec.max_val) {
                return "Must be at most " + format_double_canonical(*spec.max_val);
            }
            return {};
        }

        case FieldKind::Float: {
            double v = 0.0;
            if (!parse_strict_finite_double(raw, &v)) {
                return "Must be a finite number";
            }
            if (spec.min_val && v < *spec.min_val) {
                return "Must be at least " + format_double_canonical(*spec.min_val);
            }
            if (spec.max_val && v > *spec.max_val) {
                return "Must be at most " + format_double_canonical(*spec.max_val);
            }
            return {};
        }

        case FieldKind::Bool:
            if (raw != "true" && raw != "false") {
                return "Must be true or false";
            }
            return {};

        case FieldKind::Enum: {
            const bool found = std::find(spec.enum_values.begin(), spec.enum_values.end(), raw) !=
                               spec.enum_values.end();
            if (!found) {
                return "Must be one of the allowed choices";
            }
            return {};
        }

        case FieldKind::Path:
            for (unsigned char c : raw) {
                if (c == '\0' || c == '\n' || c == '\r' || c < 0x20u || c == 0x7Fu) {
                    return "Path cannot contain NUL, newlines, or control characters";
                }
            }
            if (trim_ascii(raw).empty()) {
                return "Path cannot be blank";
            }
            return {};
    }
    return {};
}

std::vector<FieldError> SchemaFormModel::Validate() const {
    std::vector<FieldError> errors;
    for (size_t i = 0; i < fields_.size(); ++i) {
        std::string msg = validate_field(fields_[i], values_[i]);
        if (!msg.empty()) {
            errors.push_back(FieldError{fields_[i].name, std::move(msg)});
        }
    }
    return errors;
}

std::string SchemaFormModel::ErrorFor(const std::string& name) const {
    const auto it = index_by_name_.find(name);
    if (it == index_by_name_.end()) return {};
    return validate_field(fields_[it->second], values_[it->second]);
}

std::string SchemaFormModel::ToArgsJson(std::string* error) const {
    const std::vector<FieldError> errs = Validate();
    if (!errs.empty()) {
        if (error) {
            *error = errs.front().field + ": " + errs.front().message;
        }
        return {};
    }

    std::string out;
    out.push_back('{');
    bool first = true;
    for (size_t i = 0; i < fields_.size(); ++i) {
        const FieldSpec& spec = fields_[i];
        const std::string& raw = values_[i];
        if (raw.empty() && !spec.required) {
            if (spec.kind != FieldKind::Bool) continue;
        }
        if (!first) out.push_back(',');
        first = false;
        put_json_string(&out, spec.name);
        out.push_back(':');
        switch (spec.kind) {
            case FieldKind::String:
            case FieldKind::Enum:
            case FieldKind::Path:
                put_json_string(&out, raw);
                break;
            case FieldKind::Int: {
                int64_t v = 0;
                parse_strict_int64(raw, &v);
                out.append(std::to_string(v));
                break;
            }
            case FieldKind::Float: {
                double v = 0.0;
                parse_strict_finite_double(raw, &v);
                out.append(format_double_canonical(v));
                break;
            }
            case FieldKind::Bool:
                out.append(raw == "true" ? "true" : "false");
                break;
        }
    }
    out.push_back('}');
    return out;
}

Desc BuildSchemaForm(SchemaFormModel& model, SchemaFormOptions opts) {
    return Desc(std::make_shared<SchemaFormNode>(&model, std::move(opts)));
}

}  // namespace ui
}  // namespace aurora
