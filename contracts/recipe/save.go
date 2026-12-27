package recipe

import (
	"errors"
	"fmt"
	"math"
	"path/filepath"
	"sort"
	"strings"
)

// ProvenanceStep is one verified invocation extracted from the Chronicle.
type ProvenanceStep struct {
	App    string         `json:"app"`
	Verb   string         `json:"verb"`
	Input  string         `json:"input,omitempty"`
	Inputs []string       `json:"inputs,omitempty"`
	Output string         `json:"output,omitempty"`
	Args   map[string]any `json:"args,omitempty"`
}

// SaveFromProvenance synthesizes a clean, parameterized linear Recipe from a
// verified Chronicle provenance chain. Intermediate output->input paths are
// replaced with $prev, initial inputs become $input/$inputs, personal output
// paths are stripped, and observed verb arguments become typed [[param]] entries.
func SaveFromProvenance(id, name string, records []ProvenanceStep) (*Recipe, error) {
	if !ValidID(id) {
		return nil, fmt.Errorf("recipe: invalid id %q", id)
	}
	if strings.TrimSpace(name) == "" {
		name = id
	}
	if len(records) == 0 {
		return nil, errors.New("recipe: cannot save from an empty provenance chain")
	}

	r := &Recipe{
		Schema: SchemaVersion,
		ID:     id,
		Name:   strings.TrimSpace(name),
	}

	usedParams := map[string]bool{}
	allocParam := func(base string, stepIdx int) string {
		clean := sanitizeParamName(base)
		if !usedParams[clean] {
			usedParams[clean] = true
			return clean
		}
		cand := fmt.Sprintf("%s_step%d", clean, stepIdx+1)
		for usedParams[cand] {
			cand += "_"
		}
		usedParams[cand] = true
		return cand
	}

	var firstInput string
	var prevOutput string

	for i, rec := range records {
		if !appIDRE.MatchString(rec.App) {
			return nil, fmt.Errorf("recipe: provenance step[%d] invalid app %q", i, rec.App)
		}
		if !verbNameRE.MatchString(rec.Verb) {
			return nil, fmt.Errorf("recipe: provenance step[%d] invalid verb %q", i, rec.Verb)
		}

		st := Step{
			ID:   fmt.Sprintf("step-%d", i+1),
			App:  rec.App,
			Verb: rec.Verb,
		}

		inputs := normalizeRecordInputs(rec)
		if i == 0 {
			switch len(inputs) {
			case 0:
			case 1:
				firstInput = inputs[0]
				st.Input = "$input"
			default:
				firstInput = inputs[0]
				st.Inputs = []string{"$inputs"}
			}
		} else {
			switch len(inputs) {
			case 0:
			case 1:
				in := inputs[0]
				switch {
				case prevOutput != "" && in == prevOutput:
					st.Input = "$prev"
				case firstInput != "" && in == firstInput:
					st.Input = "$input"
				default:
					pName := allocParam("input", i)
					r.Params = append(r.Params, Param{
						Name:    pName,
						Type:    ParamPath,
						Default: in,
					})
					st.Input = "$param." + pName
				}
			default:
				st.Inputs = make([]string, 0, len(inputs))
				for idx, in := range inputs {
					switch {
					case prevOutput != "" && in == prevOutput:
						st.Inputs = append(st.Inputs, "$prev")
					case firstInput != "" && in == firstInput:
						st.Inputs = append(st.Inputs, "$input")
					default:
						pName := allocParam(fmt.Sprintf("input_%d", idx+1), i)
						r.Params = append(r.Params, Param{
							Name:    pName,
							Type:    ParamPath,
							Default: in,
						})
						st.Inputs = append(st.Inputs, "$param."+pName)
					}
				}
			}
		}

		if len(rec.Args) > 0 {
			keys := make([]string, 0, len(rec.Args))
			for k := range rec.Args {
				keys = append(keys, k)
			}
			sort.Strings(keys)
			st.Args = make(map[string]any, len(keys))
			for _, k := range keys {
				v := rec.Args[k]
				if v == nil {
					continue
				}
				typ, normVal, ok := inferParam(v)
				if !ok {
					// Complex non-scalar value stays literal on the step.
					st.Args[k] = v
					continue
				}
				pName := allocParam(k, i)
				r.Params = append(r.Params, Param{
					Name:    pName,
					Type:    typ,
					Default: normVal,
				})
				st.Args[k] = "$param." + pName
			}
			if len(st.Args) == 0 {
				st.Args = nil
			}
		}

		r.Steps = append(r.Steps, st)
		prevOutput = rec.Output
	}

	if err := r.Validate(); err != nil {
		return nil, err
	}
	return r, nil
}

func normalizeRecordInputs(rec ProvenanceStep) []string {
	if len(rec.Inputs) > 0 {
		out := make([]string, 0, len(rec.Inputs)+1)
		if rec.Input != "" && rec.Inputs[0] != rec.Input {
			out = append(out, rec.Input)
		}
		for _, in := range rec.Inputs {
			if in != "" {
				out = append(out, in)
			}
		}
		return out
	}
	if rec.Input != "" {
		return []string{rec.Input}
	}
	return nil
}

func inferParam(v any) (ParamType, any, bool) {
	switch x := v.(type) {
	case bool:
		return ParamBool, x, true
	case int:
		return ParamInt, int64(x), true
	case int32:
		return ParamInt, int64(x), true
	case int64:
		return ParamInt, x, true
	case float64:
		if math.IsNaN(x) || math.IsInf(x, 0) {
			return "", nil, false
		}
		if x == math.Trunc(x) && x >= math.MinInt64 && x <= float64(math.MaxInt64) {
			return ParamInt, int64(x), true
		}
		return ParamFloat, x, true
	case string:
		if filepath.IsAbs(x) {
			return ParamPath, x, true
		}
		return ParamString, x, true
	default:
		return "", nil, false
	}
}

func sanitizeParamName(raw string) string {
	var b strings.Builder
	for i, ch := range raw {
		valid := (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_' ||
			(i > 0 && ((ch >= '0' && ch <= '9') || ch == '-'))
		if valid {
			b.WriteRune(ch)
		} else {
			b.WriteByte('_')
		}
	}
	s := b.String()
	if s == "" || !paramNameRE.MatchString(s) {
		return "param"
	}
	if len(s) > 50 {
		s = s[:50]
	}
	return s
}
