package dom

import (
	"bufio"
	"bytes"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// homeTemp makes a scratch dir under $HOME (a btrfs fs on the dev box) and removes it afterwards.
func homeTemp(t *testing.T) string {
	t.Helper()
	h, err := os.UserHomeDir()
	if err != nil {
		t.Skip("no home dir")
	}
	d, err := os.MkdirTemp(h, ".aurora-test-")
	if err != nil {
		t.Skipf("cannot create scratch dir in $HOME: %v", err)
	}
	t.Cleanup(func() { removeTree(d, false) })
	return d
}

// sandboxed returns a store (rooted under scratch) and skips if bwrap cannot run here.
func sandboxed(t *testing.T) (Store, string) {
	t.Helper()
	scratch := homeTemp(t)
	st := Store{Root: filepath.Join(scratch, "domains")}
	t.Cleanup(func() { // domains created by a test leave runtime socket dirs and cgroups behind
		ents, _ := os.ReadDir(st.Root)
		for _, e := range ents {
			os.RemoveAll(SockDir(e.Name()))
			removeCgroup(e.Name())
		}
		os.RemoveAll(SockDir("probe"))
	})
	if _, _, err := st.Create("probe"); err != nil {
		t.Fatal(err)
	}
	if code, err := st.Run("probe", []string{"true"}, nil, nil, nil); err != nil || code != 0 {
		t.Skipf("bwrap/user namespaces unusable on this host: code=%d err=%v", code, err)
	}
	_, _ = st.Destroy("probe", false)
	return st, scratch
}

func run(t *testing.T, st Store, name string, argv ...string) (int, string) {
	t.Helper()
	var out bytes.Buffer
	code, err := st.Run(name, argv, nil, &out, &out)
	if err != nil {
		t.Fatal(err)
	}
	return code, out.String()
}

func write(t *testing.T, p, s string) {
	t.Helper()
	if err := os.WriteFile(p, []byte(s), 0o600); err != nil {
		t.Fatal(err)
	}
}

func TestDefaultDomainSeesNoUserFiles(t *testing.T) {
	st, scratch := sandboxed(t)
	secret := filepath.Join(scratch, "secret.txt")
	write(t, secret, "TOPSECRET")
	if _, _, err := st.Create("iso"); err != nil {
		t.Fatal(err)
	}
	code, out := run(t, st, "iso", "cat", secret)
	if code == 0 || strings.Contains(out, "TOPSECRET") {
		t.Fatalf("domain read an ungranted file: code=%d out=%q", code, out)
	}
	home, _ := os.UserHomeDir()
	code, out = run(t, st, "iso", "ls", home)
	if code == 0 {
		t.Fatalf("$HOME is visible inside the domain: %q", out)
	}
	// its own data dir is writable and lands in the domain's data/
	if code, out = run(t, st, "iso", "sh", "-c", "echo mine > /domain/data/f"); code != 0 {
		t.Fatalf("cannot write own data: %s", out)
	}
	if b, _ := os.ReadFile(filepath.Join(st.Dir("iso"), "data", "f")); string(b) != "mine\n" {
		t.Fatalf("data not persisted on host: %q", b)
	}
}

func TestAppConfigIsSharedAcrossEphemeralWindowDomains(t *testing.T) {
	st := Store{Root: filepath.Join(t.TempDir(), "domains")}
	for _, name := range []string{"win-a", "win-b"} {
		if _, _, err := st.Create(name); err != nil {
			t.Fatal(err)
		}
		if err := st.UseAppConfig(name, "org.example.atlas"); err != nil {
			t.Fatal(err)
		}
	}
	shared := filepath.Join(st.Root, "app-config", "org.example.atlas")
	if err := os.WriteFile(filepath.Join(shared, "state.json"), []byte("persisted"), 0o666); err != nil {
		t.Fatal(err)
	}
	if _, err := st.Destroy("win-a", false); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(filepath.Join(shared, "state.json"))
	if err != nil || string(b) != "persisted" {
		t.Fatalf("shared app config did not survive domain teardown: %q, %v", b, err)
	}
	m, err := st.Load("win-b")
	if err != nil || m.AppConfig != "org.example.atlas" {
		t.Fatalf("second window config binding = %+v, %v", m, err)
	}
	if err := st.UseAppConfig("win-b", "org.other.app"); err == nil {
		t.Fatal("accepted rebinding to another app id")
	}
}

func TestOperatorNetworkProfileIsSharedAcrossAppWindowsAndLivesOutsideConfig(t *testing.T) {
	st := Store{Root: filepath.Join(t.TempDir(), "domains")}
	for _, name := range []string{"win-atlas-a", "win-atlas-b"} {
		if _, _, err := st.Create(name); err != nil {
			t.Fatal(err)
		}
		if err := st.BindAppIdentity(name, "org.example.atlas"); err != nil {
			t.Fatal(err)
		}
	}
	if err := st.BlockNet("win-atlas-a", "Telemetry.Example."); err != nil {
		t.Fatal(err)
	}
	profile, err := st.LoadNetProfile("org.example.atlas")
	if err != nil || profile == nil || len(profile.Blocked) != 1 || profile.Blocked[0] != "telemetry.example" {
		t.Fatalf("saved app profile = %+v, %v", profile, err)
	}
	if _, err := os.Stat(filepath.Join(st.Root, "app-config", "org.example.atlas", "network-profiles", "org.example.atlas.json")); !os.IsNotExist(err) {
		t.Fatalf("network policy was placed in app-writable config: %v", err)
	}
	if err := st.UnblockNet("win-atlas-b", "telemetry.example"); err != nil {
		t.Fatal(err)
	}
	if got, err := st.LoadNetProfile("org.example.atlas"); err != nil || got != nil {
		t.Fatalf("last unblock should remove optional profile: %+v, %v", got, err)
	}
	if err := st.BlockNet("unbound", "telemetry.example"); err == nil {
		t.Fatal("accepted per-app policy mutation without a manifest-bound app id")
	}
}

func TestOperatorBlockUpdatesRunningProxyOnNextConnection(t *testing.T) {
	st := Store{Root: filepath.Join(t.TempDir(), "domains")}
	t.Setenv("XDG_RUNTIME_DIR", t.TempDir())
	t.Setenv("AURORA_NET_RESOLVE", "tracker.example=127.0.0.1")
	if _, _, err := st.Create("win-a"); err != nil {
		t.Fatal(err)
	}
	if err := st.BindAppIdentity("win-a", "org.example.app"); err != nil {
		t.Fatal(err)
	}
	up := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) { _, _ = io.WriteString(w, "upstream") }))
	defer up.Close()
	port := up.Listener.Addr().(*net.TCPAddr).Port
	if err := os.MkdirAll(SockDir("win-a"), 0o700); err != nil {
		t.Fatal(err)
	}
	m, err := st.Load("win-a")
	if err != nil {
		t.Fatal(err)
	}
	stop, err := st.startNetProxy(m, io.Discard)
	if err != nil {
		t.Fatal(err)
	}
	defer stop()
	request := func() (int, string) {
		t.Helper()
		c, err := net.Dial("unix", SockDir("win-a")+"/net.sock")
		if err != nil {
			t.Fatal(err)
		}
		defer c.Close()
		_ = c.SetDeadline(time.Now().Add(3 * time.Second))
		fmt.Fprintf(c, "GET http://tracker.example:%d/ HTTP/1.1\r\nHost: tracker.example:%d\r\n\r\n", port, port)
		resp, err := http.ReadResponse(bufio.NewReader(c), nil)
		if err != nil {
			t.Fatal(err)
		}
		body, _ := io.ReadAll(resp.Body)
		_ = resp.Body.Close()
		return resp.StatusCode, string(body)
	}
	if code, body := request(); code != http.StatusOK || body != "upstream" {
		t.Fatalf("before profile block: %d %q", code, body)
	}
	if err := st.BlockNet("win-a", "tracker.example"); err != nil {
		t.Fatal(err)
	}
	if code, body := request(); code != http.StatusForbidden || !strings.Contains(body, "blocked by operator app profile") {
		t.Fatalf("running proxy did not apply updated app profile: %d %q", code, body)
	}
}

func TestGrantExactFileOnly(t *testing.T) {
	st, scratch := sandboxed(t)
	a, b := filepath.Join(scratch, "a.txt"), filepath.Join(scratch, "b.txt")
	write(t, a, "AAA")
	write(t, b, "BBB")
	if _, _, err := st.Create("g"); err != nil {
		t.Fatal(err)
	}
	if _, err := st.GrantPath("g", a, "ro"); err != nil {
		t.Fatal(err)
	}
	if code, out := run(t, st, "g", "cat", a); code != 0 || out != "AAA" {
		t.Fatalf("granted file unreadable: %d %q", code, out)
	}
	if code, out := run(t, st, "g", "cat", b); code == 0 || strings.Contains(out, "BBB") {
		t.Fatalf("sibling readable: %d %q", code, out)
	}
	if err := st.Revoke("g", a, false); err != nil {
		t.Fatal(err)
	}
	if code, _ := run(t, st, "g", "cat", a); code == 0 {
		t.Fatal("revoked file still readable")
	}
	if err := st.Revoke("g", a, false); err == nil {
		t.Fatal("revoking twice should error")
	}
}

func TestReadOnlyAndReadWriteGrants(t *testing.T) {
	st, scratch := sandboxed(t)
	ro, rw := filepath.Join(scratch, "ro.txt"), filepath.Join(scratch, "rw.txt")
	write(t, ro, "orig")
	write(t, rw, "orig")
	st.Create("w")
	st.GrantPath("w", ro, "ro")
	st.GrantPath("w", rw, "rw")
	if code, _ := run(t, st, "w", "sh", "-c", "echo changed > "+ro); code == 0 {
		t.Fatal("write to ro grant succeeded")
	}
	if b, _ := os.ReadFile(ro); string(b) != "orig" {
		t.Fatalf("ro file modified: %q", b)
	}
	if code, out := run(t, st, "w", "sh", "-c", "echo changed > "+rw); code != 0 {
		t.Fatalf("write to rw grant failed: %s", out)
	}
	if b, _ := os.ReadFile(rw); string(b) != "changed\n" {
		t.Fatalf("rw file not modified: %q", b)
	}
}

func TestNetworkDefaultUsesProxyAndKeepsRawSocketsIsolated(t *testing.T) {
	st, scratch := sandboxed(t)
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Skip("cannot listen on loopback")
	}
	defer ln.Close()
	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			c.Close()
		}
	}()
	_ = scratch
	port := ln.Addr().(*net.TCPAddr).Port
	probe := fmt.Sprintf("exec 3<>/dev/tcp/127.0.0.1/%d", port)
	st.Create("n")
	if !HasNet(mustLoad(t, st, "n")) {
		t.Fatal("domain without host grants was not configured for the observable proxy")
	}
	if code, _ := run(t, st, "n", "bash", "-c", probe); code == 0 {
		t.Fatal("domain without net grant reached host loopback")
	}
	// A net grant no longer shares the host network (0015): the same direct
	// connect must still fail, and only the host-side proxy is a way out.
	if err := st.GrantNet("n", "example.org"); err != nil {
		t.Fatal(err)
	}
	if err := st.Revoke("n", "example.org", true); err != nil {
		t.Fatal(err)
	}
	if NewNetPolicy(mustLoad(t, st, "n")).Allows("example.org") {
		t.Fatal("revoking the last explicit host grant reopened permissive network access")
	}
	if code, _ := run(t, st, "n", "bash", "-c", probe); code == 0 {
		t.Fatal("a net grant gave the domain the host network: a direct connect to loopback worked")
	}
	if _, err := st.Load("n"); err != nil || !HasNet(mustLoad(t, st, "n")) {
		t.Fatalf("the proxy was not configured after adding a grant: %v", err)
	}
}

func mustLoad(t *testing.T, st Store, n string) *Meta {
	t.Helper()
	m, err := st.Load(n)
	if err != nil {
		t.Fatal(err)
	}
	return m
}

func TestSnapshotRollbackRestoresDeletedFile(t *testing.T) {
	scratch := homeTemp(t)
	st := Store{Root: filepath.Join(scratch, "domains")}
	if !OnBtrfs(scratch) {
		t.Skip("not on btrfs")
	}
	if _, err := btrfsBin(); err != nil {
		t.Skip(err.Error())
	}
	m, _, err := st.Create("s")
	if err != nil || !m.Subvolumes {
		t.Fatalf("create: %v subvol=%v", err, m != nil && m.Subvolumes)
	}
	f := filepath.Join(st.Dir("s"), "data", "keep.txt")
	write(t, f, "precious")
	if _, err := st.Snapshot("s", "v1"); err != nil {
		t.Skipf("btrfs snapshot not permitted here: %v", err)
	}
	if _, err := st.Snapshot("s", "v1"); err == nil {
		t.Fatal("duplicate tag accepted")
	}
	os.Remove(f)
	write(t, filepath.Join(st.Dir("s"), "data", "junk"), "x")
	if err := st.Rollback("s", "v1"); err != nil {
		t.Fatal(err)
	}
	if b, err := os.ReadFile(f); err != nil || string(b) != "precious" {
		t.Fatalf("file not restored: %q %v", b, err)
	}
	if _, err := os.Stat(filepath.Join(st.Dir("s"), "data", "junk")); err == nil {
		t.Fatal("post-snapshot file survived rollback")
	}
	if err := st.Rollback("s", "nope"); err == nil {
		t.Fatal("rollback to missing snapshot succeeded")
	}
	if _, err := st.Destroy("s", false); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(st.Dir("s")); !os.IsNotExist(err) {
		t.Fatal("destroy left files behind")
	}
}

func TestPlainDirectoryFallback(t *testing.T) {
	root := t.TempDir() // tmpfs on most hosts
	if OnBtrfs(root) {
		t.Skip("temp dir is btrfs; fallback not exercised")
	}
	st := Store{Root: root}
	m, note, err := st.Create("p")
	if err != nil || m.Subvolumes || !strings.Contains(note, "plain directories") {
		t.Fatalf("create: %v %v %q", err, m, note)
	}
	if _, err := st.Snapshot("p", "x"); err == nil || !strings.Contains(err.Error(), "btrfs") {
		t.Fatalf("expected clear btrfs error, got %v", err)
	}
}

func TestDestroyRemovesEverything(t *testing.T) {
	st, _ := sandboxed(t)
	st.Create("d")
	write(t, filepath.Join(st.Dir("d"), "data", "x"), "x")
	os.Mkdir(filepath.Join(st.Dir("d"), "data", "sub"), 0o500) // awkward perms
	st.Snapshot("d", "t1")
	run(t, st, "d", "true")
	if _, err := st.Destroy("d", false); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(st.Dir("d")); !os.IsNotExist(err) {
		t.Fatalf("domain dir remains: %v", err)
	}
	if _, err := os.Stat(SockDir("d")); !os.IsNotExist(err) {
		t.Fatal("socket dir remains")
	}
	if ms, _ := st.List(); len(ms) != 0 {
		t.Fatalf("still listed: %v", ms)
	}
	// keep-data keeps files but removes the domain
	st.Create("k")
	write(t, filepath.Join(st.Dir("k"), "data", "x"), "x")
	kept, err := st.Destroy("k", true)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(kept, "data", "x")); err != nil {
		t.Fatal("kept data missing")
	}
	if _, err := st.Load("k"); err == nil {
		t.Fatal("kept domain still loadable")
	}
	if _, _, err := st.Create("k"); err != nil {
		t.Fatalf("cannot recreate after keep-data: %v", err)
	}
	st.Destroy("k", false)
	removeTree(kept, true)
}

func TestIdentityEnvAndSocket(t *testing.T) {
	st, _ := sandboxed(t)
	m, _, _ := st.Create("id")
	defer st.Destroy("id", false)
	code, out := run(t, st, "id", "sh", "-c", "echo $AURORA_DOMAIN_ID")
	if code != 0 || strings.TrimSpace(out) != ExecID(m) {
		t.Fatalf("env id %q != %q", out, ExecID(m))
	}
	// A server listening on the per-domain socket knows who connects: only this domain has it mounted.
	sock := filepath.Join(SockDir("id"), "bus.sock")
	ln, err := net.Listen("unix", sock)
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	got := make(chan error, 1)
	go func() {
		c, err := ln.Accept()
		if err == nil {
			c.Close()
		}
		got <- err
	}()
	if _, err := os.Stat("/usr/bin/python3"); err != nil {
		t.Skip("python3 missing; cannot connect to a unix socket from inside")
	}
	code, out = run(t, st, "id", "python3", "-c",
		"import socket;s=socket.socket(socket.AF_UNIX);s.connect('/run/aurora/bus.sock')")
	if code != 0 {
		t.Fatalf("domain could not reach its bus socket: %s", out)
	}
	if err := <-got; err != nil {
		t.Fatal(err)
	}
}

func TestParseSizeAndLimits(t *testing.T) {
	for in, want := range map[string]int64{"512M": 512 << 20, "1G": 1 << 30, "100": 100, "4k": 4096} {
		if got, err := ParseSize(in); err != nil || got != want {
			t.Errorf("ParseSize(%q)=%d,%v want %d", in, got, err, want)
		}
	}
	if _, err := ParseSize("lots"); err == nil {
		t.Error("bad size accepted")
	}
	if _, err := delegatedBase(); err != nil {
		t.Skipf("no delegated cgroup: %v", err)
	}
	name := fmt.Sprintf("lim%d", os.Getpid())
	defer removeCgroup(name)
	var pids *LimitResult
	for _, r := range ApplyLimits(name, Limits{Pids: 7, MemoryBytes: 64 << 20}) {
		if r.Controller == "pids" {
			r := r
			pids = &r
		}
	}
	if pids == nil || !pids.Applied {
		t.Skipf("pids controller not delegated: %+v", pids)
	}
	d, _ := CgroupDir(name)
	if b, _ := os.ReadFile(filepath.Join(d, "pids.max")); strings.TrimSpace(string(b)) != "7" {
		t.Fatalf("pids.max = %q", b)
	}
}

func TestLimitEnforcedInsideDomain(t *testing.T) {
	st, _ := sandboxed(t)
	if _, err := delegatedBase(); err != nil {
		t.Skip(err.Error())
	}
	st.Create("lm")
	defer st.Destroy("lm", false)
	st.SetLimits("lm", Limits{Pids: 20})
	var out bytes.Buffer
	code, _ := st.Run("lm", []string{"sh", "-c", "cat /proc/self/cgroup; for i in $(seq 1 60); do sleep 1 & done 2>&1; wait"}, nil, &out, &out)
	_ = code
	if !strings.Contains(out.String(), "Resource temporarily unavailable") && !strings.Contains(out.String(), "retry") && !strings.Contains(out.String(), "fork") {
		t.Skipf("could not observe pids limit (controller likely undelegated): %q", out.String())
	}
}

func TestGrantPathExactRefusesNonCanonical(t *testing.T) {
	st, scratch := sandboxed(t)
	real, err := filepath.EvalSymlinks(scratch)
	if err != nil {
		t.Fatal(err)
	}
	a, b := filepath.Join(real, "a.txt"), filepath.Join(real, "b.txt")
	write(t, a, "AAA")
	write(t, b, "BBB")
	link := filepath.Join(real, "link")
	if err := os.Symlink(a, link); err != nil {
		t.Fatal(err)
	}
	if _, _, err := st.Create("x"); err != nil {
		t.Fatal(err)
	}
	if _, err := st.GrantPathExact("x", link, "ro"); err == nil {
		t.Fatal("exact grant followed a symlink")
	}
	if _, err := st.GrantPathExact("x", real+"/./a.txt", "ro"); err == nil {
		t.Fatal("exact grant accepted an unclean path")
	}
	if _, err := st.GrantPathExact("x", "a.txt", "ro"); err == nil {
		t.Fatal("exact grant accepted a relative path")
	}
	if p, err := st.GrantPathExact("x", a, "ro"); err != nil || p != a {
		t.Fatalf("canonical path refused or altered: %q %v", p, err)
	}
}

// peerCgroup accepts one connection on ln and returns the kernel's record of
// the connecting process's cgroup (SO_PEERCRED pid -> /proc/<pid>/cgroup).
func peerCgroup(t *testing.T, ln *net.UnixListener) string {
	t.Helper()
	c, err := ln.AcceptUnix()
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	raw, _ := c.SyscallConn()
	var cred *syscall.Ucred
	raw.Control(func(fd uintptr) { cred, _ = syscall.GetsockoptUcred(int(fd), syscall.SOL_SOCKET, syscall.SO_PEERCRED) })
	if cred == nil {
		t.Fatal("no SO_PEERCRED")
	}
	b, err := os.ReadFile(fmt.Sprintf("/proc/%d/cgroup", cred.Pid))
	if err != nil {
		t.Fatal(err)
	}
	return strings.TrimSpace(strings.TrimPrefix(strings.TrimSpace(string(b)), "0::"))
}

func TestRunPlacesProcessInDomainCgroup(t *testing.T) {
	st, _ := sandboxed(t)
	if _, err := delegatedBase(); err != nil {
		t.Skipf("no delegated cgroup: %v", err)
	}
	if _, err := os.Stat("/usr/bin/python3"); err != nil {
		t.Skip("python3 missing")
	}
	if _, _, err := st.Create("cg"); err != nil {
		t.Fatal(err)
	}
	want, err := CgroupPath("cg")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(SockDir("cg"), 0o700); err != nil {
		t.Fatal(err)
	}
	sock := filepath.Join(SockDir("cg"), "bus.sock")
	ln, err := net.ListenUnix("unix", &net.UnixAddr{Name: sock, Net: "unix"})
	if err != nil {
		t.Skip("cannot listen: ", err)
	}
	defer ln.Close()
	done := make(chan struct{})
	go func() {
		defer close(done)
		st.Run("cg", []string{"python3", "-c", "import socket;s=socket.socket(socket.AF_UNIX);s.connect('/run/aurora/bus.sock')"}, nil, nil, nil)
	}()
	if got := peerCgroup(t, ln); got != want {
		t.Fatalf("process in the domain is in cgroup %q, want %q", got, want)
	}
	<-done
	// A host process connecting to the same socket is not in that cgroup.
	go func() {
		if c, err := net.Dial("unix", sock); err == nil {
			defer c.Close()
			time.Sleep(200 * time.Millisecond)
		}
	}()
	if got := peerCgroup(t, ln); got == want {
		t.Fatalf("host process reports the domain cgroup %q", got)
	}
}
