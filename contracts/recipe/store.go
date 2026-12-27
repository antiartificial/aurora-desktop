package recipe

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

// FileSuffix is the on-disk filename suffix for recipes.
const FileSuffix = ".recipe.toml"

// DefaultDir returns the default user recipe directory:
// $AURORA_RECIPE_DIR, else $XDG_DATA_HOME/aurora/recipes, else ~/.local/share/aurora/recipes.
func DefaultDir() string {
	if d := strings.TrimSpace(os.Getenv("AURORA_RECIPE_DIR")); d != "" {
		return d
	}
	if xdg := strings.TrimSpace(os.Getenv("XDG_DATA_HOME")); xdg != "" {
		return filepath.Join(xdg, "aurora", "recipes")
	}
	if home, err := os.UserHomeDir(); err == nil && home != "" {
		return filepath.Join(home, ".local", "share", "aurora", "recipes")
	}
	return filepath.Join(os.TempDir(), "aurora", "recipes")
}

// Store manages <id>.recipe.toml files inside one directory.
type Store struct {
	Dir string
}

// NewStore opens a directory-backed recipe store.
func NewStore(dir string) *Store {
	if dir == "" {
		dir = DefaultDir()
	}
	return &Store{Dir: dir}
}

// Path returns the safe path for id inside the store directory.
func (s *Store) Path(id string) (string, error) {
	if !ValidID(id) {
		return "", fmt.Errorf("recipe: invalid id %q", id)
	}
	return filepath.Join(s.Dir, id+FileSuffix), nil
}

// Load reads, parses, and validates the recipe identified by id.
func (s *Store) Load(id string) (*Recipe, error) {
	p, err := s.Path(id)
	if err != nil {
		return nil, err
	}
	r, err := ParseFile(p)
	if err != nil {
		return nil, err
	}
	if r.ID != id {
		return nil, fmt.Errorf("recipe: file %s declares id %q, want %q", filepath.Base(p), r.ID, id)
	}
	return r, nil
}

// Save writes r to <Dir>/<r.ID>.recipe.toml. If overwrite is false and the
// file already exists, Save fails with os.ErrExist.
func (s *Store) Save(r *Recipe, overwrite bool) (string, error) {
	b, err := r.MarshalTOML()
	if err != nil {
		return "", err
	}
	p, err := s.Path(r.ID)
	if err != nil {
		return "", err
	}
	if err := os.MkdirAll(s.Dir, 0o755); err != nil {
		return "", fmt.Errorf("recipe: mkdir %s: %w", s.Dir, err)
	}
	if !overwrite {
		if _, err := os.Stat(p); err == nil {
			return "", fmt.Errorf("recipe %q already exists at %s: %w", r.ID, p, os.ErrExist)
		}
	}
	if err := os.WriteFile(p, b, 0o644); err != nil {
		return "", fmt.Errorf("recipe: write %s: %w", p, err)
	}
	return p, nil
}

// Entry is one recipe discovered by List. Broken files keep their ID and Err
// so callers can surface or skip them cleanly.
type Entry struct {
	ID     string
	Path   string
	Recipe *Recipe
	Err    error
}

// List enumerates all *.recipe.toml files in the store directory sorted by ID.
// A missing directory returns an empty slice without error.
func (s *Store) List() ([]Entry, error) {
	des, err := os.ReadDir(s.Dir)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil, nil
		}
		return nil, fmt.Errorf("recipe: list %s: %w", s.Dir, err)
	}
	var entries []Entry
	for _, de := range des {
		if de.IsDir() || !strings.HasSuffix(de.Name(), FileSuffix) {
			continue
		}
		id := strings.TrimSuffix(de.Name(), FileSuffix)
		p := filepath.Join(s.Dir, de.Name())
		r, perr := ParseFile(p)
		if perr == nil && r.ID != id {
			perr = fmt.Errorf("recipe: file %s declares id %q, want %q", de.Name(), r.ID, id)
			r = nil
		}
		entries = append(entries, Entry{ID: id, Path: p, Recipe: r, Err: perr})
	}
	sort.Slice(entries, func(i, j int) bool { return entries[i].ID < entries[j].ID })
	return entries, nil
}
