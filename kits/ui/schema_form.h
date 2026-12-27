// Schema-Generated Parameter Form (docs/future-directions.md §3.4).
//
// Renders typed verb and recipe parameter forms directly from manifest/recipe JSON parameter
// schemas without hand-coding per-verb dialogs. Validation and typed JSON serialization live in
// the pure SchemaFormModel so callers and tests can exercise them without a window.
#pragma once

#include "ui.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace aurora {
namespace ui {

enum class FieldKind : uint8_t { String, Int, Float, Bool, Enum, Path };

const char* FieldKindName(FieldKind kind);

struct FieldSpec {
    std::string name;
    std::string label;
    std::string description;
    FieldKind kind = FieldKind::String;
    bool required = false;
    std::string default_value;
    std::optional<double> min_val;
    std::optional<double> max_val;
    std::vector<std::string> enum_values;

    bool operator==(const FieldSpec& other) const = default;
    bool operator!=(const FieldSpec& other) const = default;
};

struct FieldError {
    std::string field;
    std::string message;

    bool operator==(const FieldError& other) const = default;
    bool operator!=(const FieldError& other) const = default;
};

struct SchemaParseResult {
    bool ok = false;
    std::vector<FieldSpec> fields;
    std::string error;
};

// Parses manifest/recipe JSON parameter schemas safely, refusing malformed definitions cleanly.
// Accepts:
// - Array of field objects: [{"name":"width","type":"int","min":1,"max":8192,"default":1920}]
// - Wrapper object with "fields", "params", or "parameters" array
// - JSON Schema object with "properties" object and optional "required" string array
// - Compact manifest "input" map: {"input":{"width":"int","format":"enum:png,jpeg"}}
SchemaParseResult ParseFieldSpecsFromJson(const std::string& json_str);

class SchemaFormModel {
public:
    SchemaFormModel() = default;
    explicit SchemaFormModel(std::vector<FieldSpec> fields);

    // Parses JSON schema into a ready SchemaFormModel, or returns nullopt and sets `error`.
    static std::optional<SchemaFormModel> FromJson(const std::string& json_str,
                                                   std::string* error = nullptr);

    const std::vector<FieldSpec>& Fields() const { return fields_; }
    const FieldSpec* FindField(const std::string& name) const;
    size_t FieldCount() const { return fields_.size(); }

    // Updates the string value for `name`. Returns false when `name` is not in the schema.
    bool SetValue(const std::string& name, std::string val);
    std::string Value(const std::string& name) const;

    // Resets all field values back to their schema defaults.
    void ResetDefaults();

    // Validates all fields in declaration order, returning structured per-field errors.
    std::vector<FieldError> Validate() const;

    // Returns the validation error for a single field, or empty string when valid.
    std::string ErrorFor(const std::string& name) const;

    bool IsValid() const { return Validate().empty(); }

    // Serializes valid field values as a deterministic JSON object with properly typed numbers,
    // booleans, and escaped strings. Returns empty string and populates `error` if invalid.
    std::string ToArgsJson(std::string* error = nullptr) const;

private:
    std::string default_for(const FieldSpec& spec) const;
    std::string validate_field(const FieldSpec& spec, const std::string& raw) const;

    std::vector<FieldSpec> fields_;
    std::unordered_map<std::string, size_t> index_by_name_;
    std::vector<std::string> values_;
};

struct SchemaFormOptions {
    std::string title;
    std::string submit_label;
    std::function<void(const std::string& args_json)> on_submit;
    std::function<void()> on_change;
};

// Builds a reactive aurora::ui form node from `model` with labeled typed controls (TextField,
// NumberBox, Switch, RadioGroup) and per-field inline validation notes.
Desc BuildSchemaForm(SchemaFormModel& model, SchemaFormOptions opts = {});

}  // namespace ui
}  // namespace aurora
