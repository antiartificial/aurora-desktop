package invoke

import (
	"bufio"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/antiartificial/aurora/contracts/manifest"
	"github.com/antiartificial/aurora/controller/internal/prov"
)

// CompositorPrompt asks the compositor to draw an approval prompt on its
// trusted path (compositor/README.md, "Trusted path"). The compositor, not a
// client, draws it and reads the keystroke.
//
// What the connection proves to the compositor: this process's uid and
// cgroup (SO_PEERCRED). What the answer proves to the controller: it was made
// by a process that held the approval key (compositor_sig.go). The reply is
// HMAC-signed over the request id, the decision, the key pressed, the domain
// shown, its source and whether it differed from our claim; an unsigned, badly
// signed or replayed reply is refused (a *SignatureError) and the caller falls
// back to the bus route. This is key possession, like the powerbox ticket: any
// process that can read the key file can sign. It is not kernel authentication
// of the compositor.
//
// The controller also checks the peer (compositor_peer.go): SO_PEERCRED uid
// must be the expected one and the peer must not be inside a domain cgroup,
// else nothing is sent and Ask returns a *PeerError.
type CompositorPrompt struct {
	Socket      string
	DialTimeout time.Duration // default 1s
	// ExpectedUID is the uid the compositor must run as; nil means this
	// process's own effective uid.
	ExpectedUID *uint32
	// DenyCgroupComponents refuses a peer whose cgroup path has one of these
	// as a path component; nil means DefaultDenyCgroupComponent.
	DenyCgroupComponents []string
	// DenyCgroupPrefixes refuses a peer at or below one of these cgroup paths.
	DenyCgroupPrefixes []string
	// Key verifies replies. If nil, the file at KeyPath is loaded (and created
	// if absent) on each Ask; an unusable key refuses the compositor route.
	Key []byte
	// KeyPath defaults to ticket.ApprovalKeyPath().
	KeyPath string
	// Logf, if set, records the credentials of each accepted peer.
	Logf func(format string, args ...any)
}

// CompositorAnswer is the compositor's reply.
type CompositorAnswer struct {
	RequestID string `json:"request_id"`
	// requestSHA256 is the hex SHA-256 of the request line WE wrote. It is set here from
	// our own bytes and is deliberately not a JSON field: a digest read out of the answer
	// would be chosen by whoever sent the answer, and would bind nothing. Signing it means
	// a verified reply names the request it answered and not merely a request id.
	requestSHA256 string
	// Sig is the hex HMAC-SHA256 over the fields in replyFields.
	Sig      string `json:"sig"`
	Decision string `json:"decision"`
	Key      string `json:"key"`
	Reason   string `json:"reason"` // "key" or "timeout"
	// DomainVerified is the compositor's own check of the claimed domain
	// against busd: "true", "false" or "unknown" (empty from a compositor
	// that predates the check, which is recorded as unknown).
	DomainVerified     string `json:"domain_verified"`
	DomainVerifyDetail string `json:"domain_verify_detail"`
	// DomainSource: "bus" when the compositor learned the domain from an
	// approval.preflight event busd stamped (not from our request), "claim"
	// when it shows our word. DomainIdentity is the identity it displayed.
	// DomainMismatch is "true" when the bus's domain differs from the one we
	// claimed; the compositor shows the bus's.
	DomainSource   string `json:"domain_source"`
	DomainIdentity string `json:"domain_identity"`
	DomainMismatch string `json:"domain_mismatch"`
	Error          string `json:"error"`
}

type wireGrant struct {
	Path   string `json:"path"`
	Mode   string `json:"mode"`
	Source string `json:"source"`
}

type wireRequest struct {
	V         int    `json:"v"`
	Op        string `json:"op"`
	RequestID string `json:"request_id"`
	App       string `json:"app"`
	Domain    string `json:"domain"`
	// DomainIdentity is the bus identity the controller says the domain has;
	// the compositor checks this against busd.
	DomainIdentity string          `json:"domain_identity"`
	Verb           string          `json:"verb"`
	Effect         string          `json:"effect"`
	EffectPreview  string          `json:"effect_preview,omitempty"`
	Grants         []wireGrant     `json:"grants"`
	Args           json.RawMessage `json:"args"`
	Changes        []string        `json:"changes,omitempty"`
	ChangeLabels   []string        `json:"change_labels,omitempty"`
	ChangePage     int             `json:"change_page,omitempty"`
	ChangePages    int             `json:"change_pages,omitempty"`
	ManifestDigest string          `json:"manifest_digest,omitempty"`
	TimeoutMS      int64           `json:"timeout_ms"`
}

const (
	maxManifestUpdatePageChanges = 6
	maxManifestUpdatePages       = 12
	maxManifestUpdateChars       = 96
	maxManifestUpdateLabelChars  = 24
)

// AskManifestUpdate is a dedicated trusted prompt for one already-validated app manifest update.
// The caller must bind the returned allow to the candidate manifest digest before applying it.
func (c *CompositorPrompt) AskManifestUpdate(ctx context.Context, app, manifestDigest string, changes []string, wait time.Duration) (*CompositorAnswer, error) {
	return c.askCatalogReview(ctx, "manifest_update", app, manifestDigest, "Review manifest update", changes, wait)
}

// AskAppInstall is a dedicated trusted first-install review. Its allow is bound by the caller to
// the exact candidate manifest digest before that app enters the live catalog.
func (c *CompositorPrompt) AskAppInstall(ctx context.Context, app, manifestDigest string, changes []string, wait time.Duration) (*CompositorAnswer, error) {
	return c.askCatalogReview(ctx, "app_install", app, manifestDigest, "Review app installation", changes, wait)
}

func (c *CompositorPrompt) askCatalogReview(ctx context.Context, purpose, app, manifestDigest, verb string, changes []string, wait time.Duration) (*CompositorAnswer, error) {
	if app == "" || len(changes) == 0 {
		return nil, fmt.Errorf("catalog review prompt needs an app and at least one change")
	}
	if !validManifestDigest(manifestDigest) {
		return nil, fmt.Errorf("catalog review needs a lowercase SHA-256 manifest digest")
	}
	type changePart struct{ label, text string }
	var parts []changePart
	for i, change := range changes {
		partLabel := fmt.Sprintf("Change %d", i+1)
		partText := change
		if purpose == "app_install" {
			if label, value, ok := strings.Cut(change, ": "); ok {
				partLabel, partText = label, value
			} else {
				partLabel = "Requested access"
			}
		}
		runes := []rune(partText)
		if len(runes) == 0 {
			return nil, fmt.Errorf("catalog review contains an empty change description")
		}
		continued := false
		for len(runes) > 0 {
			n := len(runes)
			if n > maxManifestUpdateChars {
				n = maxManifestUpdateChars
				// Prefer a word boundary, preserving the space at the start of the next part.
				for j := n - 1; j > 0; j-- {
					if runes[j] == ' ' {
						n = j
						break
					}
				}
			}
			label := partLabel
			if continued {
				label = "Continued"
			}
			parts = append(parts, changePart{label: label, text: string(runes[:n])})
			runes = runes[n:]
			continued = true
		}
	}
	pages := (len(parts) + maxManifestUpdatePageChanges - 1) / maxManifestUpdatePageChanges
	if pages > maxManifestUpdatePages {
		return nil, fmt.Errorf("catalog review needs %d pages; the trusted review limit is %d", pages, maxManifestUpdatePages)
	}
	var answer *CompositorAnswer
	for page := 0; page < pages; page++ {
		start := page * maxManifestUpdatePageChanges
		end := min(start+maxManifestUpdatePageChanges, len(parts))
		req := ApprovalRequest{
			Purpose:        purpose,
			ManifestDigest: manifestDigest,
			RequestID:      newID(),
			App:            app,
			Verb:           verb,
			Effect:         manifest.Effect("write"),
			ChangePage:     page + 1,
			ChangePages:    pages,
		}
		for _, part := range parts[start:end] {
			req.ChangeLabels = append(req.ChangeLabels, part.label)
			req.Changes = append(req.Changes, part.text)
		}
		var err error
		answer, err = c.Ask(ctx, req, wait)
		if err != nil || answer == nil || answer.Decision != Allow {
			return answer, err
		}
	}
	return answer, nil
}

func validManifestDigest(digest string) bool {
	if len(digest) != sha256.Size*2 {
		return false
	}
	for _, b := range digest {
		if (b < '0' || b > '9') && (b < 'a' || b > 'f') {
			return false
		}
	}
	return true
}

// Ask shows req and blocks for the answer. Any error means "the compositor
// did not answer" (not running, refused us, hung up): the caller falls back
// to another route. It never means deny.
func (c *CompositorPrompt) Ask(ctx context.Context, req ApprovalRequest, wait time.Duration) (*CompositorAnswer, error) {
	dt := c.DialTimeout
	if dt <= 0 {
		dt = time.Second
	}
	key, err := c.approvalKey()
	if err != nil {
		return nil, &SignatureError{c.Socket, err.Error() + "; nothing was sent"}
	}
	conn, err := (&net.Dialer{Timeout: dt}).DialContext(ctx, "unix", c.Socket)
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	peer, err := peerOf(conn)
	if err != nil {
		return nil, &PeerError{c.Socket, "cannot read peer credentials: " + err.Error()}
	}
	if err := c.checkPeer(peer); err != nil {
		return nil, err
	}
	if c.Logf != nil {
		c.Logf("compositor peer accepted: %s", peer)
	}
	op := req.Purpose
	if op == "" {
		op = "approve"
	}
	if op != "approve" && op != "manifest_update" && op != "app_install" {
		return nil, fmt.Errorf("unsupported compositor prompt purpose %q", op)
	}
	if op == "manifest_update" || op == "app_install" {
		if req.App == "" || len(req.Changes) == 0 || len(req.Changes) > maxManifestUpdatePageChanges ||
			len(req.ChangeLabels) != len(req.Changes) || req.ChangePage < 1 || req.ChangePages < req.ChangePage || req.ChangePages > maxManifestUpdatePages ||
			!validManifestDigest(req.ManifestDigest) {
			return nil, fmt.Errorf("catalog review prompt has invalid page data")
		}
		for _, change := range req.Changes {
			if utf8.RuneCountInString(change) > maxManifestUpdateChars {
				return nil, fmt.Errorf("catalog review description exceeds the trusted prompt page limit")
			}
		}
		for _, label := range req.ChangeLabels {
			if utf8.RuneCountInString(label) > maxManifestUpdateLabelChars {
				return nil, fmt.Errorf("catalog review label exceeds the trusted prompt page limit")
			}
		}
	} else if len(req.Changes) != 0 || len(req.ChangeLabels) != 0 || req.ChangePage != 0 || req.ChangePages != 0 || req.ManifestDigest != "" {
		return nil, fmt.Errorf("ordinary approval prompt cannot contain catalog review page data")
	}
	w := wireRequest{V: 1, Op: op, RequestID: req.RequestID, App: req.App, Domain: req.DomainName, DomainIdentity: req.Domain, Verb: req.Verb,
		Effect: string(req.Effect), EffectPreview: req.EffectPreview, Args: req.Args, Changes: req.Changes, ChangeLabels: req.ChangeLabels,
		ChangePage: req.ChangePage, ChangePages: req.ChangePages, ManifestDigest: req.ManifestDigest, TimeoutMS: wait.Milliseconds()}
	for _, g := range req.Grants {
		w.Grants = append(w.Grants, wireGrant{g.Path, g.Mode, g.Source})
	}
	b, _ := json.Marshal(w)
	// Over the bytes as sent, which is exactly what the compositor hashes on receipt.
	sum := sha256.Sum256(b)
	sentDigest := hex.EncodeToString(sum[:])
	conn.SetDeadline(time.Now().Add(wait + 5*time.Second))
	if _, err := conn.Write(append(b, '\n')); err != nil {
		return nil, err
	}
	type res struct {
		a   *CompositorAnswer
		err error
	}
	ch := make(chan res, 1)
	go func() {
		line, err := bufio.NewReader(conn).ReadBytes('\n')
		if err != nil {
			ch <- res{nil, fmt.Errorf("compositor hung up without an answer: %w", err)}
			return
		}
		var a CompositorAnswer
		if err := json.Unmarshal(line, &a); err != nil {
			ch <- res{nil, fmt.Errorf("unreadable compositor answer: %w", err)}
			return
		}
		a.requestSHA256 = sentDigest
		ch <- res{&a, nil}
	}()
	select {
	case r := <-ch:
		if r.err != nil {
			return nil, r.err
		}
		if r.a.Error != "" {
			return nil, fmt.Errorf("compositor refused the request: %s", r.a.Error)
		}
		if err := verifyReply(key, r.a, req.RequestID, c.Socket); err != nil {
			return nil, err
		}
		if r.a.Decision != Allow && r.a.Decision != Deny {
			return nil, fmt.Errorf("compositor answered %q", r.a.Decision)
		}
		return r.a, nil
	case <-ctx.Done():
		conn.Close() // the compositor withdraws the overlay when we hang up
		return nil, ctx.Err()
	}
}

// compositorApproval turns an answer into the provenance record.
func compositorApproval(id string, a *CompositorAnswer, at string) *prov.Approval {
	v := a.DomainVerified
	if v != "true" && v != "false" {
		v = "unknown"
	}
	src := a.DomainSource
	if src != "bus" {
		src = "claim"
	}
	return &prov.Approval{Required: true, Route: prov.RouteCompositor, Decision: Allow, RequestID: id, By: "compositor", Key: a.Key, At: at,
		DomainVerified: v, DomainVerifyDetail: a.DomainVerifyDetail, DomainSource: src, DomainShown: a.DomainIdentity, DomainMismatch: a.DomainMismatch == "true"}
}
