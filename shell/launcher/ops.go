package launcher

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"path/filepath"
	"strings"
)

// RegistryCaller is the optional half of a Backend that can call operator
// registry.* verbs directly (cancel, tx, agent, declassify, export).
type RegistryCaller interface {
	Call(ctx context.Context, verb string, req, resp any) error
}

var _ RegistryCaller = (*busBackend)(nil)

func openRegistryCaller(env *Env, c common) (RegistryCaller, func() error, error) {
	be := env.Backend(c.socket, c.timeout)
	rc, ok := be.(RegistryCaller)
	if !ok {
		_ = be.Close()
		return nil, nil, errors.New("this backend does not support operator registry calls")
	}
	return rc, be.Close, nil
}

func writeJSON(w io.Writer, v any) {
	enc := json.NewEncoder(w)
	enc.SetIndent("", "  ")
	_ = enc.Encode(v)
}

// ---- Wire shapes matching controller/internal/invoke & service ----

type CancelRequest struct {
	RequestID string `json:"request_id"`
}

type CancelResult struct {
	OK              bool   `json:"ok"`
	RequestID       string `json:"request_id"`
	App             string `json:"app"`
	Verb            string `json:"verb"`
	Domain          string `json:"domain,omitempty"`
	Effect          string `json:"effect"`
	State           string `json:"state"`
	ElapsedMS       int64  `json:"elapsed_ms"`
	Clean           bool   `json:"clean"`
	CancelSemantics string `json:"cancel_semantics"`
	Committed       string `json:"committed,omitempty"`
	Note            string `json:"note"`
}

type TxBeginRequest struct {
	BaseDir string `json:"base_dir"`
	Domain  string `json:"domain,omitempty"`
	Label   string `json:"label,omitempty"`
}

type TxBeginResult struct {
	OK          bool   `json:"ok"`
	TxID        string `json:"tx_id"`
	BaseDir     string `json:"base_dir"`
	SnapshotDir string `json:"snapshot_dir"`
	Domain      string `json:"domain,omitempty"`
	Label       string `json:"label,omitempty"`
	State       string `json:"state"`
	CreatedAt   string `json:"created_at"`
}

type TxIDRequest struct {
	TxID string `json:"tx_id"`
}

type TxDiffSummary struct {
	Added    int `json:"added"`
	Modified int `json:"modified"`
	Deleted  int `json:"deleted"`
	Total    int `json:"total"`
}

type TxProvenance struct {
	File           string          `json:"file,omitempty"`
	App            string          `json:"app,omitempty"`
	Domain         string          `json:"domain,omitempty"`
	DomainAttested bool            `json:"domain_attested,omitempty"`
	Verb           string          `json:"verb,omitempty"`
	Inputs         []string        `json:"inputs,omitempty"`
	Args           json.RawMessage `json:"args,omitempty"`
	Isolated       bool            `json:"isolated,omitempty"`
	Committed      string          `json:"committed,omitempty"`
	Grants         json.RawMessage `json:"grants,omitempty"`
	Approval       json.RawMessage `json:"approval,omitempty"`
	CapEpoch       string          `json:"cap_epoch,omitempty"`
	CapNote        string          `json:"cap_note,omitempty"`
	Reported       json.RawMessage `json:"reported,omitempty"`
	Taint          []string        `json:"taint,omitempty"`
	TS             string          `json:"ts,omitempty"`
}

type TxFileChange struct {
	Path       string        `json:"path"`
	Kind       string        `json:"kind"`
	SHA256     string        `json:"sha256,omitempty"`
	OldSHA256  string        `json:"old_sha256,omitempty"`
	Size       int64         `json:"size"`
	OldSize    int64         `json:"old_size,omitempty"`
	Provenance *TxProvenance `json:"provenance,omitempty"`
	Taint      []string      `json:"taint,omitempty"`
}

type TxDiffResult struct {
	OK          bool           `json:"ok"`
	TxID        string         `json:"tx_id"`
	BaseDir     string         `json:"base_dir"`
	SnapshotDir string         `json:"snapshot_dir"`
	Domain      string         `json:"domain,omitempty"`
	Label       string         `json:"label,omitempty"`
	State       string         `json:"state"`
	Changes     []TxFileChange `json:"changes"`
	Summary     TxDiffSummary  `json:"summary"`
}

type TxCommitResult struct {
	OK          bool           `json:"ok"`
	TxID        string         `json:"tx_id"`
	BaseDir     string         `json:"base_dir"`
	Domain      string         `json:"domain,omitempty"`
	Label       string         `json:"label,omitempty"`
	State       string         `json:"state"`
	Changes     []TxFileChange `json:"changes"`
	Summary     TxDiffSummary  `json:"summary"`
	CommittedAt string         `json:"committed_at"`
}

type TxDiscardResult struct {
	OK          bool   `json:"ok"`
	TxID        string `json:"tx_id"`
	BaseDir     string `json:"base_dir"`
	Domain      string `json:"domain,omitempty"`
	Label       string `json:"label,omitempty"`
	State       string `json:"state"`
	DiscardedAt string `json:"discarded_at"`
}

type AgentRootGrant struct {
	Path string `json:"path"`
	Mode string `json:"mode,omitempty"`
}

type AgentSpawnRequest struct {
	Slug       string           `json:"slug,omitempty"`
	Roots      []AgentRootGrant `json:"roots,omitempty"`
	Verbs      []string         `json:"verbs,omitempty"`
	UIServices []string         `json:"ui_services,omitempty"`
	TTLSeconds int              `json:"ttl_seconds,omitempty"`
}

type AgentStopRequest struct {
	Domain   string `json:"domain,omitempty"`
	Identity string `json:"identity,omitempty"`
}

type AgentCap struct {
	ID       string `json:"id,omitempty"`
	Resource string `json:"resource"`
	Rights   string `json:"rights"`
	Holder   string `json:"holder"`
	Access   string `json:"access,omitempty"`
}

type AgentDomainInfo struct {
	OK         bool             `json:"ok,omitempty"`
	Domain     string           `json:"domain"`
	Identity   string           `json:"identity"`
	Attested   bool             `json:"attested"`
	Slug       string           `json:"slug"`
	Roots      []AgentRootGrant `json:"roots,omitempty"`
	Verbs      []string         `json:"verbs,omitempty"`
	UIServices []string         `json:"ui_services,omitempty"`
	Handles    []AgentCap       `json:"handles"`
	CreatedAt  string           `json:"created_at"`
}

type AgentListResult struct {
	OK      bool              `json:"ok"`
	Domains []AgentDomainInfo `json:"domains"`
}

type AgentStopResult struct {
	OK          bool     `json:"ok"`
	Domain      string   `json:"domain"`
	Identity    string   `json:"identity"`
	RevokedCaps []string `json:"revoked_caps"`
	StoppedAt   string   `json:"stopped_at"`
}

type DeclassifyRequest struct {
	Path   string   `json:"path"`
	Labels []string `json:"labels"`
	Reason string   `json:"reason"`
}

type DeclassifyResult struct {
	OK        bool     `json:"ok"`
	Caller    string   `json:"caller"`
	Path      string   `json:"path"`
	Labels    []string `json:"labels"`
	Remaining []string `json:"remaining,omitempty"`
	Reason    string   `json:"reason"`
	TS        string   `json:"ts"`
}

type ExportRequest struct {
	Domain string `json:"domain"`
	App    string `json:"app,omitempty"`
	Path   string `json:"path,omitempty"`
	Mode   string `json:"mode,omitempty"`
}

type ExportResult struct {
	OK            bool   `json:"ok"`
	App           string `json:"app"`
	Domain        string `json:"domain"`
	Verb          string `json:"verb"`
	Effect        string `json:"effect"`
	ExportID      string `json:"export_id"`
	StagedPath    string `json:"staged_path"`
	SourceObject  string `json:"source_object"`
	DerivedRights string `json:"derived_rights"`
	Access        string `json:"access"`
	TTLSeconds    int    `json:"ttl_seconds"`
	Cap           string `json:"cap,omitempty"`
}

// ---- aurora cancel ----

func cmdCancel(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "cancel", "cancel <request-id> [--json]", &c)
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 || strings.TrimSpace(pos[0]) == "" {
		fmt.Fprintln(env.Err, "aurora cancel: need exactly one request-id")
		return 2
	}
	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	var res CancelResult
	if err := rc.Call(context.Background(), "registry.cancel@v1", CancelRequest{RequestID: strings.TrimSpace(pos[0])}, &res); err != nil {
		return fail(env, err)
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	status := "CLEAN"
	if !res.Clean {
		status = "PARTIAL / NOT UNDONE"
	}
	fmt.Fprintf(env.Out, "Cancelled %s [%s]  %s %s (effect=%s, semantics=%s, elapsed=%dms)\n",
		short(res.RequestID), status, short(res.App), short(res.Verb),
		short(res.Effect), short(res.CancelSemantics), res.ElapsedMS)
	if res.Domain != "" {
		fmt.Fprintf(env.Out, "  domain:    %s\n", short(res.Domain))
	}
	if res.Committed != "" {
		fmt.Fprintf(env.Out, "  committed: %s\n", short(res.Committed))
	}
	if res.Note != "" {
		fmt.Fprintf(env.Out, "  note:      %s\n", short(res.Note))
	}
	return 0
}

// ---- aurora tx ----

const txUsage = `Usage:
  aurora tx begin <dir> [--domain DOMAIN] [--label LABEL] [--json]
  aurora tx diff <tx-id> [--json]
  aurora tx commit <tx-id> [--json]
  aurora tx discard <tx-id> [--json]
`

func cmdTx(env *Env, args []string) int {
	if len(args) == 0 {
		fmt.Fprint(env.Err, txUsage)
		return 2
	}
	sub, rest := args[0], args[1:]
	switch sub {
	case "-h", "--help", "help":
		fmt.Fprint(env.Out, txUsage)
		return 0
	case "begin":
		return cmdTxBegin(env, rest)
	case "diff":
		return cmdTxDiff(env, rest)
	case "commit":
		return cmdTxCommit(env, rest)
	case "discard":
		return cmdTxDiscard(env, rest)
	default:
		fmt.Fprintf(env.Err, "aurora tx: unknown subcommand %q\n\n%s", sub, txUsage)
		return 2
	}
}

func cmdTxBegin(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "tx begin", "tx begin <dir> [--domain DOMAIN] [--label LABEL] [--json]", &c)
	domain := fs.String("domain", "", "optional domain attributed to this transaction")
	label := fs.String("label", "", "optional human label for this transaction")
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 || strings.TrimSpace(pos[0]) == "" {
		fmt.Fprintln(env.Err, "aurora tx begin: need exactly one directory")
		return 2
	}
	absDir, err := filepath.Abs(pos[0])
	if err != nil {
		return fail(env, err)
	}
	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	req := TxBeginRequest{
		BaseDir: absDir,
		Domain:  strings.TrimSpace(*domain),
		Label:   strings.TrimSpace(*label),
	}
	var res TxBeginResult
	if err := rc.Call(context.Background(), "registry.tx.begin@v1", req, &res); err != nil {
		return fail(env, err)
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	fmt.Fprintf(env.Out, "Transaction %s (%s)\n", short(res.TxID), short(res.State))
	fmt.Fprintf(env.Out, "  base_dir:     %s\n", short(res.BaseDir))
	fmt.Fprintf(env.Out, "  snapshot_dir: %s\n", short(res.SnapshotDir))
	if res.Domain != "" {
		fmt.Fprintf(env.Out, "  domain:       %s\n", short(res.Domain))
	}
	if res.Label != "" {
		fmt.Fprintf(env.Out, "  label:        %s\n", short(res.Label))
	}
	if res.CreatedAt != "" {
		fmt.Fprintf(env.Out, "  created_at:   %s\n", short(res.CreatedAt))
	}
	return 0
}

func cmdTxDiff(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "tx diff", "tx diff <tx-id> [--json]", &c)
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 || strings.TrimSpace(pos[0]) == "" {
		fmt.Fprintln(env.Err, "aurora tx diff: need exactly one tx-id")
		return 2
	}
	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	var res TxDiffResult
	if err := rc.Call(context.Background(), "registry.tx.diff@v1", TxIDRequest{TxID: strings.TrimSpace(pos[0])}, &res); err != nil {
		return fail(env, err)
	}
	if res.Changes == nil {
		res.Changes = []TxFileChange{}
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	fmt.Fprintf(env.Out, "Transaction %s (%s)  +%d ~%d -%d (%d total)\n",
		short(res.TxID), short(res.State), res.Summary.Added, res.Summary.Modified, res.Summary.Deleted, res.Summary.Total)
	fmt.Fprintf(env.Out, "  base_dir:     %s\n", short(res.BaseDir))
	if res.SnapshotDir != "" {
		fmt.Fprintf(env.Out, "  snapshot_dir: %s\n", short(res.SnapshotDir))
	}
	if res.Domain != "" {
		fmt.Fprintf(env.Out, "  domain:       %s\n", short(res.Domain))
	}
	if res.Label != "" {
		fmt.Fprintf(env.Out, "  label:        %s\n", short(res.Label))
	}
	printTxChanges(env.Out, res.Changes)
	return 0
}

func cmdTxCommit(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "tx commit", "tx commit <tx-id> [--json]", &c)
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 || strings.TrimSpace(pos[0]) == "" {
		fmt.Fprintln(env.Err, "aurora tx commit: need exactly one tx-id")
		return 2
	}
	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	var res TxCommitResult
	if err := rc.Call(context.Background(), "registry.tx.commit@v1", TxIDRequest{TxID: strings.TrimSpace(pos[0])}, &res); err != nil {
		return fail(env, err)
	}
	if res.Changes == nil {
		res.Changes = []TxFileChange{}
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	fmt.Fprintf(env.Out, "Committed transaction %s (%s)  +%d ~%d -%d (%d total)\n",
		short(res.TxID), short(res.State), res.Summary.Added, res.Summary.Modified, res.Summary.Deleted, res.Summary.Total)
	fmt.Fprintf(env.Out, "  base_dir:     %s\n", short(res.BaseDir))
	if res.Domain != "" {
		fmt.Fprintf(env.Out, "  domain:       %s\n", short(res.Domain))
	}
	if res.Label != "" {
		fmt.Fprintf(env.Out, "  label:        %s\n", short(res.Label))
	}
	if res.CommittedAt != "" {
		fmt.Fprintf(env.Out, "  committed_at: %s\n", short(res.CommittedAt))
	}
	printTxChanges(env.Out, res.Changes)
	return 0
}

func cmdTxDiscard(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "tx discard", "tx discard <tx-id> [--json]", &c)
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 || strings.TrimSpace(pos[0]) == "" {
		fmt.Fprintln(env.Err, "aurora tx discard: need exactly one tx-id")
		return 2
	}
	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	var res TxDiscardResult
	if err := rc.Call(context.Background(), "registry.tx.discard@v1", TxIDRequest{TxID: strings.TrimSpace(pos[0])}, &res); err != nil {
		return fail(env, err)
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	fmt.Fprintf(env.Out, "Discarded transaction %s (%s)\n", short(res.TxID), short(res.State))
	fmt.Fprintf(env.Out, "  base_dir:     %s\n", short(res.BaseDir))
	if res.Domain != "" {
		fmt.Fprintf(env.Out, "  domain:       %s\n", short(res.Domain))
	}
	if res.Label != "" {
		fmt.Fprintf(env.Out, "  label:        %s\n", short(res.Label))
	}
	if res.DiscardedAt != "" {
		fmt.Fprintf(env.Out, "  discarded_at: %s\n", short(res.DiscardedAt))
	}
	return 0
}

func shortDigest(s string) string {
	s = clean(s)
	if len(s) > 12 {
		return s[:12]
	}
	return s
}

func printTxChanges(w io.Writer, changes []TxFileChange) {
	if len(changes) == 0 {
		fmt.Fprintln(w, "  (no changes)")
		return
	}
	for _, ch := range changes {
		sym := "?"
		var meta []string
		switch ch.Kind {
		case "added":
			sym = "+"
			meta = append(meta, "added", fmt.Sprintf("%d B", ch.Size))
		case "modified":
			sym = "~"
			meta = append(meta, "modified", fmt.Sprintf("%d -> %d B", ch.OldSize, ch.Size))
		case "deleted":
			sym = "-"
			sz := ch.OldSize
			if sz == 0 {
				sz = ch.Size
			}
			meta = append(meta, "deleted", fmt.Sprintf("%d B", sz))
		default:
			meta = append(meta, short(ch.Kind), fmt.Sprintf("%d B", ch.Size))
		}
		if ch.SHA256 != "" {
			meta = append(meta, "sha256="+shortDigest(ch.SHA256))
		} else if ch.OldSHA256 != "" {
			meta = append(meta, "old_sha256="+shortDigest(ch.OldSHA256))
		}
		fmt.Fprintf(w, "  %s %s  (%s)\n", sym, short(ch.Path), strings.Join(meta, ", "))
		if p := ch.Provenance; p != nil {
			var parts []string
			if p.App != "" || p.Verb != "" {
				parts = append(parts, strings.TrimSpace(short(p.App)+" "+short(p.Verb)))
			}
			if p.Domain != "" {
				parts = append(parts, "domain="+short(p.Domain))
			}
			if p.Committed != "" {
				parts = append(parts, "committed="+short(p.Committed))
			}
			if len(p.Inputs) > 0 {
				var ins []string
				for _, in := range p.Inputs {
					ins = append(ins, short(in))
				}
				parts = append(parts, "inputs="+strings.Join(ins, ","))
			}
			if p.TS != "" {
				parts = append(parts, "ts="+short(p.TS))
			}
			if len(parts) > 0 {
				fmt.Fprintf(w, "      provenance: %s\n", strings.Join(parts, "  "))
			}
		}
		taints := ch.Taint
		if len(taints) == 0 && ch.Provenance != nil {
			taints = ch.Provenance.Taint
		}
		if len(taints) > 0 {
			cleaned := make([]string, len(taints))
			for i, t := range taints {
				cleaned[i] = short(t)
			}
			fmt.Fprintf(w, "      taint: %s\n", strings.Join(cleaned, ", "))
		}
	}
}

// ---- aurora agent ----

const agentUsage = `Usage:
  aurora agent spawn <name> [--root mode:path]... [--verb app/verb]... [--ui ui.slug]... [--ttl SECONDS] [--json]
  aurora agent list [--json]
  aurora agent stop <domain> [--identity IDENTITY] [--json]
`

func cmdAgent(env *Env, args []string) int {
	if len(args) == 0 {
		fmt.Fprint(env.Err, agentUsage)
		return 2
	}
	sub, rest := args[0], args[1:]
	switch sub {
	case "-h", "--help", "help":
		fmt.Fprint(env.Out, agentUsage)
		return 0
	case "spawn":
		return cmdAgentSpawn(env, rest)
	case "list":
		return cmdAgentList(env, rest)
	case "stop":
		return cmdAgentStop(env, rest)
	default:
		fmt.Fprintf(env.Err, "aurora agent: unknown subcommand %q\n\n%s", sub, agentUsage)
		return 2
	}
}

func parseAgentRoot(spec string) (AgentRootGrant, error) {
	mode, rawPath, ok := strings.Cut(spec, ":")
	if !ok {
		return AgentRootGrant{}, fmt.Errorf("bad --root %q (want mode:path, where mode is ro, rw, or destroy)", spec)
	}
	mode = strings.TrimSpace(mode)
	rawPath = strings.TrimSpace(rawPath)
	switch mode {
	case "ro", "rw", "destroy":
	default:
		return AgentRootGrant{}, fmt.Errorf("bad --root %q: mode must be ro, rw, or destroy", spec)
	}
	if rawPath == "" {
		return AgentRootGrant{}, fmt.Errorf("bad --root %q: path is empty", spec)
	}
	absPath, err := filepath.Abs(rawPath)
	if err != nil {
		return AgentRootGrant{}, fmt.Errorf("bad --root %q: %w", spec, err)
	}
	return AgentRootGrant{Path: absPath, Mode: mode}, nil
}

func cmdAgentSpawn(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "agent spawn", "agent spawn <name> [--root mode:path]... [--verb app/verb]... [--ui ui.slug]... [--ttl SECONDS] [--json]", &c)
	var rawRoots, rawVerbs, rawUIs listFlag
	fs.Var(&rawRoots, "root", "filesystem grant mode:path (ro|rw|destroy; repeatable)")
	fs.Var(&rawVerbs, "verb", "verb capability app/verb (repeatable)")
	fs.Var(&rawUIs, "ui", "UI read service capability ui.<slug> (repeatable)")
	ttl := fs.Int("ttl", 0, "optional handle TTL in seconds (0 = controller default)")
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 || strings.TrimSpace(pos[0]) == "" {
		fmt.Fprintln(env.Err, "aurora agent spawn: need exactly one agent name")
		return 2
	}
	if *ttl < 0 {
		fmt.Fprintln(env.Err, "aurora agent spawn: --ttl must be >= 0")
		return 2
	}
	roots := make([]AgentRootGrant, 0, len(rawRoots))
	for _, spec := range rawRoots {
		rg, err := parseAgentRoot(spec)
		if err != nil {
			fmt.Fprintf(env.Err, "aurora agent spawn: %v\n", err)
			return 2
		}
		roots = append(roots, rg)
	}
	verbs := make([]string, 0, len(rawVerbs))
	for _, rawV := range rawVerbs {
		v := strings.TrimSpace(rawV)
		if v == "" {
			fmt.Fprintln(env.Err, "aurora agent spawn: --verb must not be empty")
			return 2
		}
		verbs = append(verbs, v)
	}
	uis := make([]string, 0, len(rawUIs))
	for _, rawUI := range rawUIs {
		u := strings.TrimSpace(rawUI)
		if !strings.HasPrefix(u, "ui.") || len(u) <= 3 {
			fmt.Fprintf(env.Err, "aurora agent spawn: bad --ui %q (want ui.<slug>)\n", rawUI)
			return 2
		}
		uis = append(uis, u)
	}

	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	req := AgentSpawnRequest{
		Slug:       strings.TrimSpace(pos[0]),
		Roots:      roots,
		Verbs:      verbs,
		UIServices: uis,
		TTLSeconds: *ttl,
	}
	var res AgentDomainInfo
	if err := rc.Call(context.Background(), "registry.agent.spawn@v1", req, &res); err != nil {
		return fail(env, err)
	}
	if res.Handles == nil {
		res.Handles = []AgentCap{}
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	printAgentDomain(env.Out, res, true)
	return 0
}

func cmdAgentList(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "agent list", "agent list [--json]", &c)
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 0 {
		fmt.Fprintln(env.Err, "aurora agent list: takes no positional arguments")
		return 2
	}
	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	var res AgentListResult
	if err := rc.Call(context.Background(), "registry.agent.list@v1", struct{}{}, &res); err != nil {
		return fail(env, err)
	}
	if res.Domains == nil {
		res.Domains = []AgentDomainInfo{}
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	if len(res.Domains) == 0 {
		fmt.Fprintln(env.Out, "no active agent domains")
		return 0
	}
	for _, d := range res.Domains {
		printAgentDomain(env.Out, d, false)
	}
	return 0
}

func cmdAgentStop(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "agent stop", "agent stop <domain> [--identity IDENTITY] [--json]", &c)
	identity := fs.String("identity", "", "stop by full domain identity instead of domain name")
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	ident := strings.TrimSpace(*identity)
	var domain string
	switch {
	case len(pos) == 1 && ident == "":
		domain = strings.TrimSpace(pos[0])
		if domain == "" {
			fmt.Fprintln(env.Err, "aurora agent stop: domain must not be empty")
			return 2
		}
	case len(pos) == 0 && ident != "":
	default:
		fmt.Fprintln(env.Err, "aurora agent stop: need either <domain> or --identity IDENTITY")
		return 2
	}

	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	var res AgentStopResult
	if err := rc.Call(context.Background(), "registry.agent.stop@v1", AgentStopRequest{Domain: domain, Identity: ident}, &res); err != nil {
		return fail(env, err)
	}
	if res.RevokedCaps == nil {
		res.RevokedCaps = []string{}
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	fmt.Fprintf(env.Out, "Stopped agent domain %s\n", short(res.Domain))
	if res.Identity != "" {
		fmt.Fprintf(env.Out, "  identity:     %s\n", short(res.Identity))
	}
	if len(res.RevokedCaps) == 0 {
		fmt.Fprintln(env.Out, "  revoked_caps: 0")
	} else {
		cleaned := make([]string, len(res.RevokedCaps))
		for i, id := range res.RevokedCaps {
			cleaned[i] = short(id)
		}
		fmt.Fprintf(env.Out, "  revoked_caps: %d (%s)\n", len(cleaned), strings.Join(cleaned, ", "))
	}
	if res.StoppedAt != "" {
		fmt.Fprintf(env.Out, "  stopped_at:   %s\n", short(res.StoppedAt))
	}
	return 0
}

func printAgentDomain(w io.Writer, d AgentDomainInfo, showHandles bool) {
	att := "unattested"
	if d.Attested {
		att = "attested"
	}
	fmt.Fprintf(w, "Agent domain %s  slug=%s  [%s]  (%d handle(s))\n",
		short(d.Domain), short(d.Slug), att, len(d.Handles))
	if d.Identity != "" {
		fmt.Fprintf(w, "  identity:   %s\n", short(d.Identity))
	}
	if d.CreatedAt != "" {
		fmt.Fprintf(w, "  created_at: %s\n", short(d.CreatedAt))
	}
	if len(d.Roots) > 0 {
		var rs []string
		for _, r := range d.Roots {
			m := r.Mode
			if m == "" {
				m = "ro"
			}
			rs = append(rs, short(m)+":"+short(r.Path))
		}
		fmt.Fprintf(w, "  roots:      %s\n", strings.Join(rs, ", "))
	}
	if len(d.Verbs) > 0 {
		var vs []string
		for _, v := range d.Verbs {
			vs = append(vs, short(v))
		}
		fmt.Fprintf(w, "  verbs:      %s\n", strings.Join(vs, ", "))
	}
	if len(d.UIServices) > 0 {
		var us []string
		for _, u := range d.UIServices {
			us = append(us, short(u))
		}
		fmt.Fprintf(w, "  ui:         %s\n", strings.Join(us, ", "))
	}
	if showHandles && len(d.Handles) > 0 {
		fmt.Fprintln(w, "  handles:")
		for _, h := range d.Handles {
			line := fmt.Sprintf("    %s  %s  rights=%s", dash(h.ID), short(h.Resource), short(h.Rights))
			if h.Access != "" {
				line += "  access=" + short(h.Access)
			}
			fmt.Fprintln(w, line)
		}
	}
}

// ---- aurora declassify ----

func cmdDeclassify(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "declassify", "declassify <path> --label L [--label L2]... --reason R [--json]", &c)
	var labels listFlag
	fs.Var(&labels, "label", "taint label to declassify (repeatable; required)")
	reason := fs.String("reason", "", "audit reason for declassifying this file (required)")
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 1 || strings.TrimSpace(pos[0]) == "" {
		fmt.Fprintln(env.Err, "aurora declassify: need exactly one path")
		return 2
	}
	cleanLabels := make([]string, 0, len(labels))
	for _, l := range labels {
		l = strings.TrimSpace(l)
		if l == "" {
			fmt.Fprintln(env.Err, "aurora declassify: --label must not be empty")
			return 2
		}
		cleanLabels = append(cleanLabels, l)
	}
	if len(cleanLabels) == 0 {
		fmt.Fprintln(env.Err, "aurora declassify: at least one --label is required")
		return 2
	}
	trimmedReason := strings.TrimSpace(*reason)
	if trimmedReason == "" {
		fmt.Fprintln(env.Err, "aurora declassify: --reason is required")
		return 2
	}
	absPath, err := filepath.Abs(pos[0])
	if err != nil {
		return fail(env, err)
	}

	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	req := DeclassifyRequest{
		Path:   absPath,
		Labels: cleanLabels,
		Reason: trimmedReason,
	}
	var res DeclassifyResult
	if err := rc.Call(context.Background(), "registry.declassify@v1", req, &res); err != nil {
		return fail(env, err)
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	fmt.Fprintf(env.Out, "Declassified %s\n", short(res.Path))
	if len(res.Labels) > 0 {
		ls := make([]string, len(res.Labels))
		for i, l := range res.Labels {
			ls[i] = short(l)
		}
		fmt.Fprintf(env.Out, "  labels:    %s\n", strings.Join(ls, ", "))
	}
	if len(res.Remaining) == 0 {
		fmt.Fprintln(env.Out, "  remaining: none")
	} else {
		rs := make([]string, len(res.Remaining))
		for i, l := range res.Remaining {
			rs[i] = short(l)
		}
		fmt.Fprintf(env.Out, "  remaining: %s\n", strings.Join(rs, ", "))
	}
	fmt.Fprintf(env.Out, "  reason:    %s\n", short(res.Reason))
	if res.Caller != "" {
		fmt.Fprintf(env.Out, "  caller:    %s\n", short(res.Caller))
	}
	if res.TS != "" {
		fmt.Fprintf(env.Out, "  ts:        %s\n", short(res.TS))
	}
	return 0
}

// ---- aurora export ----

func cmdExport(env *Env, args []string) int {
	var c common
	fs := newFlags(env, "export", "export <domain> <guest-path> [--app APP] [--json]", &c)
	app := fs.String("app", "", "optional app id expected to own the domain")
	asJSON := fs.Bool("json", false, "output JSON")
	pos, err := parseInterleaved(fs, args)
	if err != nil {
		return parseFailed(err)
	}
	if len(pos) != 2 || strings.TrimSpace(pos[0]) == "" || strings.TrimSpace(pos[1]) == "" {
		fmt.Fprintln(env.Err, "aurora export: need <domain> and <guest-path>")
		return 2
	}
	domain := strings.TrimSpace(pos[0])
	guestPath := pos[1]
	if !strings.HasPrefix(guestPath, "/") {
		fmt.Fprintf(env.Err, "aurora export: guest-path %q must be absolute\n", guestPath)
		return 2
	}

	rc, closeFn, err := openRegistryCaller(env, c)
	if err != nil {
		return fail(env, err)
	}
	defer closeFn()

	req := ExportRequest{
		Domain: domain,
		App:    strings.TrimSpace(*app),
		Path:   guestPath,
		Mode:   "ro",
	}
	var res ExportResult
	if err := rc.Call(context.Background(), "registry.export@v1", req, &res); err != nil {
		return fail(env, err)
	}
	if *asJSON {
		writeJSON(env.Out, res)
		return 0
	}
	fmt.Fprintf(env.Out, "Exported %s from %s (%s)\n", short(res.SourceObject), short(res.Domain), short(res.App))
	fmt.Fprintf(env.Out, "  export_id:   %s\n", short(res.ExportID))
	fmt.Fprintf(env.Out, "  staged_path: %s\n", short(res.StagedPath))
	fmt.Fprintf(env.Out, "  rights:      %s (access=%s, ttl=%ds)\n", short(res.DerivedRights), short(res.Access), res.TTLSeconds)
	if res.Cap != "" {
		fmt.Fprintf(env.Out, "  cap:         %s\n", short(res.Cap))
	}
	return 0
}
