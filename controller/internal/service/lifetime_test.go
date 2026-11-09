package service

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/antiartificial/aurora/bus/client"
	"github.com/antiartificial/aurora/bus/proto"
	"github.com/antiartificial/aurora/bus/server"
	"github.com/antiartificial/aurora/contracts/surface"
	"github.com/antiartificial/aurora/controller/internal/apps"
	"github.com/antiartificial/aurora/controller/internal/invoke"
)

// TestAPublicationFromADomainSocketEndsWithThatConnection is the rule end to
// end on a real busd: a publisher arrives on its own domain socket, so its
// identity is the domain's and nothing else in the process shares it. Closing
// that connection is the app quitting, and the next read of the set must not
// find the descriptor.
func TestAPublicationFromADomainSocketEndsWithThatConnection(t *testing.T) {
	d, err := os.MkdirTemp("", "life")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(d) })
	sock := filepath.Join(d, "b.sock")
	srv, err := server.New(server.Config{SocketPath: sock, DataDir: filepath.Join(d, "log"), Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	go srv.Serve()
	t.Cleanup(func() { srv.Close() })

	observer, err := client.Dial(sock)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { observer.Close() })
	reg, skipped := apps.Load("../../../apps")
	if len(skipped) != 0 {
		t.Fatalf("skipped %v", skipped)
	}
	s := &Service{Reg: reg, Peers: BusPeers{C: observer}, Logf: t.Logf}
	if err := observer.Register(context.Background(), "registry"); err != nil {
		t.Fatal(err)
	}
	go s.Serve(observer)

	// The app's own socket: busd attributes every connection on it to the
	// domain identity, which is the name surfaceCaller checks against the app.
	identity := "domain:" + invoke.DomainName("org.atlas") + ":00112233aabbccdd"
	dsock := filepath.Join(d, "atlas.sock")
	if _, err := observer.Control(context.Background(), "bus.domain.add@v1",
		map[string]string{"identity": identity, "path": dsock}); err != nil {
		t.Fatalf("domain socket: %v", err)
	}
	pub, err := client.Dial(dsock)
	if err != nil {
		t.Fatalf("dial the app's socket: %v", err)
	}
	body, _ := json.Marshal(map[string]any{"surface": atlas()})
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	if _, err := pub.Call(ctx, proto.Envelope{To: "registry", Verb: "surface.publish@v1", Payload: body}); err != nil {
		t.Fatalf("publish from the app's domain: %v", err)
	}
	if got := s.Published(); len(got) != 1 {
		t.Fatalf("the app published and the set does not hold it: %+v", got)
	}

	// The app exits.
	pub.Close()

	deadline := time.Now().Add(3 * time.Second)
	for {
		if got := s.Published(); len(got) == 0 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("the descriptor outlived the connection that published it: %+v", s.Published())
		}
		time.Sleep(20 * time.Millisecond)
	}
	// And the list, which is what the compositor reads, agrees. It is called
	// over the observer's connection, which is also the service's, so this
	// exercises the wire path rather than the in-process one.
	p := json.RawMessage(`{}`)
	r, err := observer.Call(ctx, proto.Envelope{To: "registry", Verb: "surface.list@v1", Payload: p})
	if err != nil {
		t.Fatalf("surface.list@v1: %v", err)
	}
	var rep struct {
		Surfaces []json.RawMessage `json:"surfaces"`
	}
	if err := json.Unmarshal(r.Payload, &rep); err != nil {
		t.Fatal(err)
	}
	if len(rep.Surfaces) != 0 {
		t.Fatalf("surface.list@v1 served the dead publisher's descriptor: %s", r.Payload)
	}
}

// fakePeers is the daemon's client table as a test can write it: the point of
// these tests is the lifetime rule, and the rule's only input is who is
// connected.
type fakePeers struct {
	mu       sync.Mutex
	sessions []Session
	err      error
	calls    int
}

func (f *fakePeers) Sessions(context.Context) ([]Session, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.calls++
	if f.err != nil {
		return nil, f.err
	}
	return append([]Session(nil), f.sessions...), nil
}

// set replaces the table: the arguments are the connections that are open.
func (f *fakePeers) set(s ...Session) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.sessions = s
	f.err = nil
}

// fail makes the table unreadable, as a stopped daemon would.
func (f *fakePeers) fail(err error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.err = err
}

func atlas() surface.Descriptor {
	return surface.Descriptor{
		App:     "org.atlas",
		Title:   "Atlas",
		Grants:  []string{"path:/tmp/atlas"},
		Actions: []surface.Action{{ID: "open", Label: "Open", Effect: surface.EffectRead}},
	}
}

// testRegistry is the service's app registry for the tests that reach
// describe. The apps directory is the repo's, so describe answers about the
// apps it really knows and no_such_app about the manifest-less one.
func testRegistry(t *testing.T) *apps.Registry {
	t.Helper()
	reg, skipped := apps.Load("../../../apps")
	if len(skipped) != 0 {
		t.Fatalf("skipped %v", skipped)
	}
	return reg
}

// TestPublicationEndsWhenItsPublisherIsNoLongerConnected is the rule this
// change exists for: the descriptor is gone from the published set once the
// connection that published it is gone, and neither surface.list@v1 nor
// registry.describe@v1 hands it out afterwards.
func TestPublicationEndsWhenItsPublisherIsNoLongerConnected(t *testing.T) {
	peers := &fakePeers{}
	peers.set(Session{Domain: sessionCaller(), ID: 7})
	s := &Service{Reg: testRegistry(t), Peers: peers}

	if e := publish(t, s, sessionCaller(), atlas()); e != nil {
		t.Fatalf("publish: %+v", e)
	}
	if got := listRaw(t, s, sessionCaller()); len(got) != 1 {
		t.Fatalf("a live publisher's surface is not listed: %d", len(got))
	}
	if got := s.Published(); len(got) != 1 || got[0].App != "org.atlas" {
		t.Fatalf("Published before the end condition: %+v", got)
	}

	// The app exits: the connection that carried its publish is no longer in
	// the daemon's client table.
	peers.set()

	if got := s.Published(); len(got) != 0 {
		t.Fatalf("the published set still holds a descriptor whose publisher is gone: %+v", got)
	}
	if got := listRaw(t, s, sessionCaller()); len(got) != 0 {
		t.Fatalf("surface.list@v1 served a descriptor whose publisher is gone: %s", got)
	}
	// A domain may read the list too; the rule is the set's, not the caller's.
	if got := listRaw(t, s, domainCaller("org.atlas")); len(got) != 0 {
		t.Fatalf("a domain read a descriptor whose publisher is gone: %s", got)
	}

	// describe never served the published descriptor (it answers from the
	// manifest), so what is left is that it does not answer for this app at
	// all -- nothing stale travels under the other verb either.
	b, _ := json.Marshal(map[string]string{"app": "org.atlas", "verb": "open@v1"})
	_, e := s.dispatch(proto.Envelope{From: sessionCaller(), Verb: "registry.describe@v1", Payload: b})
	if e == nil || e.Code != "no_such_app" {
		t.Fatalf("describe answered for a withdrawn publication: %+v", e)
	}
}

// TestARestartedPublisherCannotInheritTheOldDescriptor is the second half of
// the rule, and the reason it binds connections and not names: busd's identity
// for a session client is a uid and a process name, so a restarted app has the
// SAME identity on a NEW connection. Binding the name alone would let the next
// run -- one that publishes nothing -- inherit the previous run's surface.
func TestARestartedPublisherCannotInheritTheOldDescriptor(t *testing.T) {
	peers := &fakePeers{}
	peers.set(Session{Domain: sessionCaller(), ID: 1})
	s := &Service{Peers: peers}
	if e := publish(t, s, sessionCaller(), atlas()); e != nil {
		t.Fatalf("publish: %+v", e)
	}

	// Same identity, different connection: the old process is gone and a new
	// one is up, and the new one has said nothing.
	peers.set(Session{Domain: sessionCaller(), ID: 2})
	if got := listRaw(t, s, sessionCaller()); len(got) != 0 {
		t.Fatalf("a restarted app inherited the previous run's descriptor: %s", got)
	}

	// And if the new run does publish, the set holds exactly its descriptor.
	if e := publish(t, s, sessionCaller(), surface.Descriptor{
		App: "org.atlas", Title: "Atlas 2",
		Actions: []surface.Action{{ID: "save", Label: "Save", Effect: surface.EffectWrite}},
	}); e != nil {
		t.Fatalf("republish: %+v", e)
	}
	got := listRaw(t, s, sessionCaller())
	if len(got) != 1 {
		t.Fatalf("want 1 surface after republish, got %d", len(got))
	}
	var back surface.Descriptor
	if err := json.Unmarshal(got[0], &back); err != nil {
		t.Fatal(err)
	}
	if back.Title != "Atlas 2" {
		t.Fatalf("the old descriptor survived the restart: %s", got[0])
	}
}

// TestTwoConnectionsOfOneAppKeepItAlive pins the conservative side: the
// publication is bound to the connections its identity had at publish time, so
// one window of a multi-window app closing does not remove the surface its
// sibling still holds.
func TestTwoConnectionsOfOneAppKeepItAlive(t *testing.T) {
	peers := &fakePeers{}
	peers.set(Session{Domain: sessionCaller(), ID: 1}, Session{Domain: sessionCaller(), ID: 2})
	s := &Service{Peers: peers}
	if e := publish(t, s, sessionCaller(), atlas()); e != nil {
		t.Fatalf("publish: %+v", e)
	}
	peers.set(Session{Domain: sessionCaller(), ID: 2})
	if got := listRaw(t, s, sessionCaller()); len(got) != 1 {
		t.Fatalf("one of the app's two connections is still open, yet its surface went: %d", len(got))
	}
	peers.set()
	if got := listRaw(t, s, sessionCaller()); len(got) != 0 {
		t.Fatalf("both connections are gone, yet the surface stayed: %d", len(got))
	}
}

// TestAnUnreadableClientTableKeepsPublications pins the failure direction:
// losing the daemon is not evidence that an app exited, and emptying the set
// on a transport error would remove a live window's band. The outage is logged
// once, not once per read.
func TestAnUnreadableClientTableKeepsPublications(t *testing.T) {
	peers := &fakePeers{}
	peers.set(Session{Domain: sessionCaller(), ID: 1})
	var mu sync.Mutex
	var lines []string
	s := &Service{Peers: peers, Logf: func(f string, a ...any) {
		mu.Lock()
		lines = append(lines, fmt.Sprintf(f, a...))
		mu.Unlock()
	}}
	if e := publish(t, s, sessionCaller(), atlas()); e != nil {
		t.Fatalf("publish: %+v", e)
	}
	peers.fail(errors.New("busd is not running"))
	for i := 0; i < 3; i++ {
		if got := listRaw(t, s, sessionCaller()); len(got) != 1 {
			t.Fatalf("read %d dropped the publication on a client-table error: %d", i, len(got))
		}
	}
	mu.Lock()
	defer mu.Unlock()
	var failures int
	for _, ln := range lines {
		if strings.Contains(ln, "cannot read the bus client table") {
			failures++
		}
	}
	if failures != 1 {
		t.Fatalf("the client-table outage was logged %d times, want once: %v", failures, lines)
	}
}

// TestWithdrawRemovesAndRespectsTheGate pins the explicit half: a publisher can
// end its own publication without exiting, the same caller rule as publish
// decides who may, and withdrawing nothing is not an error.
func TestWithdrawRemovesAndRespectsTheGate(t *testing.T) {
	s := &Service{}
	if e := publish(t, s, sessionCaller(), atlas()); e != nil {
		t.Fatalf("publish: %+v", e)
	}
	body, _ := json.Marshal(map[string]string{"app": "org.atlas"})

	// Another app's domain may not take it away: withdraw is not a looser door
	// than publish.
	if _, e := s.dispatch(proto.Envelope{From: domainCaller("org.other"), Verb: "surface.withdraw@v1", Payload: body}); e == nil || e.Code != "not_permitted" {
		t.Fatalf("withdraw of another app's surface was not refused: %+v", e)
	}
	if got := listRaw(t, s, sessionCaller()); len(got) != 1 {
		t.Fatalf("a refused withdraw still removed the surface: %d", len(got))
	}

	// The session may withdraw for any app it names.
	out, e := s.dispatch(proto.Envelope{From: sessionCaller(), Verb: "surface.withdraw@v1", Payload: body})
	if e != nil {
		t.Fatalf("withdraw: %+v", e)
	}
	b, _ := json.Marshal(out)
	if !strings.Contains(string(b), `"withdrawn":true`) {
		t.Fatalf("withdraw of a present publication did not say so: %s", b)
	}
	if got := s.Published(); len(got) != 0 {
		t.Fatalf("withdraw left the descriptor in the set: %+v", got)
	}
	if got := listRaw(t, s, sessionCaller()); len(got) != 0 {
		t.Fatalf("withdraw left the descriptor in the list: %s", got)
	}

	// Idempotent: a second withdraw says nothing was there and is not an error.
	out, e = s.dispatch(proto.Envelope{From: sessionCaller(), Verb: "surface.withdraw@v1", Payload: body})
	if e != nil {
		t.Fatalf("second withdraw: %+v", e)
	}
	b, _ = json.Marshal(out)
	if !strings.Contains(string(b), `"withdrawn":false`) {
		t.Fatalf("second withdraw claimed to remove something: %s", b)
	}

	// Naming no app is refused: one window's surface is not another's.
	if _, e := s.dispatch(proto.Envelope{From: sessionCaller(), Verb: "surface.withdraw@v1", Payload: json.RawMessage(`{}`)}); e == nil || e.Code != "bad_request" {
		t.Fatalf("withdraw with no app was not refused: %+v", e)
	}
}

// TestBusPeersReadsTheDaemonsClientTable checks the oracle itself against a
// real busd: the rows are the daemon's connections, and a closed client's row
// goes away. That is the fact the whole rule rests on, so it is tested against
// the daemon rather than only through a fake.
func TestBusPeersReadsTheDaemonsClientTable(t *testing.T) {
	d, err := os.MkdirTemp("", "peers")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(d) })
	sock := filepath.Join(d, "b.sock")
	srv, err := server.New(server.Config{SocketPath: sock, DataDir: filepath.Join(d, "log")})
	if err != nil {
		t.Fatal(err)
	}
	go srv.Serve()
	t.Cleanup(func() { srv.Close() })

	observer, err := client.Dial(sock)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { observer.Close() })
	peers := BusPeers{C: observer}

	before, err := peers.Sessions(context.Background())
	if err != nil {
		t.Fatalf("inspect: %v", err)
	}
	pub, err := client.Dial(sock)
	if err != nil {
		t.Fatal(err)
	}
	after, err := peers.Sessions(context.Background())
	if err != nil {
		t.Fatalf("inspect: %v", err)
	}
	if len(after) != len(before)+1 {
		t.Fatalf("a new connection did not appear in the client table: %d -> %d", len(before), len(after))
	}
	var open int64
	seen := map[int64]bool{}
	for _, se := range before {
		seen[se.ID] = true
	}
	for _, se := range after {
		if !seen[se.ID] {
			open = se.ID
		}
	}
	if open == 0 {
		t.Fatal("could not tell which row was the new connection")
	}

	pub.Close()
	deadline := time.Now().Add(2 * time.Second)
	for {
		now, err := peers.Sessions(context.Background())
		if err != nil {
			t.Fatalf("inspect: %v", err)
		}
		gone := true
		for _, se := range now {
			if se.ID == open {
				gone = false
			}
		}
		if gone {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("connection %d is still in the client table after it closed", open)
		}
		time.Sleep(20 * time.Millisecond)
	}
}
