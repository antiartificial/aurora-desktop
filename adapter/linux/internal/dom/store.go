// Package dom implements the Linux backend of the kernel adapter's domain
// operations (contract 3): create/destroy, run, grant, snapshot, limits.
package dom

import (
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"time"
)

// Grant is one capability recorded for a domain. Kind is "path", "net" or
// "device" (Device is then "gpu" or "wayland", see devices.go).
type Grant struct {
	Kind   string `json:"kind"`
	Device string `json:"device,omitempty"`
	Path   string `json:"path,omitempty"`
	Host   string `json:"host,omitempty"`
	Mode   string `json:"mode,omitempty"` // "ro" or "rw" for path grants
}

// Limits are cgroup v2 resource budgets. Zero means unlimited.
type Limits struct {
	MemoryBytes int64 `json:"memory_bytes,omitempty"`
	Pids        int   `json:"pids,omitempty"`
	CPUPercent  int   `json:"cpu_percent,omitempty"`
}

// Meta is the persisted record of a domain (domain.json).
type Meta struct {
	ID            string    `json:"id"`
	Name          string    `json:"name"`
	Created       time.Time `json:"created"`
	Subvolumes    bool      `json:"subvolumes"` // data/config/cache are btrfs subvolumes
	Grants        []Grant   `json:"grants"`
	Limits        Limits    `json:"limits"`
	NS            *NSRecord `json:"ns,omitempty"`  // namespaces of the long-lived run used for mounts (see nsrun.go)
	UID           uint32    `json:"uid,omitempty"` // host-visible uid of the domain's processes (a subuid, see uid.go)
	GID           uint32    `json:"gid,omitempty"`
	AppID         string    `json:"app_id,omitempty"`         // manifest-bound identity, independent of config persistence
	AppConfig     string    `json:"app_config,omitempty"`     // shared XDG_CONFIG_HOME for this app id
	NetRestricted bool      `json:"net_restricted,omitempty"` // explicit host list is active, even when empty
}

// NetProfile is an operator-owned optional app policy. It lives outside the
// app's writable config mount and is shared by all windows of the same app.
type NetProfile struct {
	AppID   string   `json:"app_id"`
	Blocked []string `json:"blocked,omitempty"`
}

// Subdirs are the three trees every domain owns.
var Subdirs = []string{"config", "data", "cache"}

var nameRe = regexp.MustCompile(`^[a-z0-9][a-z0-9_-]{0,31}$`)

// ValidName reports whether s is usable as a domain name or snapshot tag.
func ValidName(s string) bool { return nameRe.MatchString(s) }

// Store is a directory holding all domains. CABundles supplies the host trust
// store to sandbox setup; nil selects this Linux adapter's standard-layout
// discovery. Keeping discovery injectable makes distro integration explicit.
type Store struct {
	Root      string
	CABundles CABundleProvider
}

func (s Store) caBundlePath() string {
	if s.CABundles != nil {
		return s.CABundles.BundlePath()
	}
	return HostCABundle()
}

func (s Store) caBundleDirectories() []string {
	provider := s.CABundles
	if provider == nil {
		provider = hostCABundleProvider{}
	}
	dirs, ok := provider.(CADirectoryProvider)
	if !ok {
		return nil
	}
	return dirs.BundleDirectories()
}

var appIDPattern = regexp.MustCompile(`^[a-z][a-z0-9-]*(\.[a-z][a-z0-9-]*)+$`)

// UseAppConfig opts one window domain into the app's persistent config tree. The tree is mounted
// only at /domain/config; the app's data, cache, runtime socket and process identity remain private.
func (s Store) UseAppConfig(name, appID string) error {
	if !appIDPattern.MatchString(appID) {
		return fmt.Errorf("invalid app id %q", appID)
	}
	if err := s.BindAppIdentity(name, appID); err != nil {
		return err
	}
	m, err := s.Load(name)
	if err != nil {
		return err
	}
	root := filepath.Join(s.Root, "app-config")
	if err := os.MkdirAll(root, 0o700); err != nil {
		return err
	}
	config := filepath.Join(root, appID)
	if err := os.MkdirAll(config, 0o777); err != nil {
		return err
	}
	if err := os.Chmod(config, 0o777); err != nil {
		return err
	}
	if m.AppConfig != "" && m.AppConfig != appID {
		return fmt.Errorf("domain %q is already bound to app config %q", name, m.AppConfig)
	}
	m.AppConfig = appID
	return s.Save(m)
}

// BindAppIdentity records the validated manifest identity without mounting any
// persistent app data. It is used for policies that must follow the app while
// preserving private home/data/cache/config defaults.
func (s Store) BindAppIdentity(name, appID string) error {
	if !appIDPattern.MatchString(appID) {
		return fmt.Errorf("invalid app id %q", appID)
	}
	m, err := s.Load(name)
	if err != nil {
		return err
	}
	if m.AppID != "" && m.AppID != appID {
		return fmt.Errorf("domain %q is already bound to app identity %q", name, m.AppID)
	}
	m.AppID = appID
	return s.Save(m)
}

// DefaultRoot returns $AURORA_DOMAINS_DIR or ${XDG_DATA_HOME:-~/.local/share}/aurora/domains.
func DefaultRoot() string {
	if d := os.Getenv("AURORA_DOMAINS_DIR"); d != "" {
		return d
	}
	if x := os.Getenv("XDG_DATA_HOME"); x != "" {
		return filepath.Join(x, "aurora", "domains")
	}
	h, _ := os.UserHomeDir()
	return filepath.Join(h, ".local", "share", "aurora", "domains")
}

func (s Store) Dir(name string) string      { return filepath.Join(s.Root, name) }
func (s Store) SnapRoot(name string) string { return filepath.Join(s.Dir(name), "snapshots") }
func (s Store) metaPath(name string) string { return filepath.Join(s.Dir(name), "domain.json") }

// Load reads a domain's metadata.
func (s Store) Load(name string) (*Meta, error) {
	if !ValidName(name) {
		return nil, fmt.Errorf("invalid domain name %q (use a-z 0-9 _ -, max 32)", name)
	}
	b, err := os.ReadFile(s.metaPath(name))
	if os.IsNotExist(err) {
		return nil, fmt.Errorf("no such domain %q", name)
	}
	if err != nil {
		return nil, err
	}
	m := &Meta{}
	if err := json.Unmarshal(b, m); err != nil {
		return nil, fmt.Errorf("corrupt %s: %w", s.metaPath(name), err)
	}
	return m, nil
}

// Save atomically writes a domain's metadata.
func (s Store) Save(m *Meta) error {
	b, err := json.MarshalIndent(m, "", "  ")
	if err != nil {
		return err
	}
	tmp := s.metaPath(m.Name) + ".tmp"
	if err := os.WriteFile(tmp, append(b, '\n'), 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, s.metaPath(m.Name))
}

func (s Store) netProfilePath(appID string) (string, error) {
	if !appIDPattern.MatchString(appID) {
		return "", fmt.Errorf("invalid app id %q", appID)
	}
	return filepath.Join(s.Root, "network-profiles", appID+".json"), nil
}

// LoadNetProfile returns nil when the operator has not created a profile.
func (s Store) LoadNetProfile(appID string) (*NetProfile, error) {
	path, err := s.netProfilePath(appID)
	if err != nil {
		return nil, err
	}
	b, err := os.ReadFile(path)
	if os.IsNotExist(err) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	p := &NetProfile{}
	if err := json.Unmarshal(b, p); err != nil {
		return nil, fmt.Errorf("corrupt network profile %s: %w", path, err)
	}
	if p.AppID != appID {
		return nil, fmt.Errorf("network profile app id mismatch in %s", path)
	}
	return p, nil
}

// SaveNetProfile atomically persists an operator-owned app profile.
func (s Store) SaveNetProfile(p *NetProfile) error {
	path, err := s.netProfilePath(p.AppID)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		return err
	}
	if err := os.Chmod(filepath.Dir(path), 0o700); err != nil {
		return err
	}
	b, err := json.MarshalIndent(p, "", "  ")
	if err != nil {
		return err
	}
	tmp := fmt.Sprintf("%s.%d.tmp", path, os.Getpid())
	if err := os.WriteFile(tmp, append(b, '\n'), 0o600); err != nil {
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		os.Remove(tmp)
		return err
	}
	return nil
}

// List returns all domains sorted by name. Kept (destroyed --keep-data) dirs are skipped.
func (s Store) List() ([]*Meta, error) {
	ents, err := os.ReadDir(s.Root)
	if os.IsNotExist(err) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var out []*Meta
	for _, e := range ents {
		if !e.IsDir() || !ValidName(e.Name()) {
			continue
		}
		if m, err := s.Load(e.Name()); err == nil {
			out = append(out, m)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out, nil
}

func newID() string {
	b := make([]byte, 8)
	if _, err := rand.Read(b); err != nil {
		panic(err)
	}
	return hex.EncodeToString(b)
}

// ExecID is the attested identity string a server should associate with the domain.
func ExecID(m *Meta) string { return "domain:" + m.Name + ":" + m.ID }
