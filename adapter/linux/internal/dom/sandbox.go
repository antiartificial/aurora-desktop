package dom

import (
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
)

// SockDir is the per-domain host directory bound into the domain at /run/aurora.
// A bus daemon listens on <SockDir>/bus.sock; whoever connects there is, by
// construction, a process that was given this directory, i.e. this domain.
func SockDir(name string) string {
	rt := os.Getenv("XDG_RUNTIME_DIR")
	if rt == "" {
		rt = fmt.Sprintf("/tmp/aurora-%d", os.Getuid())
	}
	return filepath.Join(rt, "aurora", "domains", name)
}

// HasNet reports whether the domain should receive the observable network
// proxy. Every sandbox gets the proxy: with no explicit net grants its policy
// is permissive, and with grants the proxy enforces the declared host list.
func HasNet(m *Meta) bool {
	return true
}

func (s Store) sandboxCABundle(name string) (string, error) {
	dirs := s.caBundleDirectories()
	return buildCABundle(s.caBundlePath(), dirs,
		filepath.Join(SockDir(name), "ca-bundle.pem"))
}

// BwrapArgs builds the bubblewrap argument vector (without the command). With
// ownUID, bwrap is already running as root of the domain's user namespace (see
// uid.go): it makes no user namespace of its own, and the payload drops to the
// domain's subuid via setpriv instead of bwrap's --cap-drop.
func (s Store) BwrapArgs(m *Meta, ownUID bool) []string {
	bundle, err := s.sandboxCABundle(m.Name)
	if err != nil {
		bundle = s.caBundlePath()
	}
	return s.bwrapArgs(m, ownUID, bundle)
}

func (s Store) bwrapArgs(m *Meta, ownUID bool, bundlePath string) []string {
	a := []string{"--unshare-pid", "--unshare-ipc", "--unshare-uts", "--unshare-cgroup-try",
		"--die-with-parent", "--new-session", "--hostname", m.Name}
	if !ownUID {
		a = append(a, "--unshare-user", "--cap-drop", "ALL")
	}
	// ALWAYS --unshare-net. Each domain can only use the host-side proxy
	// (netproxy.go), which is observable and applies either permissive default
	// policy or an explicit host-grant allowlist.
	hasNet := HasNet(m)
	caBundle := ""
	type caDirectoryMount struct{ source, guest string }
	caDirectoryMounts := []caDirectoryMount{}
	caDirectoryTargets := []string{}
	a = append(a, "--unshare-net")
	// minimal read-only system: /usr plus the merged-usr links
	a = append(a, "--ro-bind", "/usr", "/usr")
	for _, d := range []string{"bin", "sbin", "lib", "lib64"} {
		host := "/" + d
		if t, err := os.Readlink(host); err == nil {
			a = append(a, "--symlink", t, host)
		} else if st, err := os.Stat(host); err == nil && st.IsDir() {
			a = append(a, "--ro-bind", host, host)
		}
	}
	a = append(a, "--proc", "/proc", "--dev", "/dev", "--tmpfs", "/tmp")
	etc := []string{"passwd", "group", "ld.so.cache", "nsswitch.conf"}
	if hasNet {
		// Keep host trust material available without exposing adjacent private-key
		// directories such as /etc/ssl/private or /etc/pki/tls/private. TLS clients
		// also get the resolved CA bundle at a stable system certificate path.
		// crypto-policies is an optional host TLS-policy directory used by several
		// Linux OpenSSL builds; it is harmless when a distro lacks it.
		etc = append(etc, "crypto-policies")
		// Resolve the host trust bundle through the Linux adapter and expose it at
		// one stable path, independent of the distribution's /etc/ssl layout.
		if bundlePath != "" {
			caBundle = bundlePath
		}
		if exe, err := os.Executable(); err == nil {
			a = append(a, "--ro-bind", exe, NetFwdPath)
		}
		// Preserve an explicitly configured OpenSSL/GnuTLS CA directory without
		// passing the host's environment through --clearenv. Each directory gets
		// a stable in-domain target, and the number of targets is bounded by the
		// Linux trust-store provider.
		for i, source := range s.caBundleDirectories() {
			target := filepath.Join(SockDir(m.Name), "ca-dirs", fmt.Sprint(i))
			if err := os.MkdirAll(target, 0o700); err != nil {
				continue
			}
			guest := fmt.Sprintf("/etc/ssl/aurora-certs/dirs/%d", i)
			caDirectoryMounts = append(caDirectoryMounts, caDirectoryMount{source, guest})
		}
	}
	for _, f := range etc {
		a = append(a, "--ro-bind-try", "/etc/"+f, "/etc/"+f)
	}
	// Binding individual files into a minimal root makes bubblewrap synthesize
	// /etc with private parent permissions. Restore the conventional searchable
	// directory mode so the domain's subordinate uid can read the mounted public
	// configuration files; only the explicitly mounted entries are present.
	a = append(a, "--chmod", "0755", "/etc")
	if hasNet {
		// Mount only public trust-store locations. Binding /etc/ssl or /etc/pki
		// wholesale would also expose private keys stored in sibling directories.
		for _, path := range []string{
			"/etc/ssl/certs",
			"/etc/ssl/cert.pem",
			"/etc/ssl/ca-bundle.pem",
			"/etc/pki/ca-trust",
			"/etc/pki/tls/certs",
			"/etc/ca-certificates",
		} {
			a = append(a, "--ro-bind-try", path, path)
		}
	}
	for _, g := range m.Grants {
		if g.Kind != "path" {
			continue
		}
		flag := "--ro-bind"
		if g.Mode == "rw" {
			flag = "--bind"
		}
		a = append(a, flag, g.Path, g.Path)
	}
	for _, sd := range Subdirs {
		source := filepath.Join(s.Dir(m.Name), sd)
		if sd == "config" && m.AppConfig != "" {
			source = filepath.Join(s.Root, "app-config", m.AppConfig)
		}
		a = append(a, "--bind", source, "/domain/"+sd)
	}
	a = append(a, "--bind", SockDir(m.Name), "/run/aurora")
	// Public trust roots are exposed at conventional certificate paths instead
	// of below the mode-0700 per-domain runtime directory. /etc and /etc/ssl stay
	// searchable by the app uid, while each selected host bundle remains read-only.
	if caBundle != "" || len(caDirectoryMounts) > 0 {
		a = append(a, "--chmod", "0755", "/etc/ssl")
		a = append(a, "--dir", "/etc/ssl/aurora-certs")
		if len(caDirectoryMounts) > 0 {
			a = append(a, "--dir", "/etc/ssl/aurora-certs/dirs")
			for _, mount := range caDirectoryMounts {
				a = append(a, "--dir", mount.guest)
			}
		}
	}
	if caBundle != "" {
		a = append(a, "--ro-bind", caBundle, "/etc/ssl/cert.pem")
	}
	for _, mount := range caDirectoryMounts {
		a = append(a, "--ro-bind", mount.source, mount.guest)
		caDirectoryTargets = append(caDirectoryTargets, mount.guest)
	}
	// User-installed fonts are part of the desktop's normal presentation data. Keep them
	// available to sandboxed clients as read-only directories, without exposing the rest of
	// XDG_DATA_HOME or the user's home. The targets live inside the already-bound per-domain
	// runtime directory and the renderer scans /run/aurora/fonts in addition to system roots.
	fontRoot := filepath.Join(SockDir(m.Name), "fonts")
	if os.MkdirAll(fontRoot, 0o700) == nil {
		fontIndex := 0
		seenFonts := make(map[string]struct{})
		allowedRoots := userFontRoots()
		for _, source := range userFontDirs() {
			resolved, err := filepath.EvalSymlinks(source)
			if err != nil {
				continue
			}
			resolved, err = filepath.Abs(resolved)
			if err != nil {
				continue
			}
			// A conventional font path may itself be a symlink. Resolve it before
			// mounting and refuse targets outside HOME or an explicitly configured
			// XDG_DATA_HOME; otherwise a font-directory symlink could expose an
			// unrelated host directory to every sandboxed app.
			if !pathWithinAnyRoot(resolved, allowedRoots) {
				continue
			}
			if _, duplicate := seenFonts[resolved]; duplicate {
				continue
			}
			st, err := os.Stat(resolved)
			if err != nil || !st.IsDir() {
				continue
			}
			target := filepath.Join(fontRoot, fmt.Sprintf("%d", fontIndex))
			if os.MkdirAll(target, 0o700) != nil {
				continue
			}
			a = append(a, "--ro-bind", resolved,
				filepath.Join("/run/aurora/fonts", fmt.Sprintf("%d", fontIndex)))
			seenFonts[resolved] = struct{}{}
			fontIndex++
		}
	}
	devArgs, devEnv := DeviceArgs(m)
	a = append(a, devArgs...)
	a = append(a, "--clearenv",
		"--setenv", "PATH", "/usr/bin:/bin",
		"--setenv", "HOME", "/domain/data",
		"--setenv", "XDG_DATA_HOME", "/domain/data",
		"--setenv", "XDG_CONFIG_HOME", "/domain/config",
		"--setenv", "XDG_CACHE_HOME", "/domain/cache",
		"--setenv", "AURORA_DOMAIN", m.Name,
		"--setenv", "AURORA_DOMAIN_ID", ExecID(m),
		"--setenv", "AURORA_BUS_SOCKET", "/run/aurora/bus.sock",
		// AURORA_BUS_SOCKET is busprobe's and aurora-preflight's name for the
		// same socket; the toolkit's BusClient reads AURORA_BUS_SOCK. Both are
		// set because both are in use, and neither can be derived inside the
		// domain: --clearenv wipes XDG_RUNTIME_DIR, which is what the toolkit
		// would otherwise fall back to.
		"--setenv", "AURORA_BUS_SOCK", "/run/aurora/bus.sock",
		"--setenv", "TERM", termOr(),
		"--chdir", "/domain/data")
	// The terminal is the only first-party app that needs the user's selected
	// command interpreter. Keep the rest of the sandbox environment scrubbed;
	// pass SHELL only when its resolved executable is inside the read-only /usr
	// tree this domain actually receives.
	if m.AppID == "org.aurora.terminal" {
		if shell := terminalShell(); shell != "" {
			a = append(a, "--setenv", "SHELL", shell)
		}
	}
	if m.AppConfig != "" {
		a = append(a, "--setenv", "AURORA_APP_CONFIG_SHARED", "1")
	}
	if hasNet {
		px := "http://" + NetFwdAddr
		for _, k := range []string{"HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "http_proxy", "https_proxy", "all_proxy"} {
			a = append(a, "--setenv", k, px)
		}
		a = append(a, "--setenv", "NO_PROXY", "", "--setenv", "no_proxy", "")
		if caBundle != "" {
			// SSL_CERT_FILE is used by Go and OpenSSL-based clients, including
			// OpenSSL-backed curl. Do not set CURL_CA_BUNDLE as well: curl 8.23
			// on the development host rejects this same bundle through that
			// variable (error 77), but accepts SSL_CERT_FILE and proceeds to TLS.
			a = append(a, "--setenv", "SSL_CERT_FILE", "/etc/ssl/cert.pem",
				"--setenv", "REQUESTS_CA_BUNDLE", "/etc/ssl/cert.pem",
				"--setenv", "GIT_SSL_CAINFO", "/etc/ssl/cert.pem",
				"--setenv", "NODE_EXTRA_CA_CERTS", "/etc/ssl/cert.pem")
		}
		if len(caDirectoryTargets) > 0 {
			a = append(a, "--setenv", "SSL_CERT_DIR", strings.Join(caDirectoryTargets, string(os.PathListSeparator)))
		}
	}
	return append(a, devEnv...)
}

func terminalShell() string {
	shell := os.Getenv("SHELL")
	if !filepath.IsAbs(shell) {
		return ""
	}
	resolved, err := filepath.EvalSymlinks(shell)
	if err != nil {
		return ""
	}
	resolved, err = filepath.Abs(resolved)
	if err != nil {
		return ""
	}
	rel, err := filepath.Rel("/usr", resolved)
	if err != nil || rel == ".." || strings.HasPrefix(rel, ".."+string(filepath.Separator)) {
		return ""
	}
	info, err := os.Stat(resolved)
	if err != nil || !info.Mode().IsRegular() || info.Mode()&0o111 == 0 {
		return ""
	}
	return resolved
}

func userFontRoots() []string {
	var roots []string
	home := os.Getenv("HOME")
	if home != "" {
		if resolved, err := filepath.EvalSymlinks(home); err == nil {
			if absolute, err := filepath.Abs(resolved); err == nil {
				roots = append(roots, absolute)
			}
		}
	}
	if configured := os.Getenv("XDG_DATA_HOME"); configured != "" {
		if resolved, err := filepath.EvalSymlinks(configured); err == nil {
			if absolute, err := filepath.Abs(resolved); err == nil {
				roots = append(roots, absolute)
			}
		}
	}
	return roots
}

func pathWithinAnyRoot(path string, roots []string) bool {
	path, err := filepath.Abs(path)
	if err != nil {
		return false
	}
	for _, root := range roots {
		rel, err := filepath.Rel(root, path)
		if err != nil {
			continue
		}
		if rel == "." || (rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator))) {
			return true
		}
	}
	return false
}

// userFontDirs returns only conventional per-user font directories. Applications
// can render with installed fonts without gaining access to the user's other data.
func userFontDirs() []string {
	home := os.Getenv("HOME")
	if home == "" {
		return nil
	}
	dataHome := os.Getenv("XDG_DATA_HOME")
	if dataHome == "" {
		dataHome = filepath.Join(home, ".local", "share")
	}
	return []string{
		filepath.Join(dataHome, "fonts"),
		filepath.Join(home, ".local", "share", "fonts"),
		filepath.Join(home, ".fonts"),
	}
}

func termOr() string {
	if t := os.Getenv("TERM"); t != "" {
		return t
	}
	return "dumb"
}

// Run executes argv inside the domain and returns its exit code.
// Warnings (e.g. unenforced limits) are written to stderr.
func (s Store) Run(name string, argv []string, stdin io.Reader, stdout, stderr io.Writer) (int, error) {
	return s.run(name, argv, stdin, stdout, stderr, true)
}

// RunTransient executes a short-lived helper in the domain without replacing
// the namespace record of the long-lived window run. It still registers its
// namespace with busd for the duration of the helper, so its bus connection is
// attested, but it is not a target for later file-drop mounts.
func (s Store) RunTransient(name string, argv []string, stdin io.Reader, stdout, stderr io.Writer) (int, error) {
	return s.run(name, argv, stdin, stdout, stderr, false)
}

func (s Store) run(name string, argv []string, stdin io.Reader, stdout, stderr io.Writer, persistent bool) (int, error) {
	if stderr == nil {
		stderr = io.Discard
	}
	m, err := s.Load(name)
	if err != nil {
		return 0, err
	}
	if len(argv) == 0 {
		return 0, errors.New("no command given")
	}
	if HasNet(m) && s.caBundlePath() == "" && len(s.caBundleDirectories()) == 0 {
		fmt.Fprintln(stderr, "domain: warning: no usable host CA bundle or CA directory was found; TLS verification may fail. Set AURORA_HOST_CA_BUNDLE, SSL_CERT_FILE, or SSL_CERT_DIR, or install the host's CA certificates.")
	}
	bw, err := exec.LookPath("bwrap")
	if err != nil {
		return 0, errors.New("bwrap not found in PATH")
	}
	if err := os.MkdirAll(SockDir(name), 0o700); err != nil {
		return 0, err
	}
	bundle, caErr := s.sandboxCABundle(name)
	if caErr != nil {
		fmt.Fprintf(stderr, "domain: warning: could not combine configured CA-directory certificates into the compatibility bundle: %v\n", caErr)
		bundle = s.caBundlePath()
	}
	for _, g := range m.Grants {
		if g.Kind == "path" {
			if _, err := os.Stat(g.Path); err != nil {
				fmt.Fprintf(stderr, "domain: warning: granted path %s is not accessible: %v\n", g.Path, err)
			}
		}
	}
	for _, w := range DeviceWarnings(m) {
		fmt.Fprintf(stderr, "domain: warning: %s\n", w)
	}
	// --info-fd reports the sandbox init pid as soon as its namespaces exist;
	// --block-fd holds the payload until we have recorded (and, with a bus,
	// registered) those namespaces. fds 3 and 4 in the child.
	infoR, infoW, err := os.Pipe()
	if err != nil {
		return 0, err
	}
	blockR, blockW, err := os.Pipe()
	if err != nil {
		return 0, err
	}
	defer infoR.Close()
	defer blockW.Close()
	own, why := false, s.AssignUID(m)
	if why == nil {
		why = subTools()
	}
	if why != nil {
		fmt.Fprintf(stderr, "domain: warning: running WITHOUT its own uid (shares the host user's): %v\n", why)
	} else {
		own = true
	}
	args := append([]string{"--info-fd", "3", "--block-fd", "4"}, s.bwrapArgs(m, own, bundle)...)
	full := append(append([]string{bw}, args...), "--")
	if own {
		drop, err := privDrop(m)
		if err != nil {
			return 0, fmt.Errorf("per-domain uid: %v", err)
		}
		// The user namespace bootstrap installs its two-range map with
		// newuidmap/newgidmap before it execs bubblewrap as namespace root.
		// bwrap then execs setpriv in the sandbox as the domain's subuid.
		full = append(full, drop...)
	}
	if HasNet(m) {
		stop, err := s.startNetProxy(m, stderr)
		if err != nil {
			return 0, err
		}
		defer stop()
		full = append(full, NetFwdPath, NetFwdCmd, "--")
	}
	full = append(full, argv...)
	var gate *usernsGate
	if own {
		var err error
		full, gate, err = usernsCommand(full)
		if err != nil {
			return 0, fmt.Errorf("per-domain uid: %w", err)
		}
	}
	cmd := exec.Command(full[0], full[1:]...)
	cmd.ExtraFiles = []*os.File{infoW, blockR}
	cmd.Stdin, cmd.Stdout, cmd.Stderr = stdin, stdout, stderr
	cmd.Env = []string{"PATH=/usr/bin:/bin"} // unshare finds newuidmap; the domain env is set via --setenv
	if m.Limits != (Limits{}) {
		for _, r := range ApplyLimits(name, m.Limits) {
			if !r.Applied {
				fmt.Fprintf(stderr, "domain: warning: %s limit NOT enforced: %s\n", r.Controller, r.Detail)
			}
		}
	}
	// Every run goes into the domain's own cgroup, limits or not: this is what
	// lets a bus daemon attest that a connecting pid is inside the domain.
	if d, err := EnsureCgroup(name); err != nil {
		fmt.Fprintf(stderr, "domain: warning: running WITHOUT a domain cgroup, the bus cannot attest this process: %v\n", err)
	} else if fd, err := syscall.Open(d, syscall.O_RDONLY|syscall.O_DIRECTORY, 0); err != nil {
		fmt.Fprintf(stderr, "domain: warning: running WITHOUT a domain cgroup, the bus cannot attest this process: %v\n", err)
	} else {
		defer syscall.Close(fd)
		cmd.SysProcAttr = &syscall.SysProcAttr{UseCgroupFD: true, CgroupFD: fd}
	}
	if gate != nil {
		err = startMapped(cmd, gate)
	} else {
		err = cmd.Start()
	}
	infoW.Close()
	blockR.Close()
	if err != nil {
		return 0, err
	}
	unregister := s.recordRun(name, infoR, stderr, persistent)
	blockW.Close() // release the payload
	err = cmd.Wait()
	unregister()
	var ee *exec.ExitError
	if errors.As(err, &ee) {
		return ee.ExitCode(), nil
	}
	return 0, err
}
