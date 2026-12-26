// Package domain drives the adapter/linux `domain` CLI.
package domain

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"
)

// Result is what a command run inside a domain produced.
type Result struct {
	Stdout []byte
	Stderr []byte
	Exit   int
}

// Runner is the controller's view of domain tooling. The real one shells out
// to `domain`; tests inject a fake that records calls.
type Runner interface {
	// Available returns nil if domains can be used, else the reason not.
	Available() error
	// Ensure creates the domain if it does not exist.
	Ensure(name string) error
	BindAppIdentity(name, appID string) error
	// UseAppConfig mounts the persistent config tree for an opted-in app.
	UseAppConfig(name, appID string) error
	// InstallImage copies the app directory, and the executable if it lives
	// elsewhere, into the domain's own storage and returns the executable's
	// path as seen inside the domain.
	InstallImage(name, srcDir, exe string) (string, error)
	// Identity returns the domain's attested bus identity (`domain exec-id`)
	// and the host path of its bus socket (`domain sockpath`).
	Identity(name string) (id, sock string, err error)
	// Cgroup returns the domain's cgroup in /proc/<pid>/cgroup form (`domain cgroup`).
	Cgroup(name string) (string, error)
	Grant(name, path, mode string) error // mode "ro" or "rw"
	GrantNet(name, host string) error
	Revoke(name, path string) error
	// GrantDevice puts a device class ("gpu", "wayland") into the domain's
	// next run; RevokeDevice takes it out. See decision 0014.
	GrantDevice(name, class string) error
	RevokeDevice(name, class string) error
	Run(ctx context.Context, name string, argv []string, stdin []byte) (Result, error)
	// MountDrop mounts one canonical host path into the RUNNING domain (`domain drop`), read-only
	// unless mode is "rw", and says where the domain sees it. UnmountDrop revokes it. Decision 0020.
	MountDrop(name, path, mode string) (DropMount, error)
	UnmountDrop(name, id string) error
	// Start runs argv in the domain without waiting: a window, which lives as
	// long as the user keeps it open (decision 0012). Cancelling ctx ends it.
	Start(ctx context.Context, name string, argv []string) (Proc, error)
	// Destroy removes the domain and its storage.
	Destroy(name string) error
}

// DropMount is one path mounted into a running domain.
type DropMount struct {
	ID    string `json:"id"`
	Host  string `json:"host"`
	Guest string `json:"guest"` // the path inside the domain: /run/aurora/drops/<id>/<name>
	Mode  string `json:"mode"`
	Dir   bool   `json:"dir"`
}

// Proc is a command started in a domain.
type Proc interface {
	// Wait blocks until the command ends and returns its exit status.
	Wait() (exit int, err error)
	// Stderr is the tail of what it and the domain tooling wrote to stderr so far.
	Stderr() string
}

// CLI shells out to the `domain` binary.
type CLI struct {
	Bin       string // path to the domain binary
	BusSocket string // session socket used to register live sandbox namespaces
}

// Locate finds the domain binary: explicit path, $AURORA_DOMAIN_BIN, PATH,
// then adapter/linux/out/domain next to the source tree (found from repoHint
// or the working directory upwards). Returns "" if none.
func Locate(explicit, repoHint string) string {
	if explicit != "" {
		return explicit
	}
	if p := os.Getenv("AURORA_DOMAIN_BIN"); p != "" {
		return p
	}
	if p, err := exec.LookPath("domain"); err == nil {
		return p
	}
	for _, start := range []string{repoHint, "."} {
		if start == "" {
			continue
		}
		dir, err := filepath.Abs(start)
		if err != nil {
			continue
		}
		for ; ; dir = filepath.Dir(dir) {
			c := filepath.Join(dir, "adapter", "linux", "out", "domain")
			if st, err := os.Stat(c); err == nil && !st.IsDir() {
				return c
			}
			if dir == filepath.Dir(dir) {
				break
			}
		}
	}
	return ""
}

func (c CLI) Available() error {
	if c.Bin == "" {
		return errors.New("domain binary not found (set --domain-bin or AURORA_DOMAIN_BIN, or build adapter/linux: go build -o out/domain ./cmd/domain)")
	}
	if _, err := os.Stat(c.Bin); err != nil {
		return fmt.Errorf("domain binary: %w", err)
	}
	if _, err := exec.LookPath("bwrap"); err != nil {
		return errors.New("bwrap not found in PATH")
	}
	return nil
}

func (c CLI) do(ctx context.Context, stdin []byte, args ...string) (Result, error) {
	var out, errb bytes.Buffer
	cmd := exec.CommandContext(ctx, c.Bin, args...)
	cmd.Env = c.env()
	cmd.Stdin = bytes.NewReader(stdin)
	cmd.Stdout, cmd.Stderr = &out, &errb
	cmd.WaitDelay = 2 * time.Second
	err := cmd.Run()
	res := Result{Stdout: out.Bytes(), Stderr: errb.Bytes()}
	var ee *exec.ExitError
	if errors.As(err, &ee) {
		res.Exit = ee.ExitCode()
		return res, nil
	}
	return res, err
}

// env passes the exact bus socket used by controllerd into every domain run.
// nsrun registers its live namespaces through the session socket before it
// releases the sandbox payload. Keep an explicitly configured socket in sync
// with the controller's bus client even when the parent environment differs.
func (c CLI) env() []string {
	if c.BusSocket == "" {
		return nil
	}
	const key = "AURORA_BUS_SOCK="
	env := os.Environ()
	out := make([]string, 0, len(env)+1)
	for _, item := range env {
		if !strings.HasPrefix(item, key) {
			out = append(out, item)
		}
	}
	return append(out, key+c.BusSocket)
}

func (c CLI) must(args ...string) error {
	res, err := c.do(context.Background(), nil, args...)
	if err != nil {
		return err
	}
	if res.Exit != 0 {
		return fmt.Errorf("domain %s: %s", strings.Join(args, " "), strings.TrimSpace(string(res.Stderr)))
	}
	return nil
}

func (c CLI) Ensure(name string) error {
	res, err := c.do(context.Background(), nil, "create", name)
	if err != nil {
		return err
	}
	if res.Exit != 0 && !strings.Contains(string(res.Stderr), "already exists") {
		return fmt.Errorf("domain create %s: %s", name, strings.TrimSpace(string(res.Stderr)))
	}
	return nil
}

func (c CLI) UseAppConfig(name, appID string) error {
	return c.must("app-config", name, appID)
}

func (c CLI) BindAppIdentity(name, appID string) error {
	return c.must("app-identity", name, appID)
}

func (c CLI) Identity(name string) (string, string, error) {
	out := func(verb string) (string, error) {
		res, err := c.do(context.Background(), nil, verb, name)
		if err != nil {
			return "", err
		}
		if res.Exit != 0 {
			return "", fmt.Errorf("domain %s %s: %s", verb, name, strings.TrimSpace(string(res.Stderr)))
		}
		return strings.TrimSpace(string(res.Stdout)), nil
	}
	id, err := out("exec-id")
	if err != nil {
		return "", "", err
	}
	sock, err := out("sockpath")
	if err != nil {
		return "", "", err
	}
	return id, sock, nil
}

func (c CLI) Cgroup(name string) (string, error) {
	res, err := c.do(context.Background(), nil, "cgroup", name)
	if err != nil {
		return "", err
	}
	if res.Exit != 0 {
		return "", fmt.Errorf("domain cgroup %s: %s", name, strings.TrimSpace(string(res.Stderr)))
	}
	return strings.TrimSpace(string(res.Stdout)), nil
}

// Terminate kills all processes in one domain's cgroup. It is the final
// fallback for closing a window whose sandbox descendants outlive domain run.
func (c CLI) Terminate(name string) error {
	return c.must("terminate", name)
}

func (c CLI) Grant(name, path, mode string) error {
	// --exact: the controller resolved and authorised this very path; the
	// domain must bind it as given, not resolve it a second time.
	return c.must("grant", name, path, "--"+mode, "--exact")
}

func (c CLI) GrantNet(name, host string) error {
	return c.must("grant", name, "--net", host)
}

func (c CLI) Revoke(name, path string) error { return c.must("revoke", name, path) }

func (c CLI) GrantDevice(name, class string) error {
	return c.must("grant", name, "--device", class)
}

func (c CLI) RevokeDevice(name, class string) error {
	return c.must("revoke", name, "--device", class)
}

func (c CLI) MountDrop(name, path, mode string) (DropMount, error) {
	var m DropMount
	res, err := c.do(context.Background(), nil, "drop", name, path, "--"+mode)
	if err != nil {
		return m, err
	}
	if res.Exit != 0 {
		return m, fmt.Errorf("domain drop %s: %s", name, strings.TrimSpace(string(res.Stderr)))
	}
	if err := json.Unmarshal(bytes.TrimSpace(res.Stdout), &m); err != nil || m.Guest == "" {
		return DropMount{}, fmt.Errorf("domain drop %s: unreadable answer %q", name, strings.TrimSpace(string(res.Stdout)))
	}
	return m, nil
}

func (c CLI) UnmountDrop(name, id string) error { return c.must("undrop", name, id) }

func (c CLI) Run(ctx context.Context, name string, argv []string, stdin []byte) (Result, error) {
	// Controller.Run is for one-shot helpers and verbs inside a window's domain.
	// Keep those short-lived namespaces registered with busd, but do not let one
	// replace the long-lived window run used as the target for file-drop mounts.
	return c.do(ctx, stdin, append([]string{"run", "--transient", name, "--"}, argv...)...)
}

// tailBuf keeps the last max bytes written to it, safe for concurrent use. A
// window's stderr is unbounded in time; this is what stops it being unbounded
// in memory.
type tailBuf struct {
	mu  sync.Mutex
	max int
	b   []byte
}

func (t *tailBuf) Write(p []byte) (int, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.b = append(t.b, p...)
	if len(t.b) > t.max {
		t.b = append([]byte(nil), t.b[len(t.b)-t.max:]...)
	}
	return len(p), nil
}

func (t *tailBuf) String() string {
	t.mu.Lock()
	defer t.mu.Unlock()
	return string(t.b)
}

type cliProc struct {
	cmd *exec.Cmd
	err tailBuf
}

func (p *cliProc) Stderr() string { return p.err.String() }

func (p *cliProc) Wait() (int, error) {
	err := p.cmd.Wait()
	var ee *exec.ExitError
	if errors.As(err, &ee) {
		return ee.ExitCode(), nil
	}
	return 0, err
}

func (c CLI) Start(ctx context.Context, name string, argv []string) (Proc, error) {
	p := &cliProc{err: tailBuf{max: 8 << 10}}
	p.cmd = exec.CommandContext(ctx, c.Bin, append([]string{"run", name, "--"}, argv...)...)
	p.cmd.Env = c.env()
	p.cmd.Stdin = nil
	p.cmd.Stdout, p.cmd.Stderr = io.Discard, &p.err
	p.cmd.WaitDelay = 2 * time.Second
	if err := p.cmd.Start(); err != nil {
		return nil, err
	}
	return p, nil
}

func (c CLI) Destroy(name string) error { return c.must("destroy", name) }

// Root mirrors the domain CLI's data dir choice.
func Root() string {
	if d := os.Getenv("AURORA_DOMAINS_DIR"); d != "" {
		return d
	}
	base := os.Getenv("XDG_DATA_HOME")
	if base == "" {
		home, _ := os.UserHomeDir()
		base = filepath.Join(home, ".local", "share")
	}
	return filepath.Join(base, "aurora", "domains")
}

// InstallImage puts the app's files in <domain>/data/app, which the domain
// sees as /domain/data/app. The app's code is part of the domain, not a grant.
func (c CLI) InstallImage(name, srcDir, exe string) (string, error) {
	dst := filepath.Join(Root(), name, "data", "app")
	srcRoot, err := filepath.Abs(srcDir)
	if err != nil {
		return "", err
	}
	exePath, err := filepath.Abs(exe)
	if err != nil {
		return "", err
	}
	exeRel, err := filepath.Rel(srcRoot, exePath)
	if err != nil {
		return "", err
	}
	inBundle := exeRel != "." && exeRel != ".." &&
		!strings.HasPrefix(exeRel, ".."+string(filepath.Separator))
	parent := filepath.Dir(dst)
	if err := os.MkdirAll(parent, 0o700); err != nil {
		return "", err
	}
	parentDir, err := openDirectory(parent)
	if err != nil {
		return "", err
	}
	defer parentDir.Close()
	stageName, stageDir, err := createDirectoryAt(parentDir, ".app-stage-")
	if err != nil {
		return "", err
	}
	defer func() {
		_ = stageDir.Close()
		_ = removeTreeAt(parentDir, stageName)
	}()
	if err := copyTreeTo(srcDir, stageDir); err != nil {
		return "", err
	}
	installedExe := filepath.Base(exePath)
	if inBundle {
		// The app tree already contains this executable. Copying it again to the
		// bundle root both collides with its basename and loses the manifest path.
		// Verify the staged entry is a regular executable; copyTree intentionally
		// omits symlinks and special files.
		installedExe = exeRel
		stagedExe, err := openFileAt(stageDir, exeRel)
		if err != nil {
			return "", fmt.Errorf("app executable was not copied into its image: %w", err)
		}
		info, statErr := stagedExe.Stat()
		closeErr := stagedExe.Close()
		if statErr != nil {
			return "", statErr
		}
		if closeErr != nil {
			return "", closeErr
		}
		if !info.Mode().IsRegular() || info.Mode().Perm()&0o111 == 0 {
			return "", fmt.Errorf("app executable in image is not a regular executable file")
		}
	} else {
		if err := copyFileTo(exePath, stageDir, installedExe, 0o755); err != nil {
			return "", err
		}
	}
	if err := stageDir.Close(); err != nil {
		return "", err
	}
	if err := replaceInstalledImageAt(parentDir, stageName, filepath.Base(dst)); err != nil {
		return "", err
	}
	return "/domain/data/app/" + filepath.ToSlash(installedExe), nil
}

func replaceInstalledImageAt(parent *os.File, stageName, destinationName string) error {
	return replaceInstalledImageAtWith(parent, stageName, destinationName, renameExchangeAt)
}

func replaceInstalledImageAtWith(parent *os.File, stageName, destinationName string,
	exchange func(int, string, string) error) error {
	parentFD := int(parent.Fd())
	destinationFD, err := syscall.Openat(parentFD, destinationName,
		syscall.O_RDONLY|syscall.O_DIRECTORY|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0)
	if err == syscall.ENOENT {
		return syscall.Renameat(parentFD, stageName, parentFD, destinationName)
	}
	if err != nil {
		return err
	}
	if err := syscall.Close(destinationFD); err != nil {
		return err
	}
	if err := exchange(parentFD, stageName, destinationName); err == nil {
		return removeTreeAt(parent, stageName)
	} else if !errors.Is(err, syscall.ENOSYS) && !errors.Is(err, syscall.EINVAL) && !errors.Is(err, syscall.EOPNOTSUPP) {
		return err
	}

	// Keep the old image recoverable if this filesystem cannot exchange names.
	backupName, backupDir, err := createDirectoryAt(parent, ".app-old-")
	if err != nil {
		return err
	}
	if err := backupDir.Close(); err != nil {
		return err
	}
	if err := syscall.Renameat(parentFD, destinationName, parentFD, backupName); err != nil {
		_ = removeTreeAt(parent, backupName)
		return err
	}
	if err := syscall.Renameat(parentFD, stageName, parentFD, destinationName); err != nil {
		if restoreErr := syscall.Renameat(parentFD, backupName, parentFD, destinationName); restoreErr != nil {
			return fmt.Errorf("publish app image: %w (restore previous image from %s: %v)", err, backupName, restoreErr)
		}
		return err
	}
	return removeTreeAt(parent, backupName)
}

// InstallHelper copies the helper binary src into <domain>/data/helpers and
// returns its path inside the domain. It is not an app grant: it is code the
// controller runs in the domain to publish on the domain's own bus socket.
func (c CLI) InstallHelper(name, src string) (string, error) {
	dst := filepath.Join(Root(), name, "data", "helpers")
	if err := os.MkdirAll(dst, 0o755); err != nil {
		return "", err
	}
	base := filepath.Base(src)
	if err := copyFile(src, filepath.Join(dst, base), 0o755); err != nil {
		return "", err
	}
	return "/domain/data/helpers/" + base, nil
}
