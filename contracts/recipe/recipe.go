// Package recipe defines Aurora's linear, data-only recipe contract (ADR 0030):
// TOML parsing and validation, deterministic effect roll-up across steps,
// Chronicle provenance synthesis (SaveFromProvenance), sequential execution
// through registry.invoke@v1, and safe recipe storage.
package recipe

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"os"
	"regexp"
	"slices"
	"strconv"
	"strings"

	"github.com/BurntSushi/toml"
	"github.com/antiartificial/aurora/contracts/invoke"
)

// SchemaVersion is the only supported recipe schema version.
const SchemaVersion = 1

// ParamType identifies the typed control a recipe parameter maps to in
// SchemaForm and JSON Schema.
type ParamType string

const (
	ParamString ParamType = "string"
	ParamInt    ParamType = "int"
	ParamFloat  ParamType = "float"
	ParamBool   ParamType = "bool"
	ParamEnum   ParamType = "enum"
	ParamPath   ParamType = "path"
)

// Recipe is the parsed representation of a <id>.recipe.toml file.
type Recipe struct {
	Schema      int      `toml:"schema" json:"schema"`
	ID          string   `toml:"id" json:"id"`
	Name        string   `toml:"name" json:"name"`
	Description string   `toml:"description,omitempty" json:"description,omitempty"`
	Accepts     []string `toml:"accepts,omitempty" json:"accepts,omitempty"`
	Params      []Param  `toml:"param,omitempty" json:"params,omitempty"`
	Steps       []Step   `toml:"step" json:"steps"`
}

// Param declares one typed, user-adjustable recipe parameter.
type Param struct {
	Name        string    `toml:"name" json:"name"`
	Type        ParamType `toml:"type" json:"type"`
	Label       string    `toml:"label,omitempty" json:"label,omitempty"`
	Description string    `toml:"description,omitempty" json:"description,omitempty"`
	Required    bool      `toml:"required,omitempty" json:"required,omitempty"`
	Default     any       `toml:"default,omitempty" json:"default,omitempty"`
	Min         *float64  `toml:"min,omitempty" json:"min,omitempty"`
	Max         *float64  `toml:"max,omitempty" json:"max,omitempty"`
	Options     []string  `toml:"options,omitempty" json:"options,omitempty"`
}

// Step is one sequential verb invocation in a recipe.
type Step struct {
	ID     string         `toml:"id,omitempty" json:"id,omitempty"`
	App    string         `toml:"app" json:"app"`
	Verb   string         `toml:"verb" json:"verb"`
	Input  string         `toml:"input,omitempty" json:"input,omitempty"`
	Inputs []string       `toml:"inputs,omitempty" json:"inputs,omitempty"`
	Output string         `toml:"output,omitempty" json:"output,omitempty"`
	Args   map[string]any `toml:"args,omitempty" json:"args,omitempty"`
}

// EffectLookup resolves a manifest verb's declared effect class.
type EffectLookup func(app, verb string) (invoke.Effect, error)

var (
	recipeIDRE  = regexp.MustCompile(`^[a-z0-9][a-z0-9._-]{0,63}$`)
	paramNameRE = regexp.MustCompile(`^[a-zA-Z_][a-zA-Z0-9_-]{0,63}$`)
	stepIDRE    = regexp.MustCompile(`^[a-z0-9][a-z0-9_-]{0,63}$`)
	appIDRE     = regexp.MustCompile(`^[a-zA-Z0-9][a-zA-Z0-9._-]{0,127}$`)
	verbNameRE  = regexp.MustCompile(`^[a-z][a-z0-9._-]*@v[0-9]+$`)
)

// ValidID reports whether id is a valid recipe identifier safe for filenames.
func ValidID(id string) bool {
	return recipeIDRE.MatchString(id) && !strings.Contains(id, "..")
}

// Parse decodes and validates a TOML recipe. Unknown keys (including any
// attempt to embed control-flow or scripting fields) are rejected fail-closed.
func Parse(src []byte) (*Recipe, error) {
	var r Recipe
	md, err := toml.Decode(string(src), &r)
	if err != nil {
		return nil, fmt.Errorf("recipe: parse toml: %w", err)
	}
	if un := md.Undecoded(); len(un) > 0 {
		keys := make([]string, len(un))
		for i, k := range un {
			keys[i] = k.String()
		}
		return nil, fmt.Errorf("recipe: unknown key(s): %s", strings.Join(keys, ", "))
	}
	if err := r.Validate(); err != nil {
		return nil, err
	}
	return &r, nil
}

// ParseFile reads and parses a .recipe.toml file from disk.
func ParseFile(path string) (*Recipe, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("recipe: read %s: %w", path, err)
	}
	return Parse(b)
}

// MarshalTOML validates the recipe and encodes it as canonical TOML.
func (r *Recipe) MarshalTOML() ([]byte, error) {
	if r == nil {
		return nil, errors.New("recipe: nil recipe")
	}
	if err := r.Validate(); err != nil {
		return nil, err
	}
	var buf bytes.Buffer
	enc := toml.NewEncoder(&buf)
	enc.Indent = ""
	type rawRecipe Recipe
	if err := enc.Encode((*rawRecipe)(r)); err != nil {
		return nil, fmt.Errorf("recipe: encode toml: %w", err)
	}
	return buf.Bytes(), nil
}

// Validate checks every structural, type, bound, and reference invariant of r.
func (r *Recipe) Validate() error {
	if r == nil {
		return errors.New("recipe: nil recipe")
	}
	if r.Schema != SchemaVersion {
		return fmt.Errorf("recipe: unsupported schema %d (want %d)", r.Schema, SchemaVersion)
	}
	if !ValidID(r.ID) {
		return fmt.Errorf("recipe: invalid id %q (want lowercase slug matching %s without '..')", r.ID, recipeIDRE.String())
	}
	if strings.TrimSpace(r.Name) == "" {
		return errors.New("recipe: name is required")
	}
	for i, a := range r.Accepts {
		if strings.TrimSpace(a) == "" || !strings.Contains(a, "/") {
			return fmt.Errorf("recipe: accepts[%d] %q must be a MIME pattern like image/png", i, a)
		}
	}

	params := make(map[string]Param, len(r.Params))
	for i := range r.Params {
		p := &r.Params[i]
		if !paramNameRE.MatchString(p.Name) {
			return fmt.Errorf("recipe: param[%d] invalid name %q", i, p.Name)
		}
		if _, dup := params[p.Name]; dup {
			return fmt.Errorf("recipe: duplicate param %q", p.Name)
		}
		if err := validateParam(p); err != nil {
			return fmt.Errorf("recipe: param %q: %w", p.Name, err)
		}
		params[p.Name] = *p
	}

	if len(r.Steps) == 0 {
		return errors.New("recipe: at least one [[step]] is required")
	}
	stepIDs := make(map[string]bool, len(r.Steps))
	for i, st := range r.Steps {
		if st.ID != "" {
			if !stepIDRE.MatchString(st.ID) {
				return fmt.Errorf("recipe: step[%d] invalid id %q", i, st.ID)
			}
			if stepIDs[st.ID] {
				return fmt.Errorf("recipe: duplicate step id %q", st.ID)
			}
			stepIDs[st.ID] = true
		}
		if !appIDRE.MatchString(st.App) {
			return fmt.Errorf("recipe: step[%d] invalid app %q", i, st.App)
		}
		if !verbNameRE.MatchString(st.Verb) {
			return fmt.Errorf("recipe: step[%d] invalid verb %q (want name@vN)", i, st.Verb)
		}
		if st.Input != "" {
			if err := validateBinding(i, "input", st.Input, false, true, params); err != nil {
				return err
			}
		}
		for j, in := range st.Inputs {
			if strings.TrimSpace(in) == "" {
				return fmt.Errorf("recipe: step[%d] inputs[%d] is empty", i, j)
			}
			if err := validateBinding(i, fmt.Sprintf("inputs[%d]", j), in, true, true, params); err != nil {
				return err
			}
		}
		if st.Output != "" {
			if err := validateBinding(i, "output", st.Output, false, true, params); err != nil {
				return err
			}
		}
		for k, v := range st.Args {
			if !paramNameRE.MatchString(k) {
				return fmt.Errorf("recipe: step[%d] invalid arg key %q", i, k)
			}
			if s, ok := v.(string); ok {
				if err := validateBinding(i, "args."+k, s, false, false, params); err != nil {
					return err
				}
			}
		}
	}
	return nil
}

func validateParam(p *Param) error {
	switch p.Type {
	case ParamString, ParamInt, ParamFloat, ParamBool, ParamEnum, ParamPath:
	default:
		return fmt.Errorf("unsupported type %q (want string|int|float|bool|enum|path)", p.Type)
	}
	isNumeric := p.Type == ParamInt || p.Type == ParamFloat
	if !isNumeric && (p.Min != nil || p.Max != nil) {
		return fmt.Errorf("min/max are only valid for int or float params")
	}
	if p.Min != nil {
		if math.IsNaN(*p.Min) || math.IsInf(*p.Min, 0) {
			return errors.New("min must be finite")
		}
		if p.Type == ParamInt && *p.Min != math.Trunc(*p.Min) {
			return errors.New("int param min must be a whole number")
		}
	}
	if p.Max != nil {
		if math.IsNaN(*p.Max) || math.IsInf(*p.Max, 0) {
			return errors.New("max must be finite")
		}
		if p.Type == ParamInt && *p.Max != math.Trunc(*p.Max) {
			return errors.New("int param max must be a whole number")
		}
	}
	if p.Min != nil && p.Max != nil && *p.Min > *p.Max {
		return fmt.Errorf("min (%v) must be <= max (%v)", *p.Min, *p.Max)
	}
	if p.Type == ParamEnum {
		if len(p.Options) == 0 {
			return errors.New("enum param requires non-empty options")
		}
		seen := make(map[string]bool, len(p.Options))
		for _, opt := range p.Options {
			if opt == "" {
				return errors.New("enum option must be non-empty")
			}
			if seen[opt] {
				return fmt.Errorf("duplicate enum option %q", opt)
			}
			seen[opt] = true
		}
	} else if len(p.Options) > 0 {
		return fmt.Errorf("options are only valid for enum params")
	}
	if p.Default != nil {
		coerced, err := CoerceParam(*p, p.Default)
		if err != nil {
			return fmt.Errorf("invalid default: %w", err)
		}
		p.Default = coerced
	}
	return nil
}

func validateBinding(stepIdx int, field, val string, allowInputs, pathField bool, params map[string]Param) error {
	if !strings.HasPrefix(val, "$") {
		return nil
	}
	switch val {
	case "$input":
		return nil
	case "$inputs":
		if !allowInputs {
			return fmt.Errorf("recipe: step[%d] %s: $inputs is only allowed in step.inputs", stepIdx, field)
		}
		return nil
	case "$prev":
		if stepIdx == 0 {
			return fmt.Errorf("recipe: step[0] %s: $prev cannot be referenced in the first step", field)
		}
		return nil
	}
	if name, ok := strings.CutPrefix(val, "$param."); ok {
		p, exists := params[name]
		if !exists {
			return fmt.Errorf("recipe: step[%d] %s: references unknown param %q", stepIdx, field, name)
		}
		if pathField && p.Type != ParamPath && p.Type != ParamString {
			return fmt.Errorf("recipe: step[%d] %s: param %q has type %q, want path or string", stepIdx, field, name, p.Type)
		}
		return nil
	}
	return fmt.Errorf("recipe: step[%d] %s: unknown binding %q (allowed: $input, $inputs, $prev, $param.<name>)", stepIdx, field, val)
}

// CoerceParam validates and normalizes a Go value (from TOML or JSON) against p.
func CoerceParam(p Param, raw any) (any, error) {
	if raw == nil {
		return nil, errors.New("value is nil")
	}
	switch p.Type {
	case ParamString:
		s, ok := raw.(string)
		if !ok {
			return nil, fmt.Errorf("want string, got %T", raw)
		}
		return s, nil
	case ParamPath:
		s, ok := raw.(string)
		if !ok {
			return nil, fmt.Errorf("want path string, got %T", raw)
		}
		if strings.TrimSpace(s) == "" {
			return nil, errors.New("path must be non-empty")
		}
		return s, nil
	case ParamBool:
		b, ok := raw.(bool)
		if !ok {
			return nil, fmt.Errorf("want bool, got %T", raw)
		}
		return b, nil
	case ParamEnum:
		s, ok := raw.(string)
		if !ok {
			return nil, fmt.Errorf("want enum string, got %T", raw)
		}
		if !slices.Contains(p.Options, s) {
			return nil, fmt.Errorf("%q is not one of [%s]", s, strings.Join(p.Options, ", "))
		}
		return s, nil
	case ParamInt:
		n, err := toInt64(raw)
		if err != nil {
			return nil, err
		}
		if p.Min != nil && float64(n) < *p.Min {
			return nil, fmt.Errorf("%d is less than min %v", n, *p.Min)
		}
		if p.Max != nil && float64(n) > *p.Max {
			return nil, fmt.Errorf("%d is greater than max %v", n, *p.Max)
		}
		return n, nil
	case ParamFloat:
		f, err := toFloat64(raw)
		if err != nil {
			return nil, err
		}
		if p.Min != nil && f < *p.Min {
			return nil, fmt.Errorf("%v is less than min %v", f, *p.Min)
		}
		if p.Max != nil && f > *p.Max {
			return nil, fmt.Errorf("%v is greater than max %v", f, *p.Max)
		}
		return f, nil
	default:
		return nil, fmt.Errorf("unsupported param type %q", p.Type)
	}
}

// CoerceParamString parses a CLI string value into the Go type declared by p.
func CoerceParamString(p Param, text string) (any, error) {
	switch p.Type {
	case ParamString, ParamPath, ParamEnum:
		return CoerceParam(p, text)
	case ParamInt:
		n, err := strconv.ParseInt(text, 10, 64)
		if err != nil {
			return nil, fmt.Errorf("%q is not an integer", text)
		}
		return CoerceParam(p, n)
	case ParamFloat:
		f, err := strconv.ParseFloat(text, 64)
		if err != nil {
			return nil, fmt.Errorf("%q is not a number", text)
		}
		return CoerceParam(p, f)
	case ParamBool:
		b, err := strconv.ParseBool(text)
		if err != nil {
			return nil, fmt.Errorf("%q is not true/false", text)
		}
		return CoerceParam(p, b)
	default:
		return nil, fmt.Errorf("unsupported param type %q", p.Type)
	}
}

func toInt64(v any) (int64, error) {
	switch x := v.(type) {
	case int:
		return int64(x), nil
	case int64:
		return x, nil
	case int32:
		return int64(x), nil
	case uint:
		return int64(x), nil
	case uint64:
		if x > math.MaxInt64 {
			return 0, fmt.Errorf("%d overflows int64", x)
		}
		return int64(x), nil
	case float64:
		if math.IsNaN(x) || math.IsInf(x, 0) || x != math.Trunc(x) {
			return 0, fmt.Errorf("%v is not an integer", x)
		}
		if x < math.MinInt64 || x > float64(math.MaxInt64) {
			return 0, fmt.Errorf("%v overflows int64", x)
		}
		return int64(x), nil
	case json.Number:
		return strconv.ParseInt(x.String(), 10, 64)
	default:
		return 0, fmt.Errorf("want int, got %T", v)
	}
}

func toFloat64(v any) (float64, error) {
	switch x := v.(type) {
	case float64:
		if math.IsNaN(x) || math.IsInf(x, 0) {
			return 0, fmt.Errorf("%v must be finite", x)
		}
		return x, nil
	case float32:
		f := float64(x)
		if math.IsNaN(f) || math.IsInf(f, 0) {
			return 0, fmt.Errorf("%v must be finite", x)
		}
		return f, nil
	case int:
		return float64(x), nil
	case int64:
		return float64(x), nil
	case int32:
		return float64(x), nil
	case json.Number:
		f, err := x.Float64()
		if err != nil || math.IsNaN(f) || math.IsInf(f, 0) {
			return 0, fmt.Errorf("%q is not a finite number", x.String())
		}
		return f, nil
	default:
		return 0, fmt.Errorf("want float, got %T", v)
	}
}

// EffectRank orders verb effect classes: read (1) < write (2) < destructive (3) < external (4).
func EffectRank(e invoke.Effect) (int, bool) {
	switch e {
	case invoke.EffectRead:
		return 1, true
	case invoke.EffectWrite:
		return 2, true
	case invoke.EffectDestructive:
		return 3, true
	case invoke.EffectExternal:
		return 4, true
	default:
		return 0, false
	}
}

// MaxEffect returns the stricter of two valid effect classes.
func MaxEffect(a, b invoke.Effect) (invoke.Effect, error) {
	ra, oka := EffectRank(a)
	if !oka {
		return "", fmt.Errorf("recipe: unknown effect class %q", a)
	}
	rb, okb := EffectRank(b)
	if !okb {
		return "", fmt.Errorf("recipe: unknown effect class %q", b)
	}
	if rb > ra {
		return b, nil
	}
	return a, nil
}

// RollupEffect computes the deterministic maximum effect class across all steps
// (read < write < destructive < external). Fails closed on nil lookup, missing
// verbs, or unrecognised effect classes.
func (r *Recipe) RollupEffect(lookup EffectLookup) (invoke.Effect, error) {
	if r == nil {
		return "", errors.New("recipe: nil recipe")
	}
	if lookup == nil {
		return "", errors.New("recipe: effect lookup is required")
	}
	if len(r.Steps) == 0 {
		return "", errors.New("recipe: no steps to evaluate")
	}
	var maxEff invoke.Effect
	for i, st := range r.Steps {
		eff, err := lookup(st.App, st.Verb)
		if err != nil {
			return "", fmt.Errorf("recipe: step[%d] %s/%s: %w", i, st.App, st.Verb, err)
		}
		if _, ok := EffectRank(eff); !ok {
			return "", fmt.Errorf("recipe: step[%d] %s/%s returned unknown effect class %q", i, st.App, st.Verb, eff)
		}
		if maxEff == "" {
			maxEff = eff
			continue
		}
		maxEff, err = MaxEffect(maxEff, eff)
		if err != nil {
			return "", err
		}
	}
	return maxEff, nil
}
