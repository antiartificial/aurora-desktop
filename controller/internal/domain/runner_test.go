package domain

import (
	"context"
	"os"
	"path/filepath"
	"testing"
)

func TestCLIUsesConfiguredBusSocketForRunAndStart(t *testing.T) {
	t.Setenv("AURORA_BUS_SOCK", "/wrong/from-parent.sock")
	startedOutput := filepath.Join(t.TempDir(), "start-socket")
	t.Setenv("AURORA_TEST_OUT", startedOutput)

	domainBin := filepath.Join(t.TempDir(), "domain")
	script := "#!/bin/sh\n[ \"$1\" = run ] || exit 90\nshift\n[ \"$1\" != --transient ] || shift\n[ \"$2\" = -- ] || exit 90\nshift 2\nexec \"$@\"\n"
	if err := os.WriteFile(domainBin, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	const busSocket = "/custom/runtime/bus.sock"
	cli := CLI{Bin: domainBin, BusSocket: busSocket}

	got, err := cli.Run(context.Background(), "test", []string{"sh", "-c", "printf '%s' \"$AURORA_BUS_SOCK\""}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if string(got.Stdout) != busSocket {
		t.Fatalf("domain run inherited bus socket %q, want configured %q", got.Stdout, busSocket)
	}

	proc, err := cli.Start(context.Background(), "test", []string{"sh", "-c", "printf '%s' \"$AURORA_BUS_SOCK\" > \"$AURORA_TEST_OUT\""})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := proc.Wait(); err != nil {
		t.Fatal(err)
	}
	started, err := os.ReadFile(startedOutput)
	if err != nil {
		t.Fatal(err)
	}
	if string(started) != busSocket {
		t.Fatalf("started window inherited bus socket %q, want configured %q", started, busSocket)
	}
}
