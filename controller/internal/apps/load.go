// Package apps loads and indexes app manifests.
package apps

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"

	"github.com/antiartificial/aurora/contracts/manifest"
)

// App is one loaded, validated manifest and the directory it came from.
type App struct {
	Dir      string
	Manifest *manifest.Manifest
}

// ID is the app's reverse-DNS id.
func (a *App) ID() string { return a.Manifest.App.ID }

// Verb finds a verb by exact versioned name.
func (a *App) Verb(name string) (manifest.Verb, bool) {
	for _, v := range a.Manifest.Verbs {
		if v.Name == name {
			return v, true
		}
	}
	return manifest.Verb{}, false
}

// Skipped is a manifest that was found but not loaded.
type Skipped struct {
	Path   string
	Reason string
}

// Registry is the set of loaded apps, ordered by id.
type Registry struct {
	mu   sync.RWMutex
	apps []*App
	byID map[string]*App
}

// RefreshReport describes a session-authorized catalog refresh. Existing apps are updated only
// when they have no live windows and the manifest diff needs no consent or exact trusted consent.
// New permission-bearing apps are deferred until their exact manifest has trusted install consent.
type RefreshReport struct {
	Added          []string
	Updated        []string
	Removed        []string
	Kept           int
	RemovedPending []string
	Deferred       []RefreshChange
}

type RefreshChange struct {
	App              string   `json:"app"`
	DisplayName      string   `json:"display_name,omitempty"`
	Install          bool     `json:"install,omitempty"`
	NeedsConsent     bool     `json:"needs_consent"`
	BlockedByRunning bool     `json:"blocked_by_running"`
	Reason           string   `json:"reason"`
	Changes          []string `json:"changes,omitempty"`
	OldDigest        string   `json:"-"`
	NewDigest        string   `json:"-"`
}

// AcceptedUpdate binds explicit consent to both the loaded and candidate manifest bytes.
// A refresh cannot use a decision for a different pair of versions.
type AcceptedUpdate struct {
	OldDigest string
	NewDigest string
}

// Load reads every <dir>/<app>/manifest.toml under each dir. Invalid
// manifests and duplicate ids are skipped and returned with a reason.
func Load(dirs ...string) (*Registry, []Skipped) {
	r := &Registry{byID: map[string]*App{}}
	var skipped []Skipped
	for _, dir := range dirs {
		entries, err := os.ReadDir(dir)
		if err != nil {
			skipped = append(skipped, Skipped{dir, err.Error()})
			continue
		}
		for _, e := range entries {
			if !e.IsDir() {
				continue
			}
			appDir, err := filepath.Abs(filepath.Join(dir, e.Name()))
			if err != nil {
				continue
			}
			path := filepath.Join(appDir, "manifest.toml")
			src, err := os.ReadFile(path)
			if os.IsNotExist(err) {
				continue
			}
			if err != nil {
				skipped = append(skipped, Skipped{path, err.Error()})
				continue
			}
			m, err := manifest.Load(src)
			if err != nil {
				skipped = append(skipped, Skipped{path, err.Error()})
				continue
			}
			if prev, dup := r.byID[m.App.ID]; dup {
				skipped = append(skipped, Skipped{path, fmt.Sprintf("duplicate app id %s (already loaded from %s)", m.App.ID, prev.Dir)})
				continue
			}
			a := &App{Dir: appDir, Manifest: m}
			r.byID[a.ID()] = a
			r.apps = append(r.apps, a)
		}
	}
	sort.Slice(r.apps, func(i, j int) bool { return r.apps[i].ID() < r.apps[j].ID() })
	return r, skipped
}

// Apps returns all apps ordered by id.
func (r *Registry) Apps() []*App {
	r.mu.RLock()
	defer r.mu.RUnlock()
	return append([]*App(nil), r.apps...)
}

// App looks an app up by id.
func (r *Registry) App(id string) (*App, bool) {
	r.mu.RLock()
	defer r.mu.RUnlock()
	a, ok := r.byID[id]
	return a, ok
}

// Refresh retains the add-only behavior for callers without a launch-lifetime view.
func (r *Registry) Refresh(candidate *Registry, loadFailures []Skipped) (RefreshReport, error) {
	return r.refresh(candidate, loadFailures, nil, false, nil)
}

// RefreshSession applies safe changes in the session catalog. Existing apps are updated only if
// their manifest diff needs no new consent and no window is running; removed apps are pruned only
// when no window is running. The caller must serialize this with launches and invocations.
func (r *Registry) RefreshSession(candidate *Registry, loadFailures []Skipped, running map[string]bool) (RefreshReport, error) {
	return r.refresh(candidate, loadFailures, running, true, nil)
}

// RefreshSessionAccepted applies only updates whose consent is bound to the exact old and new
// manifest digests. The caller must serialize this with launches and invocations.
func (r *Registry) RefreshSessionAccepted(candidate *Registry, loadFailures []Skipped, running map[string]bool, accepted map[string]AcceptedUpdate) (RefreshReport, error) {
	return r.refresh(candidate, loadFailures, running, true, accepted)
}

func digestBytes(b []byte) string {
	sum := sha256.Sum256(b)
	return hex.EncodeToString(sum[:])
}

func (r *Registry) refresh(candidate *Registry, loadFailures []Skipped, running map[string]bool, live bool, acceptedUpdates map[string]AcceptedUpdate) (RefreshReport, error) {
	var details []string
	for _, failure := range loadFailures {
		if strings.HasPrefix(failure.Reason, "duplicate app id ") {
			continue
		}
		details = append(details, failure.Path+": "+failure.Reason)
	}
	if len(details) != 0 {
		return RefreshReport{}, fmt.Errorf("catalog refresh refused: %s", strings.Join(details, "; "))
	}
	if candidate == nil {
		return RefreshReport{}, fmt.Errorf("catalog refresh has no candidate registry")
	}

	newApps := candidate.Apps()
	r.mu.Lock()
	defer r.mu.Unlock()
	additions := make([]*App, 0)
	replacements := make(map[string]*App)
	removals := make(map[string]bool)
	seen := make(map[string]bool, len(newApps))
	report := RefreshReport{}
	for _, next := range newApps {
		seen[next.ID()] = true
		old, exists := r.byID[next.ID()]
		if exists {
			oldBytes, oldErr := manifest.Encode(old.Manifest)
			newBytes, newErr := manifest.Encode(next.Manifest)
			if oldErr == nil && newErr == nil && bytes.Equal(oldBytes, newBytes) {
				report.Kept++
				continue
			}
			if oldErr != nil || newErr != nil {
				report.Deferred = append(report.Deferred, RefreshChange{
					App: next.ID(), NeedsConsent: true,
					Reason: "manifest could not be compared safely; the loaded version remains active",
				})
				report.Kept++
				continue
			}
			diff := manifest.Diff(old.Manifest, next.Manifest)
			accepted := false
			if live && diff.NeedsConsent() {
				accepted = acceptedUpdates[next.ID()] == (AcceptedUpdate{
					OldDigest: digestBytes(oldBytes),
					NewDigest: digestBytes(newBytes),
				})
			}
			if !live || running[next.ID()] || (diff.NeedsConsent() && !accepted) {
				reason := "manifest changed; existing app remains at the loaded version until restart"
				if live {
					switch {
					case running[next.ID()] && diff.NeedsConsent():
						reason = "a window is running and the manifest change needs fresh consent"
					case running[next.ID()]:
						reason = "a window is running; close it and refresh again to apply this change"
					default:
						reason = "the manifest change needs explicit trusted consent before it can be applied"
					}
				}
				var changes []string
				for _, change := range diff.Changes {
					if change.Consent || running[next.ID()] {
						changes = append(changes, change.Detail)
					}
				}
				report.Deferred = append(report.Deferred, RefreshChange{
					App: next.ID(), NeedsConsent: diff.NeedsConsent(),
					BlockedByRunning: live && running[next.ID()], Reason: reason, Changes: changes,
					OldDigest: digestBytes(oldBytes),
					NewDigest: digestBytes(newBytes),
				})
				report.Kept++
				continue
			}
			replacements[next.ID()] = next
			report.Updated = append(report.Updated, next.ID())
			continue
		}
		if reason := refreshableNewApp(next); reason != "" {
			return RefreshReport{}, fmt.Errorf("catalog refresh refused for %s: %s", next.ID(), reason)
		}
		if newAppNeedsConsent(next) {
			newBytes, err := manifest.Encode(next.Manifest)
			if err != nil {
				return RefreshReport{}, fmt.Errorf("catalog refresh refused for %s: cannot encode manifest: %w", next.ID(), err)
			}
			newDigest := digestBytes(newBytes)
			accepted := live && acceptedUpdates[next.ID()] == (AcceptedUpdate{NewDigest: newDigest})
			if !accepted {
				reason := "new app requires trusted first-install consent"
				if !live {
					reason = "first-install consent requires a session-bound controller"
				}
				report.Deferred = append(report.Deferred, RefreshChange{
					App: next.ID(), DisplayName: next.Manifest.App.Name, Install: true, NeedsConsent: true,
					Reason:  reason,
					Changes: newAppConsentSummary(next), NewDigest: newDigest,
				})
				report.Kept++
				continue
			}
		}
		additions = append(additions, next)
		report.Added = append(report.Added, next.ID())
	}
	for _, old := range r.apps {
		if seen[old.ID()] {
			continue
		}
		if !live || running[old.ID()] {
			report.RemovedPending = append(report.RemovedPending, old.ID())
		} else {
			removals[old.ID()] = true
			report.Removed = append(report.Removed, old.ID())
		}
	}
	if len(additions) != 0 || len(replacements) != 0 || len(removals) != 0 {
		updated := make([]*App, 0, len(r.apps)+len(additions))
		for _, old := range r.apps {
			if removals[old.ID()] {
				continue
			}
			if replacement := replacements[old.ID()]; replacement != nil {
				updated = append(updated, replacement)
			} else {
				updated = append(updated, old)
			}
		}
		r.apps = append(updated, additions...)
		r.byID = make(map[string]*App, len(r.apps))
		for _, app := range r.apps {
			r.byID[app.ID()] = app
		}
	}
	sort.Slice(r.apps, func(i, j int) bool { return r.apps[i].ID() < r.apps[j].ID() })
	return report, nil
}

func refreshableNewApp(a *App) string {
	if !a.Manifest.App.Windowed {
		return "new catalog entries must be windowed apps"
	}
	c := a.Manifest.Capabilities
	wayland := false
	for _, device := range c.Devices {
		if device != "wayland" {
			return "new windowed apps may request only the Wayland device"
		}
		wayland = true
	}
	if !wayland {
		return "new windowed apps must declare the Wayland device"
	}
	if _, problem := a.ExecStatus(); problem != "" {
		return problem
	}
	return ""
}

func newAppNeedsConsent(a *App) bool {
	m := a.Manifest
	c := m.Capabilities
	return m.App.A11yService != "" || len(m.Verbs) != 0 || len(c.Paths) != 0 ||
		len(c.Network) != 0 || len(c.UI) != 0 || c.PersistentConfig
}

func newAppConsentSummary(a *App) []string {
	m := a.Manifest
	var changes []string
	add := func(label, value string) {
		if value != "" {
			changes = append(changes, label+": "+value)
		}
	}
	add("Version", m.App.Version)
	add("Executable", m.App.Exec)
	if len(m.App.ExecArgs) != 0 {
		if encoded, err := json.Marshal(m.App.ExecArgs); err == nil {
			add("Launch arguments", string(encoded))
		}
	}
	add("Image SHA-256", m.App.ImageHash)
	add("Application category", m.App.Category)
	if service := m.App.A11yService; service != "" {
		add("Accessibility service", service+" (exposes this app's UI text and structure to session readers)")
	}
	for _, runtime := range m.Runtimes {
		add("Runtime", runtime.Name+" "+runtime.Version)
	}
	for _, p := range m.Capabilities.Paths {
		add("File access", fmt.Sprintf("%s on %s", p.Access, p.Path))
	}
	for _, host := range m.Capabilities.Network {
		add("Network access", host)
	}
	for _, class := range m.Capabilities.UI {
		add("UI access", class)
	}
	for _, device := range m.Capabilities.Devices {
		add("Device access", device)
	}
	if m.Capabilities.PersistentConfig {
		add("Persistent configuration", "enabled; settings are retained and shared by this app's windows")
	}
	for _, mime := range m.Types.Opens {
		add("File type opened", mime)
	}
	for _, mime := range m.Types.Creates {
		add("File type created", mime)
	}
	for _, verb := range m.Verbs {
		var details []string
		details = append(details, string(verb.Effect)+" effect")
		if verb.Summary != "" {
			details = append(details, "summary: "+verb.Summary)
		}
		if verb.Group != "" {
			details = append(details, "group: "+verb.Group)
		}
		if verb.RequireIsolation {
			details = append(details, "requires isolation")
		}
		if verb.Default {
			details = append(details, "default handler")
		}
		if len(verb.Accepts) != 0 {
			details = append(details, "accepts "+strings.Join(verb.Accepts, ", "))
		}
		if len(verb.Capabilities) != 0 {
			details = append(details, "uses "+strings.Join(verb.Capabilities, ", "))
		}
		changes = append(changes, "App action: "+verb.Name+" ("+strings.Join(details, "; ")+")")
		for _, schema := range sortedSchema("input", verb.Input) {
			add("Action input", verb.Name+" "+schema)
		}
		for _, schema := range sortedSchema("output", verb.Output) {
			add("Action output", verb.Name+" "+schema)
		}
	}
	for _, event := range m.Events {
		details := event.Name
		for _, field := range sortedSchema("payload", event.Payload) {
			details += "; " + field
		}
		add("Emitted event", details)
	}
	for _, setting := range m.Settings {
		details := setting.Key + " (" + setting.Type + ")"
		if setting.Default != nil {
			if encoded, err := json.Marshal(setting.Default); err == nil {
				details += ", default " + string(encoded)
			}
		}
		if setting.Description != "" {
			details += ", " + setting.Description
		}
		add("App setting", details)
	}
	for _, replicant := range m.Replicants {
		add("Shared replicant", replicant.Name+" — "+replicant.Title)
	}
	for _, migration := range m.Migrations {
		add("Config migration", migration.From+" → "+migration.To+" — "+migration.Description)
	}
	for _, column := range m.Extensions.Atlas.Columns {
		add("Atlas metadata column", fmt.Sprintf("%s — %s (%s, %.0f px) via %s; declaration grants no file access",
			column.Title, column.ID, column.Type, column.Width, column.Verb))
	}
	return changes
}

func sortedSchema(label string, schema map[string]string) []string {
	keys := make([]string, 0, len(schema))
	for key := range schema {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	fields := make([]string, 0, len(keys))
	for _, key := range keys {
		fields = append(fields, label+" "+key+": "+schema[key])
	}
	return fields
}

// ExecStatus resolves a windowed app's executable and says whether it can be
// launched. A windowed app whose binary was never built (the Haiku targets are
// skipped without HAIKU_SRC) must be reported as such, never listed as
// launchable. For a non-windowed app it returns "", "".
// Launchable reports whether a dock click on this app can do anything, and
// why not when it cannot. The decision belongs here, next to the filesystem,
// rather than in the compositor: the shell should not be stat-ing app
// directories to work out what it may offer.
//
// Three ways to be unlaunchable, all of them real cases in this tree:
// a windowed app whose binary was never built (the Haiku apps need HAIKU_SRC
// and cmake), an app declaring no verbs at all, and a verb-only app with no
// run script -- Haiku Ledger serves its verbs directly on the bus, so the
// controller cannot invoke them even though the manifest lists them.
func (a *App) Launchable() (ok bool, problem string) {
	if a.Manifest.App.Windowed {
		if _, p := a.ExecStatus(); p != "" {
			return false, p
		}
		return true, ""
	}
	if len(a.Manifest.Verbs) == 0 {
		return false, "declares no verbs and is not windowed"
	}
	run := filepath.Join(a.Dir, "run")
	fi, err := os.Stat(run)
	switch {
	case os.IsNotExist(err):
		return false, "no run script: its verbs are served on the bus, not invocable through the controller"
	case err != nil:
		return false, "cannot stat run: " + err.Error()
	case fi.IsDir() || fi.Mode()&0o111 == 0:
		return false, "run is not an executable file"
	}
	return true, ""
}

func (a *App) ExecStatus() (path, problem string) {
	if !a.Manifest.App.Windowed {
		return "", ""
	}
	path = a.Manifest.App.ExecPath(a.Dir)
	fi, err := os.Stat(path)
	switch {
	case os.IsNotExist(err):
		return path, "not built: " + path + " does not exist"
	case err != nil:
		return path, "cannot stat exec: " + err.Error()
	case fi.IsDir() || fi.Mode()&0o111 == 0:
		return path, "exec is not an executable file: " + path
	}
	return path, ""
}
