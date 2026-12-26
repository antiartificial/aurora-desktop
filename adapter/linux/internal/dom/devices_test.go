package dom

import (
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func joined(a []string) string { return strings.Join(a, " ") }

type testCABundle string

func (p testCABundle) BundlePath() string { return string(p) }

type testCAStore struct {
	bundle string
	dirs   []string
}

func (p testCAStore) BundlePath() string          { return p.bundle }
func (p testCAStore) BundleDirectories() []string { return p.dirs }

func TestNoDeviceGrantNoDeviceArgs(t *testing.T) {
	s := Store{Root: t.TempDir()}
	m := &Meta{Name: "d1", Grants: []Grant{}}
	got := joined(s.BwrapArgs(m, false))
	for _, bad := range []string{"/dev/dri", "dev-bind", DisplayPath, "WAYLAND_DISPLAY"} {
		if strings.Contains(got, bad) {
			t.Fatalf("ungranted domain's argv contains %q: %s", bad, got)
		}
	}
}

func TestCABundleEnvironmentSupportsOpenSSLBackedCurl(t *testing.T) {
	t.Setenv("XDG_RUNTIME_DIR", t.TempDir())
	s := Store{Root: t.TempDir(), CABundles: testCABundle("/host/public-ca.pem")}
	m := &Meta{Name: "ca-test", Grants: []Grant{}}
	if err := os.MkdirAll(SockDir(m.Name), 0o700); err != nil {
		t.Fatal(err)
	}
	a := s.BwrapArgs(m, false)
	values := make(map[string]string)
	for i := 0; i+2 < len(a); i++ {
		if a[i] == "--setenv" {
			values[a[i+1]] = a[i+2]
		}
	}
	if got := values["SSL_CERT_FILE"]; got != "/etc/ssl/cert.pem" {
		t.Fatalf("SSL_CERT_FILE = %q, want the mounted bundle", got)
	}
	if _, exists := values["CURL_CA_BUNDLE"]; exists {
		t.Fatal("CURL_CA_BUNDLE overrides SSL_CERT_FILE and makes OpenSSL-backed curl reject the bundle")
	}
	for _, key := range []string{"REQUESTS_CA_BUNDLE", "GIT_SSL_CAINFO", "NODE_EXTRA_CA_CERTS"} {
		if got := values[key]; got != "/etc/ssl/cert.pem" {
			t.Errorf("%s = %q, want the mounted bundle", key, got)
		}
	}
	if got := joined(a); !strings.Contains(got, "--ro-bind /host/public-ca.pem /etc/ssl/cert.pem") {
		t.Fatalf("CA bundle must override the stable guest trust path read-only: %s", got)
	}
	if got := joined(a); !strings.Contains(got, "--chmod 0755 /etc") ||
		!strings.Contains(got, "--chmod 0755 /etc/ssl") {
		t.Fatalf("minimal etc parents must be searchable by the sandbox uid: %s", got)
	}
}

func TestCADirectoriesUseSearchableReadOnlyGuestMounts(t *testing.T) {
	t.Setenv("XDG_RUNTIME_DIR", t.TempDir())
	s := Store{Root: t.TempDir(), CABundles: testCAStore{bundle: "/host/public-ca.pem", dirs: []string{"/host/ca-dir"}}}
	m := &Meta{Name: "ca-dir-test", Grants: []Grant{}}
	if err := os.MkdirAll(SockDir(m.Name), 0o700); err != nil {
		t.Fatal(err)
	}
	a := s.BwrapArgs(m, false)
	got := joined(a)
	if !strings.Contains(got, "--dir /etc/ssl/aurora-certs --dir /etc/ssl/aurora-certs/dirs --dir /etc/ssl/aurora-certs/dirs/0") {
		t.Fatalf("CA directory target parents missing: %s", got)
	}
	if !strings.Contains(got, "--ro-bind /host/ca-dir /etc/ssl/aurora-certs/dirs/0") {
		t.Fatalf("CA directory must be mounted read-only at its guest path: %s", got)
	}
	values := make(map[string]string)
	for i := 0; i+2 < len(a); i++ {
		if a[i] == "--setenv" {
			values[a[i+1]] = a[i+2]
		}
	}
	if got := values["SSL_CERT_DIR"]; got != "/etc/ssl/aurora-certs/dirs/0" {
		t.Fatalf("SSL_CERT_DIR = %q, want the mounted CA directory", got)
	}
}

func TestAppConfigMountIsBoundAndFlagSetAfterClearenv(t *testing.T) {
	s := Store{Root: "/domains"}
	m := &Meta{Name: "win-atlas", ID: "0011223344556677", AppConfig: "org.example.atlas"}
	a := s.BwrapArgs(m, false)
	joined := strings.Join(a, " ")
	if !strings.Contains(joined, "--bind /domains/app-config/org.example.atlas /domain/config") {
		t.Fatalf("app config mount missing: %s", joined)
	}
	clear := -1
	for i, arg := range a {
		if arg == "--clearenv" {
			clear = i
			break
		}
	}
	flag := -1
	for i, arg := range a {
		if arg == "AURORA_APP_CONFIG_SHARED" {
			flag = i
			break
		}
	}
	if clear < 0 || flag <= clear || flag+1 >= len(a) || a[flag+1] != "1" {
		t.Fatalf("shared-config flag must follow --clearenv: %v", a)
	}
}

func TestWaylandGrantBindsTheSocketAloneNeverItsParent(t *testing.T) {
	rt := t.TempDir()
	t.Setenv("XDG_RUNTIME_DIR", rt)
	t.Setenv("AURORA_WAYLAND", "wayland-9")
	t.Setenv("WAYLAND_DISPLAY", "")
	l, err := net.Listen("unix", filepath.Join(rt, "wayland-9"))
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	s := Store{Root: t.TempDir()}
	m := &Meta{Name: "d2", Grants: []Grant{{Kind: "device", Device: "wayland"}}}
	a := s.BwrapArgs(m, false)
	got := joined(a)
	if !strings.Contains(got, "--bind "+filepath.Join(rt, "wayland-9")+" "+DisplayPath) {
		t.Fatalf("socket not bound: %s", got)
	}
	if !strings.Contains(got, "--setenv WAYLAND_DISPLAY "+DisplayPath) {
		t.Fatalf("WAYLAND_DISPLAY not set: %s", got)
	}
	for i, x := range a {
		if x == rt || x == filepath.Join(rt, "aurora") {
			t.Fatalf("argv binds the runtime directory (arg %d): %s", i, got)
		}
	}
}

func TestWaylandSocketMustBeASocket(t *testing.T) {
	rt := t.TempDir()
	t.Setenv("XDG_RUNTIME_DIR", rt)
	t.Setenv("AURORA_WAYLAND", "aurora") // a directory in real life: holds approval.key
	if _, err := WaylandSocket(); err == nil {
		t.Fatal("a missing path was accepted")
	}
	t.Setenv("AURORA_WAYLAND", ".")
	if _, err := WaylandSocket(); err == nil || !strings.Contains(err.Error(), "not a unix socket") {
		t.Fatalf("a directory was accepted as the socket: %v", err)
	}
}

// The host's WAYLAND_DISPLAY must never become the domain's socket.
func TestHostWaylandDisplayIsIgnored(t *testing.T) {
	rt := t.TempDir()
	t.Setenv("XDG_RUNTIME_DIR", rt)
	t.Setenv("AURORA_WAYLAND", "")
	l, err := net.Listen("unix", filepath.Join(rt, "wayland-0"))
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	t.Setenv("WAYLAND_DISPLAY", "wayland-0")
	if p, err := WaylandSocket(); err == nil {
		t.Fatalf("resolved %s from the host's WAYLAND_DISPLAY", p)
	}
}

func TestUnknownDeviceRefused(t *testing.T) {
	s := Store{Root: t.TempDir()}
	if _, _, err := s.Create("d3"); err != nil {
		t.Fatal(err)
	}
	if err := s.GrantDevice("d3", "card0"); err == nil {
		t.Fatal("unknown class granted")
	}
	if err := s.GrantDevice("d3", "gpu"); err != nil {
		t.Fatal(err)
	}
	if err := s.RevokeDevice("d3", "gpu"); err != nil {
		t.Fatal(err)
	}
	if err := s.RevokeDevice("d3", "gpu"); err == nil {
		t.Fatal("second revoke should say there is no such grant")
	}
}
