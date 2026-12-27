package invoke

import (
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"

	"github.com/antiartificial/aurora/controller/internal/prov"
)

// maxPreviewEntries bounds directory walks when computing a grant-derived
// effect preview so huge trees never stall an approval prompt.
const maxPreviewEntries = 10_000

type grantSummary struct {
	files      int
	bytes      int64
	dirs       int
	newOutputs int
	capped     bool
}

// effectPreview computes a concise, bounded human-readable summary of the
// filesystem objects covered by grants, for display on the trusted approval
// prompt (docs/future-directions.md §3.2).
func effectPreview(grants []prov.Grant) string {
	var ro, rw grantSummary
	remaining := maxPreviewEntries
	for _, g := range grants {
		if g.Device != "" || g.UI != "" || g.Host != "" || !filepath.IsAbs(g.Path) {
			continue
		}
		var target *grantSummary
		switch g.Mode {
		case "ro":
			target = &ro
		case "rw":
			target = &rw
		default:
			continue
		}
		st, err := os.Lstat(g.Path)
		if err != nil {
			if g.Mode == "rw" {
				target.newOutputs++
			}
			continue
		}
		if st.Mode().IsRegular() {
			target.files++
			target.bytes += st.Size()
			continue
		}
		if !st.IsDir() {
			continue
		}
		target.dirs++
		if remaining <= 0 {
			target.capped = true
			continue
		}
		_ = filepath.WalkDir(g.Path, func(_ string, d fs.DirEntry, walkErr error) error {
			if walkErr != nil {
				return nil
			}
			if d.IsDir() {
				return nil
			}
			if remaining <= 0 {
				target.capped = true
				return filepath.SkipAll
			}
			remaining--
			if d.Type().IsRegular() {
				target.files++
				if info, err := d.Info(); err == nil {
					target.bytes += info.Size()
				}
			}
			return nil
		})
	}
	var parts []string
	if s := formatGrantSummary("ro", ro); s != "" {
		parts = append(parts, s)
	}
	if s := formatGrantSummary("rw", rw); s != "" {
		parts = append(parts, s)
	}
	return strings.Join(parts, "; ")
}

func formatGrantSummary(mode string, s grantSummary) string {
	if s.files == 0 && s.dirs == 0 && s.newOutputs == 0 {
		return ""
	}
	countWord := func(n int, capped bool) string {
		if capped {
			return fmt.Sprintf("%d+ files", n)
		}
		if n == 1 {
			return "1 file"
		}
		return fmt.Sprintf("%d files", n)
	}
	if s.dirs > 0 {
		if s.files == 0 && !s.capped {
			return fmt.Sprintf("directory grant (empty) under %s grant", mode)
		}
		return fmt.Sprintf("directory grant covering %s (%s) under %s grant", countWord(s.files, s.capped), formatBytes(s.bytes), mode)
	}
	if s.files > 0 && s.newOutputs == 0 {
		return fmt.Sprintf("%s (%s) under %s grant", countWord(s.files, s.capped), formatBytes(s.bytes), mode)
	}
	if s.newOutputs > 0 && s.files == 0 {
		if s.newOutputs == 1 {
			return fmt.Sprintf("1 new output file under %s grant", mode)
		}
		return fmt.Sprintf("%d new output files under %s grant", s.newOutputs, mode)
	}
	return fmt.Sprintf("%s (%s) and %d new output under %s grant", countWord(s.files, s.capped), formatBytes(s.bytes), s.newOutputs, mode)
}

func formatBytes(n int64) string {
	const (
		kib = 1024
		mib = 1024 * kib
		gib = 1024 * mib
	)
	switch {
	case n >= gib:
		return fmt.Sprintf("%.1f GiB", float64(n)/float64(gib))
	case n >= mib:
		return fmt.Sprintf("%.1f MiB", float64(n)/float64(mib))
	case n >= kib:
		return fmt.Sprintf("%.1f KiB", float64(n)/float64(kib))
	default:
		return fmt.Sprintf("%d B", n)
	}
}
