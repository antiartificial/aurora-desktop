#include "schema_form.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace aurora::ui;

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        ++checks;                                                              \
        if (!(cond)) {                                                         \
            ++fails;                                                           \
            std::printf("  FAIL %s:%d: ", __FILE__, __LINE__);                 \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
        }                                                                      \
    } while (0)

static Node* find_named(Node* root, const std::string& target) {
    if (!root) return nullptr;
    if (root->name == target) return root;
    std::vector<Node*> kids;
    root->Children(&kids);
    for (Node* k : kids) {
        if (Node* hit = find_named(k, target)) return hit;
    }
    return nullptr;
}

int main() {
    // 1. Parse JSON Schema object ("properties" + "required") covering all 6 FieldKinds.
    const std::string resize_schema = R"({
        "type": "object",
        "required": ["width", "format", "output"],
        "properties": {
            "tag": {
                "type": "string",
                "title": "Tag",
                "description": "Optional suffix label",
                "default": "thumb"
            },
            "width": {
                "type": "integer",
                "title": "Target Width",
                "minimum": 16,
                "maximum": 8192,
                "default": 1280
            },
            "quality": {
                "type": "number",
                "title": "Quality",
                "minimum": 0.1,
                "maximum": 1.0,
                "default": 0.85
            },
            "overwrite": {
                "type": "boolean",
                "title": "Overwrite Existing",
                "default": false
            },
            "format": {
                "type": "string",
                "title": "Output Format",
                "enum": ["png", "jpeg", "webp"],
                "default": "webp"
            },
            "output": {
                "type": "path",
                "title": "Output Path",
                "description": "Destination file or directory"
            }
        }
    })";

    const SchemaParseResult parsed = ParseFieldSpecsFromJson(resize_schema);
    CHECK(parsed.ok, "valid JSON Schema parses cleanly: %s", parsed.error.c_str());
    CHECK(parsed.fields.size() == 6, "parsed 6 fields, got %zu", parsed.fields.size());
    if (parsed.fields.size() == 6) {
        CHECK(parsed.fields[0].name == "tag" && parsed.fields[0].kind == FieldKind::String &&
                  !parsed.fields[0].required && parsed.fields[0].default_value == "thumb",
              "field 0 (String) parsed accurately");
        CHECK(parsed.fields[1].name == "width" && parsed.fields[1].kind == FieldKind::Int &&
                  parsed.fields[1].required && parsed.fields[1].min_val == 16.0 &&
                  parsed.fields[1].max_val == 8192.0 && parsed.fields[1].default_value == "1280",
              "field 1 (Int) parsed accurately");
        CHECK(parsed.fields[2].name == "quality" && parsed.fields[2].kind == FieldKind::Float &&
                  !parsed.fields[2].required && parsed.fields[2].min_val == 0.1 &&
                  parsed.fields[2].max_val == 1.0 && parsed.fields[2].default_value == "0.85",
              "field 2 (Float) parsed accurately");
        CHECK(parsed.fields[3].name == "overwrite" && parsed.fields[3].kind == FieldKind::Bool &&
                  parsed.fields[3].default_value == "false",
              "field 3 (Bool) parsed accurately");
        CHECK(parsed.fields[4].name == "format" && parsed.fields[4].kind == FieldKind::Enum &&
                  parsed.fields[4].required && parsed.fields[4].enum_values.size() == 3 &&
                  parsed.fields[4].default_value == "webp",
              "field 4 (Enum) parsed accurately");
        CHECK(parsed.fields[5].name == "output" && parsed.fields[5].kind == FieldKind::Path &&
                  parsed.fields[5].required,
              "field 5 (Path) parsed accurately");
    }

    // 2. Also parse array-of-fields shape and compact manifest "input" map shape.
    const SchemaParseResult arr_parsed = ParseFieldSpecsFromJson(
        R"({"fields":[{"name":"copies","kind":"int","min":1,"max":10,"required":true,"default":2}]})");
    CHECK(arr_parsed.ok && arr_parsed.fields.size() == 1 &&
              arr_parsed.fields[0].kind == FieldKind::Int && arr_parsed.fields[0].required,
          "fields-array schema parses cleanly");

    const SchemaParseResult compact_parsed = ParseFieldSpecsFromJson(
        R"({"input":{"mode":"enum:fast,best","dest":"path","strip":"bool"}})");
    CHECK(compact_parsed.ok && compact_parsed.fields.size() == 3 &&
              compact_parsed.fields[0].kind == FieldKind::Enum &&
              compact_parsed.fields[0].enum_values.size() == 2 &&
              compact_parsed.fields[1].kind == FieldKind::Path &&
              compact_parsed.fields[2].kind == FieldKind::Bool,
          "compact manifest input map parses cleanly");

    // 3. Malformed schemas are cleanly refused.
    const char* bad_schemas[] = {
        "",
        "{not json",
        R"([{"name":"x","type":"int"}] trailing)",
        R"({"unknown_key":123})",
        R"([{"name":"","type":"string"}])",
        R"([{"name":"a\nb","type":"string"}])",
        R"([{"name":"dup","type":"int"},{"name":"dup","type":"int"}])",
        R"([{"name":"x","type":"matrix4x4"}])",
        R"([{"name":"x","type":"enum"}])",
        R"([{"name":"x","type":"enum","enum":[]}])",
        R"([{"name":"x","type":"int","min":10,"max":5}])",
        R"([{"name":"x","type":"int","min":"ten"}])",
        R"([{"name":"x","type":"string","required":"yes"}])",
        R"([{"name":"x","type":"string","default":{"nested":1}}])",
    };
    for (const char* bad : bad_schemas) {
        const SchemaParseResult res = ParseFieldSpecsFromJson(bad);
        CHECK(!res.ok && !res.error.empty(), "refuses malformed schema: %s", bad);
    }

    // 4. SchemaFormModel defaults, validation errors across all 6 kinds, and typed ToArgsJson().
    SchemaFormModel form(parsed.fields);
    CHECK(form.Value("tag") == "thumb" && form.Value("width") == "1280" &&
              form.Value("quality") == "0.85" && form.Value("overwrite") == "false" &&
              form.Value("format") == "webp" && form.Value("output").empty(),
          "initial values populated from schema defaults");
    CHECK(!form.SetValue("nonexistent", "x"), "SetValue rejects unknown field");

    // Initially missing required `output`.
    std::vector<FieldError> errs = form.Validate();
    CHECK(errs.size() == 1 && errs[0].field == "output",
          "missing required Path field produces inline validation error");
    std::string json_err;
    CHECK(form.ToArgsJson(&json_err).empty() && !json_err.empty(),
          "ToArgsJson refuses invalid form with error message");

    // Non-numeric Int & out-of-range Int.
    form.SetValue("width", "12.5");
    CHECK(!form.ErrorFor("width").empty(), "decimal rejected for Int field");
    form.SetValue("width", "12px");
    CHECK(!form.ErrorFor("width").empty(), "trailing chars rejected for Int field");
    form.SetValue("width", "8");
    CHECK(!form.ErrorFor("width").empty(), "Int below min rejected");
    form.SetValue("width", "9000");
    CHECK(!form.ErrorFor("width").empty(), "Int above max rejected");
    form.SetValue("width", "1920");
    CHECK(form.ErrorFor("width").empty(), "valid in-range Int accepted");

    // Non-numeric / non-finite / out-of-range Float.
    form.SetValue("quality", "NaN");
    CHECK(!form.ErrorFor("quality").empty(), "NaN rejected for Float field");
    form.SetValue("quality", "inf");
    CHECK(!form.ErrorFor("quality").empty(), "inf rejected for Float field");
    form.SetValue("quality", "1.5");
    CHECK(!form.ErrorFor("quality").empty(), "Float above max rejected");
    form.SetValue("quality", "0.05");
    CHECK(!form.ErrorFor("quality").empty(), "Float below min rejected");
    form.SetValue("quality", "0.75");
    CHECK(form.ErrorFor("quality").empty(), "valid Float accepted");

    // Bool validation.
    form.SetValue("overwrite", "maybe");
    CHECK(!form.ErrorFor("overwrite").empty(), "non-boolean string rejected for Bool field");
    form.SetValue("overwrite", "true");
    CHECK(form.ErrorFor("overwrite").empty(), "true accepted for Bool field");

    // Enum validation.
    form.SetValue("format", "bmp");
    CHECK(!form.ErrorFor("format").empty(), "invalid enum value rejected");
    form.SetValue("format", "png");
    CHECK(form.ErrorFor("format").empty(), "allowed enum choice accepted");

    // Path validation (NUL, newline, CR, blank).
    std::string nul_path = "/tmp/out";
    nul_path.push_back('\0');
    nul_path += "evil.png";
    form.SetValue("output", nul_path);
    CHECK(!form.ErrorFor("output").empty(), "Path containing NUL rejected");
    form.SetValue("output", "/tmp/bad\npath.png");
    CHECK(!form.ErrorFor("output").empty(), "Path containing newline rejected");
    form.SetValue("output", "/tmp/bad\rpath.png");
    CHECK(!form.ErrorFor("output").empty(), "Path containing carriage return rejected");
    form.SetValue("output", "   ");
    CHECK(!form.ErrorFor("output").empty(), "blank Path rejected");
    form.SetValue("output", "/home/arti/out/photo \"1\".png");
    CHECK(form.ErrorFor("output").empty(), "valid Path accepted");

    // Now valid -> deterministic typed ToArgsJson().
    CHECK(form.IsValid(), "form is valid once all fields pass");
    const std::string args_json = form.ToArgsJson(&json_err);
    const std::string want_json =
        R"({"tag":"thumb","width":1920,"quality":0.75,"overwrite":true,"format":"png","output":"/home/arti/out/photo \"1\".png"})";
    CHECK(args_json == want_json, "ToArgsJson matches exact typed JSON\n  got:  %s\n  want: %s",
          args_json.c_str(), want_json.c_str());

    // Optional empty field omitted from ToArgsJson().
    form.SetValue("tag", "");
    form.SetValue("quality", "");
    CHECK(form.IsValid(), "clearing optional fields keeps form valid");
    const std::string sparse_json = form.ToArgsJson();
    const std::string want_sparse =
        R"({"width":1920,"overwrite":true,"format":"png","output":"/home/arti/out/photo \"1\".png"})";
    CHECK(sparse_json == want_sparse, "optional empty fields omitted cleanly\n  got:  %s\n  want: %s",
          sparse_json.c_str(), want_sparse.c_str());

    // ResetDefaults restores schema defaults.
    form.ResetDefaults();
    CHECK(form.Value("tag") == "thumb" && form.Value("width") == "1280" &&
              form.Value("overwrite") == "false" && form.Value("format") == "webp" &&
              form.Value("output").empty(),
          "ResetDefaults restores all field defaults");

    // 5. BuildSchemaForm widget layout, draw, semantic role, and submit smoke test.
    Env env;
    float sys_sz = 0.0f;
    if (!au_font_system("plain", &env.font, &sys_sz)) env.font = au_font{};
    if (!au_font_system("bold", &env.bold, &sys_sz)) env.bold = env.font;
    env.italic = env.font;
    env.bold_italic = env.bold;
    env.size = Env::kBaseSize;

    std::string submitted_json;
    int change_count = 0;
    SchemaFormOptions opts;
    opts.title = "Resize Image";
    opts.submit_label = "Run Verb";
    opts.on_submit = [&](const std::string& j) { submitted_json = j; };
    opts.on_change = [&] { ++change_count; };

    Desc widget = BuildSchemaForm(form, opts).name("resize-form");
    CHECK(widget != nullptr, "BuildSchemaForm returns a valid Desc");
    CHECK(std::string(widget->Role()) == "form", "SchemaForm root answers semantic 'form' role");
    CHECK(DuplicateNames(widget).empty(), "BuildSchemaForm has no duplicate node names");

    // Every schema field has a uniquely named control in the tree.
    for (const FieldSpec& spec : form.Fields()) {
        Node* ctrl = find_named(widget.get(), "field:" + spec.name);
        CHECK(ctrl != nullptr, "control exists for field '%s'", spec.name.c_str());
    }

    const Size sz = widget->Measure(env, Constraints{480.0f, -1.0f});
    CHECK(sz.w > 0.0f && sz.h > 0.0f, "BuildSchemaForm measures positive size (%.1fx%.1f)",
          sz.w, sz.h);

    for (double scale : {1.0, 1.45}) {
        const int sh = std::max(64, static_cast<int>(std::ceil(sz.h)) + 16);
        au_surface* sf = au_surface_new(480, sh, scale);
        CHECK(sf != nullptr, "allocated form offscreen surface at scale %.2f", scale);
        if (sf) {
            au_clear(sf, env.surface);
            widget->Place(Rect{0.0f, 0.0f, 480.0f, static_cast<float>(sh)});
            widget->Draw(sf, env);
            au_surface_free(sf);
        }
    }

    // Clicking Submit while `output` is missing does NOT invoke on_submit.
    Node* submit_btn = find_named(widget.get(), "schema-form-submit");
    CHECK(submit_btn != nullptr, "submit button exists");
    if (submit_btn) {
        submit_btn->OnPress();
        submit_btn->OnRelease(true);
    }
    CHECK(submitted_json.empty(), "submit refuses invalid form");

    // Fill required field and submit -> receives typed JSON.
    form.SetValue("output", "/tmp/resized.webp");
    if (submit_btn) {
        submit_btn->OnPress();
        submit_btn->OnRelease(true);
    }
    CHECK(submitted_json ==
              R"({"tag":"thumb","width":1280,"quality":0.85,"overwrite":false,"format":"webp","output":"/tmp/resized.webp"})",
          "submit emits typed JSON after valid input (got '%s')", submitted_json.c_str());

    // Interactive toggle on Bool Switch updates model and fires on_change.
    Node* toggle_ctrl = find_named(widget.get(), "field:overwrite");
    if (toggle_ctrl) {
        toggle_ctrl->OnPress();
        toggle_ctrl->OnRelease(true);
    }
    CHECK(form.Value("overwrite") == "true" && change_count >= 1,
          "interactive Bool Switch updates SchemaFormModel and fires on_change");

    std::printf("test_schema_form: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
