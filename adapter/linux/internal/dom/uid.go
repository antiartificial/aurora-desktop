package dom

import (
	"bufio"
	"bytes"
	"errors"
	"fmt"
	"hash/fnv"
	"os"
	"os/exec"
	"os/user"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// Per-domain host uids. A domain's processes run under their own SUBORDINATE
// uid (from the invoking user's /etc/subuid range), so SO_PEERCRED on the bus
// socket reports it, and no domain shares a uid with the host user or another
// domain. The user namespace is made by util-linux `unshare`, which calls
// newuidmap/newgidmap (setuid helpers) to install a map of two ranges:
//
//	inside 0        -> the real uid   (the files the domain may touch are mapped, see sandbox.go)
//	inside 1..N     -> subuid start..start+N-1
//
// The payload is then setuid to inside uid 1+off, i.e. host uid start+off.

// SubRange is a [Start, Start+Count) subordinate id range.
type SubRange struct{ Start, Count uint32 }

// subRange reads the first range of the invoking user from a subuid/subgid file.
func subRange(file string) (SubRange, error) {
	f, err := os.Open(file)
	if err != nil {
		return SubRange{}, err
	}
	defer f.Close()
	names := []string{strconv.Itoa(os.Getuid())}
	if u, err := user.Current(); err == nil {
		names = append(names, u.Username)
	}
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		p := strings.Split(strings.TrimSpace(sc.Text()), ":")
		if len(p) != 3 {
			continue
		}
		for _, n := range names {
			if p[0] == n {
				st, e1 := strconv.ParseUint(p[1], 10, 32)
				ct, e2 := strconv.ParseUint(p[2], 10, 32)
				if e1 == nil && e2 == nil && ct >= 2 {
					return SubRange{uint32(st), uint32(ct)}, nil
				}
			}
		}
	}
	return SubRange{}, fmt.Errorf("no usable range for uid %d in %s", os.Getuid(), file)
}

var errNoSubIDs = errors.New("per-domain uids unavailable")

// subTools checks everything the user-namespace path needs.
func subTools() error {
	for _, t := range []string{"unshare", "newuidmap", "newgidmap", "setpriv"} {
		if _, err := exec.LookPath(t); err != nil {
			return fmt.Errorf("%w: %s not found", errNoSubIDs, t)
		}
	}
	return nil
}

// AssignUID gives m a host uid/gid if it has none (or its recorded one has
// left the user's subuid range). The choice is deterministic: offset
// fnv32a(name) mod range, then linear probing past ids other domains hold; the
// result is recorded in domain.json and never changes while it stays valid.
func (s Store) AssignUID(m *Meta) error {
	ur, err := subRange("/etc/subuid")
	if err != nil {
		return fmt.Errorf("%w: %v", errNoSubIDs, err)
	}
	gr, err := subRange("/etc/subgid")
	if err != nil {
		return fmt.Errorf("%w: %v", errNoSubIDs, err)
	}
	n := ur.Count
	if gr.Count < n {
		n = gr.Count
	}
	if m.UID >= ur.Start && m.UID-ur.Start < n && m.GID == gr.Start+(m.UID-ur.Start) {
		return nil
	}
	unlock, err := s.lock()
	if err != nil {
		return err
	}
	defer unlock()
	taken := map[uint32]bool{}
	ms, _ := s.List()
	for _, o := range ms {
		if o.Name != m.Name && o.UID != 0 {
			taken[o.UID] = true
		}
	}
	h := fnv.New32a()
	h.Write([]byte(m.Name))
	off := h.Sum32() % n
	for i := uint32(0); i < n; i++ {
		if c := ur.Start + (off+i)%n; !taken[c] {
			m.UID, m.GID = c, gr.Start+(off+i)%n
			return s.Save(m)
		}
	}
	return fmt.Errorf("%w: all %d ids in use", errNoSubIDs, n)
}

// UID returns the domain's host uid, assigning one if needed.
func (s Store) UID(name string) (uint32, error) {
	m, err := s.Load(name)
	if err != nil {
		return 0, err
	}
	if err := s.AssignUID(m); err != nil {
		return 0, err
	}
	return m.UID, nil
}

func (s Store) lock() (func(), error) {
	f, err := os.OpenFile(s.Root+"/.uid.lock", os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX); err != nil {
		f.Close()
		return nil, err
	}
	return func() { f.Close() }, nil
}

// usernsGate installs the UID/GID maps from the parent process. Older util-linux
// releases lack the --map-users option, so mapping is deliberately done through
// the stable newuidmap/newgidmap helpers instead of util-linux command syntax.
type usernsGate struct {
	uidRange, gidRange SubRange
}

func usernsCommand(argv []string) ([]string, *usernsGate, error) {
	ur, err := subRange("/etc/subuid")
	if err != nil {
		return nil, nil, err
	}
	gr, err := subRange("/etc/subgid")
	if err != nil {
		return nil, nil, err
	}
	// Stop before exec so the parent can discover this direct child through
	// /proc/<unshare-pid>/task/<unshare-pid>/children and install its maps. No
	// extra descriptors are introduced: bwrap's info/block fds remain 3 and 4.
	script := `kill -STOP "$$"; exec "$@"`
	wrapped := []string{"unshare", "--user", "--fork", "--kill-child", "--", "/bin/sh", "-c", script, "aurora-userns"}
	wrapped = append(wrapped, argv...)
	return wrapped, &usernsGate{uidRange: ur, gidRange: gr}, nil
}

func (g *usernsGate) mapChild(parentPID int) (int, error) {
	deadline := time.Now().Add(5 * time.Second)
	childPath := fmt.Sprintf("/proc/%d/task/%d/children", parentPID, parentPID)
	parentNS, err := os.Stat(fmt.Sprintf("/proc/%d/ns/user", parentPID))
	if err != nil {
		return 0, fmt.Errorf("inspect unshare user namespace: %w", err)
	}
	parentInode := parentNS.Sys().(*syscall.Stat_t).Ino
	var pid int
	for time.Now().Before(deadline) {
		if b, err := os.ReadFile(childPath); err == nil {
			for _, field := range strings.Fields(string(b)) {
				child, err := strconv.Atoi(field)
				if err != nil || child <= 0 {
					continue
				}
				state, err := os.ReadFile(fmt.Sprintf("/proc/%d/status", child))
				if err != nil {
					continue
				}
				childNS, err := os.Stat(fmt.Sprintf("/proc/%d/ns/user", child))
				if err != nil || childNS.Sys().(*syscall.Stat_t).Ino == parentInode {
					continue
				}
				for _, line := range strings.Split(string(state), "\n") {
					fields := strings.Fields(line)
					if len(fields) >= 2 && fields[0] == "State:" && fields[1] == "T" {
						pid = child
						goto stopped
					}
				}
			}
		}
		time.Sleep(time.Millisecond)
	}
	return 0, fmt.Errorf("user namespace child of %d did not stop for mapping", parentPID)

stopped:
	uidArgs := []string{strconv.Itoa(pid), "0", strconv.Itoa(os.Getuid()), "1", "1", strconv.FormatUint(uint64(g.uidRange.Start), 10), strconv.FormatUint(uint64(g.uidRange.Count), 10)}
	if out, err := exec.Command("newuidmap", uidArgs...).CombinedOutput(); err != nil {
		return pid, fmt.Errorf("newuidmap for child %d: %v: %s", pid, err, strings.TrimSpace(string(out)))
	}
	gidArgs := []string{strconv.Itoa(pid), "0", strconv.Itoa(os.Getgid()), "1", "1", strconv.FormatUint(uint64(g.gidRange.Start), 10), strconv.FormatUint(uint64(g.gidRange.Count), 10)}
	if out, err := exec.Command("newgidmap", gidArgs...).CombinedOutput(); err != nil {
		return pid, fmt.Errorf("newgidmap for child %d: %v: %s", pid, err, strings.TrimSpace(string(out)))
	}
	// newgidmap is the setuid mapping authority; leave setgroups available so
	// setpriv can clear inherited supplementary groups before dropping caps.
	return pid, nil
}

func startMapped(cmd *exec.Cmd, gate *usernsGate) error {
	if err := cmd.Start(); err != nil {
		return err
	}
	pid, err := gate.mapChild(cmd.Process.Pid)
	if err != nil {
		if pid > 0 {
			_ = syscall.Kill(pid, syscall.SIGKILL)
		}
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		return err
	}
	if err := syscall.Kill(pid, syscall.SIGCONT); err != nil {
		_ = syscall.Kill(pid, syscall.SIGKILL)
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		return fmt.Errorf("resume mapped user namespace child %d: %w", pid, err)
	}
	return nil
}

// innerIDs are the domain's ids inside the namespace.
func innerIDs(m *Meta) (uid, gid uint32, err error) {
	ur, err := subRange("/etc/subuid")
	if err != nil {
		return 0, 0, err
	}
	gr, err := subRange("/etc/subgid")
	if err != nil {
		return 0, 0, err
	}
	return 1 + m.UID - ur.Start, 1 + m.GID - gr.Start, nil
}

// privDrop is the setpriv invocation that turns namespace root into the
// domain's uid, keeping ONLY CAP_DAC_OVERRIDE and CAP_FOWNER (see sandbox.go).
func privDrop(m *Meta) ([]string, error) {
	u, g, err := innerIDs(m)
	if err != nil {
		return nil, err
	}
	return []string{"setpriv", "--reuid", strconv.Itoa(int(u)), "--regid", strconv.Itoa(int(g)), "--clear-groups",
		"--bounding-set=-all,+dac_override,+fowner", "--inh-caps=-all,+dac_override,+fowner",
		"--ambient-caps=+dac_override,+fowner", "--no-new-privs", "--"}, nil
}

// rmInUserns deletes path as namespace root: it can remove files the domain
// created (owned by its subuid), which the host user cannot.
func rmInUserns(path string) error {
	if subTools() != nil {
		return errNoSubIDs
	}
	wrapped, gate, err := usernsCommand([]string{"rm", "-rf", "--", path})
	if err != nil {
		return err
	}
	var out bytes.Buffer
	cmd := exec.Command(wrapped[0], wrapped[1:]...)
	cmd.Env = []string{"PATH=/usr/bin:/bin"}
	cmd.Stdout, cmd.Stderr = &out, &out
	if err := startMapped(cmd, gate); err != nil {
		return fmt.Errorf("remove %s in user namespace: %v: %s", path, err, strings.TrimSpace(out.String()))
	}
	if err := cmd.Wait(); err != nil {
		return fmt.Errorf("remove %s in user namespace: %v: %s", path, err, strings.TrimSpace(out.String()))
	}
	return nil
}
