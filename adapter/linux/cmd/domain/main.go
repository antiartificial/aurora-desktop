// Command domain is the Linux backend CLI for the kernel adapter (contract 3).
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"strings"

	"github.com/antiartificial/aurora/adapter/linux/internal/dom"
)

const usage = `usage: domain <command> [args]

  create <name>                         create a domain (btrfs subvolumes if available)
  app-config <name> <app-id>            mount persistent XDG_CONFIG_HOME for an opted-in app
  app-identity <name> <app-id>          bind the validated manifest identity without shared config
  run [--transient] <name> -- <cmd...> run a command inside the domain
  grant <name> <path> [--ro|--rw] [--exact]
                                        grant one file or directory (default --ro); --exact binds
                                        the path as given and refuses it unless already canonical
  grant <name> --net <host>             restrict proxy access to this host (and other listed hosts)
                                        (the domain keeps an empty network namespace; no wildcards, no ports)
  grant <name> --device <class>         grant a device: gpu (render node) or wayland (the compositor socket)
  revoke <name> --device <class>        remove a device grant
  revoke <name> <path>                  remove a path grant
  revoke <name> --net <host>            remove a net grant
  net-profile <name> list               show the app profile's observed-host blocks
  net-profile <name> block <host>       block a host for every window of the app
  net-profile <name> unblock <host>     remove a host block
  net-profile <name> clear              remove the app's optional block profile
  list                                  list domains
  show <name>                           grants, storage paths, limits, snapshots
  snapshot <name> [--tag t]             btrfs snapshot of data/config/cache
  rollback <name> <snapshot>            restore a snapshot
  limit <name> [--memory 512M] [--pids N] [--cpu PCT]   cgroup2 limits
  terminate <name>                     kill every process in the domain cgroup
  destroy <name> [--keep-data]          remove the domain
  exec-id <name>                        print the attested domain identity
  cgroup <name>                         print the domain's cgroup (as /proc/<pid>/cgroup shows it); the bus attests membership
  nsid <name>                           print the namespaces (type:inode) of the long-lived run; the bus attests them too
  uid <name>                            print the host uid (a subordinate uid) the domain's processes run as; the bus attests it
  drop <name> <path> [--ro|--rw]        mount one canonical file or directory into the RUNNING domain at
                                        /run/aurora/drops/<n>/<name> (read-only by default); prints one JSON line
  undrop <name> <n>                     unmount that drop and remove its placeholder
  drop <name> <path> [--ro|--rw]        mount one canonical file or directory into the RUNNING domain at
                                        /run/aurora/drops/<n>/<name> (read-only by default); prints one JSON line
  undrop <name> <n>                     unmount that drop and remove its placeholder
  sockpath <name>                       print the host path of the domain's bus socket

data dir: $AURORA_DOMAINS_DIR or ${XDG_DATA_HOME:-~/.local/share}/aurora/domains
`

func die(format string, a ...any) {
	fmt.Fprintf(os.Stderr, "domain: "+format+"\n", a...)
	os.Exit(1)
}

// parse lets flags appear before or after positional arguments.
func parse(fs *flag.FlagSet, args []string) []string {
	fs.SetOutput(os.Stderr)
	var pos []string
	for {
		if err := fs.Parse(args); err != nil {
			os.Exit(2)
		}
		if fs.NArg() == 0 {
			return pos
		}
		pos = append(pos, fs.Arg(0))
		args = fs.Args()[1:]
	}
}

func need(pos []string, n int, what string) {
	if len(pos) != n {
		die("expected %s", what)
	}
}

func main() {
	if len(os.Args) < 2 {
		fmt.Fprint(os.Stderr, usage)
		os.Exit(2)
	}
	cmd, args := os.Args[1], os.Args[2:]
	if cmd == dom.NetFwdCmd { // the in-domain relay (netfwd.go); never typed by a person
		os.Exit(dom.RunNetFwd(args))
	}
	if cmd == dom.DropCmd { // the in-namespace half of `drop` (dropmount.go); never typed by a person
		os.Exit(dom.RunDropHelper(os.Args[1:]))
	}
	st := dom.Store{Root: dom.DefaultRoot()}
	fs := flag.NewFlagSet(cmd, flag.ExitOnError)
	switch cmd {
	case "help", "-h", "--help":
		fmt.Print(usage)
	case "create":
		pos := parse(fs, args)
		need(pos, 1, "create <name>")
		m, note, err := st.Create(pos[0])
		if err != nil {
			die("%v", err)
		}
		fmt.Printf("created domain %s (id %s)\n  path: %s\n  %s\n", m.Name, m.ID, st.Dir(m.Name), note)
	case "run":
		transient := false
		if len(args) > 0 && args[0] == "--transient" {
			transient = true
			args = args[1:]
		}
		if len(args) < 3 || args[1] != "--" {
			die("usage: domain run [--transient] <name> -- <command...>")
		}
		var code int
		var err error
		if transient {
			code, err = st.RunTransient(args[0], args[2:], os.Stdin, os.Stdout, os.Stderr)
		} else {
			code, err = st.Run(args[0], args[2:], os.Stdin, os.Stdout, os.Stderr)
		}
		if err != nil {
			die("%v", err)
		}
		os.Exit(code)
	case "app-config":
		pos := parse(fs, args)
		need(pos, 2, "app-config <name> <app-id>")
		if err := st.UseAppConfig(pos[0], pos[1]); err != nil {
			die("%v", err)
		}
	case "app-identity":
		pos := parse(fs, args)
		need(pos, 2, "app-identity <name> <app-id>")
		if err := st.BindAppIdentity(pos[0], pos[1]); err != nil {
			die("%v", err)
		}
	case "grant":
		ro, rw := fs.Bool("ro", false, "read-only (default)"), fs.Bool("rw", false, "read-write")
		net := fs.String("net", "", "network host to grant")
		device := fs.String("device", "", "device class to grant: gpu or wayland")
		exact := fs.Bool("exact", false, "path is already canonical: bind it as given, refuse if it is not")
		pos := parse(fs, args)
		if *net != "" {
			need(pos, 1, "grant <name> --net <host>")
			if err := st.GrantNet(pos[0], *net); err != nil {
				die("%v", err)
			}
			fmt.Printf("granted net %s to %s\n  restricted mode is active: the domain has no direct network, and the proxy allows only listed hosts.\n  Raw sockets and unlisted names get nothing (decision 0015).\n", *net, pos[0])
			return
		}
		if *device != "" {
			need(pos, 1, "grant <name> --device <class>")
			if err := st.GrantDevice(pos[0], *device); err != nil {
				die("%v", err)
			}
			fmt.Printf("granted device %s to %s\n", *device, pos[0])
			return
		}
		need(pos, 2, "grant <name> <path>")
		if *ro && *rw {
			die("--ro and --rw are exclusive")
		}
		mode := "ro"
		if *rw {
			mode = "rw"
		}
		grant := st.GrantPath
		if *exact {
			grant = st.GrantPathExact
		}
		p, err := grant(pos[0], pos[1], mode)
		if err != nil {
			die("%v", err)
		}
		fmt.Printf("granted %s (%s) to %s\n", p, mode, pos[0])
	case "drop":
		ro, rw := fs.Bool("ro", false, "read-only (default)"), fs.Bool("rw", false, "read-write")
		pos := parse(fs, args)
		need(pos, 2, "drop <name> <path> [--ro|--rw]")
		if *ro && *rw {
			die("--ro and --rw are exclusive")
		}
		mode := "ro"
		if *rw {
			mode = "rw"
		}
		m, err := st.MountDrop(pos[0], pos[1], mode)
		if err != nil {
			die("%v", err)
		}
		b, _ := json.Marshal(map[string]any{"id": m.ID, "host": m.Host, "guest": m.Guest, "mode": m.Mode, "dir": m.Dir})
		fmt.Println(string(b))
	case "undrop":
		pos := parse(fs, args)
		need(pos, 2, "undrop <name> <n>")
		if err := st.UnmountDrop(pos[0], pos[1]); err != nil {
			die("%v", err)
		}
	case "revoke":
		net := fs.Bool("net", false, "target is a net host")
		device := fs.Bool("device", false, "target is a device class")
		pos := parse(fs, args)
		if *device {
			need(pos, 2, "revoke <name> --device <class>")
			if err := st.RevokeDevice(pos[0], pos[1]); err != nil {
				die("%v", err)
			}
			fmt.Printf("revoked device %s from %s\n", pos[1], pos[0])
			return
		}
		need(pos, 2, "revoke <name> <path>  |  revoke <name> --net <host>")
		if err := st.Revoke(pos[0], pos[1], *net); err != nil {
			die("%v", err)
		}
		fmt.Printf("revoked %s from %s\n", pos[1], pos[0])
	case "list":
		ms, err := st.List()
		if err != nil {
			die("%v", err)
		}
		for _, m := range ms {
			fmt.Printf("%-20s %s  grants=%d  storage=%s\n", m.Name, m.ID, len(m.Grants), storage(m))
		}
		if len(ms) == 0 {
			fmt.Println("(no domains)")
		}
	case "show":
		pos := parse(fs, args)
		need(pos, 1, "show <name>")
		show(st, pos[0])
	case "net-profile":
		pos := parse(fs, args)
		if len(pos) < 2 || len(pos) > 3 {
			die("expected net-profile <domain> list|block <host>|unblock <host>|clear")
		}
		m, err := st.Load(pos[0])
		if err != nil {
			die("%v", err)
		}
		if m.AppID == "" {
			die("domain %q has no manifest-bound app identity; launch it through controllerd first", m.Name)
		}
		switch pos[1] {
		case "list":
			if len(pos) != 2 {
				die("net-profile <domain> list takes no host")
			}
			profile, err := st.LoadNetProfile(m.AppID)
			if err != nil {
				die("%v", err)
			}
			fmt.Printf("app: %s\n", m.AppID)
			if profile == nil || len(profile.Blocked) == 0 {
				fmt.Println("blocked hosts: (none; no app block profile)")
				return
			}
			fmt.Println("blocked hosts:")
			for _, host := range profile.Blocked {
				fmt.Printf("  %s\n", host)
			}
		case "block":
			need(pos, 3, "net-profile <domain> block <host>")
			if err := st.BlockNet(m.Name, pos[2]); err != nil {
				die("%v", err)
			}
			fmt.Printf("blocked %s for app %s (applies to running windows on their next request)\n", pos[2], m.AppID)
		case "unblock":
			need(pos, 3, "net-profile <domain> unblock <host>")
			if err := st.UnblockNet(m.Name, pos[2]); err != nil {
				die("%v", err)
			}
			fmt.Printf("unblocked %s for app %s\n", pos[2], m.AppID)
		case "clear":
			need(pos, 2, "net-profile <domain> clear")
			if err := st.ClearNetProfile(m.Name); err != nil {
				die("%v", err)
			}
			fmt.Printf("cleared network profile for app %s\n", m.AppID)
		default:
			die("unknown net-profile action %q", pos[1])
		}
	case "snapshot":
		tag := fs.String("tag", "", "snapshot tag")
		pos := parse(fs, args)
		need(pos, 1, "snapshot <name> [--tag t]")
		t, err := st.Snapshot(pos[0], *tag)
		if err != nil {
			die("%v", err)
		}
		fmt.Printf("snapshot %s of %s created\n", t, pos[0])
	case "rollback":
		pos := parse(fs, args)
		need(pos, 2, "rollback <name> <snapshot>")
		if err := st.Rollback(pos[0], pos[1]); err != nil {
			die("%v", err)
		}
		fmt.Printf("rolled %s back to snapshot %s\n", pos[0], pos[1])
	case "limit":
		mem := fs.String("memory", "", "memory limit, e.g. 512M")
		pids := fs.Int("pids", -1, "max processes")
		cpu := fs.Int("cpu", -1, "CPU percent of one core")
		pos := parse(fs, args)
		need(pos, 1, "limit <name> [--memory 512M] [--pids N] [--cpu PCT]")
		limit(st, pos[0], *mem, *pids, *cpu)
	case "destroy":
		keep := fs.Bool("keep-data", false, "keep the data (renamed) instead of deleting")
		pos := parse(fs, args)
		need(pos, 1, "destroy <name> [--keep-data]")
		kept, err := st.Destroy(pos[0], *keep)
		if err != nil {
			die("%v", err)
		}
		if kept != "" {
			fmt.Printf("destroyed %s; data kept at %s\n", pos[0], kept)
		} else {
			fmt.Printf("destroyed %s\n", pos[0])
		}
	case "terminate":
		pos := parse(fs, args)
		need(pos, 1, "terminate <name>")
		if _, err := st.Load(pos[0]); err != nil {
			die("%v", err)
		}
		if err := dom.KillCgroup(pos[0]); err != nil {
			die("%v", err)
		}
		fmt.Printf("terminated processes in %s\n", pos[0])
	case "exec-id":
		pos := parse(fs, args)
		need(pos, 1, "exec-id <name>")
		m, err := st.Load(pos[0])
		if err != nil {
			die("%v", err)
		}
		fmt.Println(dom.ExecID(m))
	case "cgroup":
		pos := parse(fs, args)
		need(pos, 1, "cgroup <name>")
		if _, err := st.Load(pos[0]); err != nil {
			die("%v", err)
		}
		p, err := dom.CgroupPath(pos[0])
		if err != nil {
			die("no attestable cgroup on this host: %v", err)
		}
		fmt.Println(p)
	case "nsid":
		pos := parse(fs, args)
		need(pos, 1, "nsid <name>")
		ids, err := st.NSID(pos[0])
		if err != nil {
			die("%v", err)
		}
		fmt.Println(strings.Join(ids, "\n"))
	case "uid":
		pos := parse(fs, args)
		need(pos, 1, "uid <name>")
		u, err := st.UID(pos[0])
		if err != nil {
			die("%v", err)
		}
		fmt.Println(u)
	case "sockpath":
		pos := parse(fs, args)
		need(pos, 1, "sockpath <name>")
		if _, err := st.Load(pos[0]); err != nil {
			die("%v", err)
		}
		fmt.Println(dom.SockDir(pos[0]) + "/bus.sock")
	default:
		fmt.Fprint(os.Stderr, usage)
		os.Exit(2)
	}
}

func storage(m *dom.Meta) string {
	if m.Subvolumes {
		return "btrfs"
	}
	return "plain"
}

func show(st dom.Store, name string) {
	m, err := st.Load(name)
	if err != nil {
		die("%v", err)
	}
	fmt.Printf("name:      %s\nid:        %s\nexec-id:   %s\ncreated:   %s\nstorage:   %s\n", m.Name, m.ID, dom.ExecID(m), m.Created.Format("2006-01-02 15:04:05Z"), storage(m))
	if m.AppID != "" {
		fmt.Printf("app id:    %s\n", m.AppID)
	}
	if dom.IsNetRestricted(m) {
		fmt.Println("network:   restricted (explicit host allowlist; an empty list denies all)")
	} else {
		fmt.Println("network:   permissive (through the observable host proxy)")
	}
	if m.AppID != "" {
		profile, err := st.LoadNetProfile(m.AppID)
		if err != nil {
			die("cannot read network profile: %v", err)
		}
		if profile != nil {
			fmt.Printf("network profile: %s (%d blocked hosts)\n", m.AppID, len(profile.Blocked))
		}
	}
	for _, sd := range dom.Subdirs {
		fmt.Printf("  %-7s  %s\n", sd, st.Dir(name)+"/"+sd)
	}
	if m.UID != 0 {
		fmt.Printf("uid:       %d (gid %d)\n", m.UID, m.GID)
	}
	fmt.Printf("bus socket: %s/bus.sock\ngrants:\n", dom.SockDir(name))
	for _, g := range m.Grants {
		if g.Kind == "net" {
			fmt.Printf("  net   %s (by name, via the proxy)\n", g.Host)
		} else if g.Kind == "device" {
			fmt.Printf("  device %s\n", g.Device)
		} else {
			fmt.Printf("  path  %s (%s)\n", g.Path, g.Mode)
		}
	}
	if len(m.Grants) == 0 {
		fmt.Println("  (none)")
	}
	l := m.Limits
	fmt.Printf("limits:    memory=%s pids=%s cpu=%s\n", orMax(l.MemoryBytes > 0, fmt.Sprintf("%d bytes", l.MemoryBytes)),
		orMax(l.Pids > 0, fmt.Sprint(l.Pids)), orMax(l.CPUPercent > 0, fmt.Sprintf("%d%%", l.CPUPercent)))
	fmt.Printf("snapshots: %s\n", strings.Join(append(st.Snapshots(name), ""), " "))
}

func orMax(set bool, s string) string {
	if set {
		return s
	}
	return "unlimited"
}

func limit(st dom.Store, name, mem string, pids, cpu int) {
	m, err := st.Load(name)
	if err != nil {
		die("%v", err)
	}
	l := m.Limits
	if mem != "" {
		if l.MemoryBytes, err = dom.ParseSize(mem); err != nil {
			die("bad --memory %q", mem)
		}
	}
	if pids >= 0 {
		l.Pids = pids
	}
	if cpu >= 0 {
		l.CPUPercent = cpu
	}
	if err := st.SetLimits(name, l); err != nil {
		die("%v", err)
	}
	fmt.Printf("recorded limits for %s: memory=%d bytes pids=%d cpu=%d%% (0 = unlimited)\n", name, l.MemoryBytes, l.Pids, l.CPUPercent)
	bad := 0
	for _, r := range dom.ApplyLimits(name, l) {
		if r.Applied {
			fmt.Printf("  ENFORCED   %-6s %s\n", r.Controller, r.Detail)
		} else {
			bad++
			fmt.Printf("  NOT ENFORCED %-6s %s\n", r.Controller, r.Detail)
		}
	}
	if bad > 0 {
		fmt.Println("some limits are recorded but this host does not let an unprivileged user enforce them")
		os.Exit(3)
	}
}
