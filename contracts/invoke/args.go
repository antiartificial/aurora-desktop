package invoke

// Reading Description.Input: the declared arguments of a verb, as the
// registry answers them. This is the tolerant read of a reply format, which
// is contract work; PROMPTING for a value, coercing what a person typed and
// printing a label are presentation and stay with the caller.

import (
	"encoding/json"
	"sort"
	"strings"
)

// ArgSpec is one declared argument of a verb.
type ArgSpec struct {
	Name     string
	Type     string // int, float, bool, string (anything else is treated as string)
	Optional bool   // declared with a trailing "?"
	Default  any
	Doc      string
}

// ParseSchema reads Description.Input. A value is either a type string such
// as "int" or "int?" (the manifest's notation), or an object with type,
// default, description and optional. Required arguments sort first, then by
// name, so prompts are in a stable order.
func ParseSchema(in map[string]json.RawMessage) []ArgSpec {
	var specs []ArgSpec
	for name, raw := range in {
		s := ArgSpec{Name: name, Type: "string"}
		var t string
		if json.Unmarshal(raw, &t) == nil {
			s.Type = t
		} else {
			var o struct {
				Type     string `json:"type"`
				Default  any    `json:"default"`
				Doc      string `json:"description"`
				Optional bool   `json:"optional"`
			}
			if json.Unmarshal(raw, &o) == nil {
				s.Type, s.Default, s.Doc, s.Optional = o.Type, o.Default, o.Doc, o.Optional
			}
		}
		if strings.HasSuffix(s.Type, "?") {
			s.Type, s.Optional = strings.TrimSuffix(s.Type, "?"), true
		}
		if s.Type == "" {
			s.Type = "string"
		}
		specs = append(specs, s)
	}
	sort.Slice(specs, func(i, j int) bool {
		if specs[i].Optional != specs[j].Optional {
			return !specs[i].Optional
		}
		return specs[i].Name < specs[j].Name
	})
	return specs
}
