// aurora-gateway is an MCP server on stdio. It offers the verbs a policy file
// or live capability holder allows as tools and runs calls through the
// controller. See gateway/README.md.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"os"
	"os/signal"
	"strings"
	"time"

	"github.com/antiartificial/aurora/gateway"
	"github.com/antiartificial/aurora/registry"
)

type config struct {
	socket                string
	policyPath            string
	capHolder             string
	recipeDir             string
	timeout               time.Duration
	approvalWait          time.Duration
	strictSurfaceApproval bool
	policy                *gateway.Policy
}

type gatewayConn interface {
	gateway.Controller
	gateway.Auditor
	gateway.CapController
	gateway.UIController
}

var _ gatewayConn = (*gateway.BusConn)(nil)

func parseConfig(args []string) (config, error) {
	var cfg config
	fs := flag.NewFlagSet("aurora-gateway", flag.ContinueOnError)
	fs.StringVar(&cfg.socket, "socket", registry.DefaultSocket(), "bus socket (env AURORA_BUS_SOCK)")
	fs.StringVar(&cfg.policyPath, "policy", "", "policy file (JSON): apps, effects, roots, system_verbs, ui_services (required unless --cap-holder is set)")
	fs.StringVar(&cfg.capHolder, "cap-holder", "", "bus holder identity for live capability-derived policies (via bus.inspect@v1)")
	fs.StringVar(&cfg.recipeDir, "recipe-dir", "", "directory of .recipe.toml files enabling aurora.recipe.{list,propose,run}_v1 tools")
	fs.DurationVar(&cfg.timeout, "timeout", 30*time.Second, "timeout for each registry call")
	fs.DurationVar(&cfg.approvalWait, "approval-wait", gateway.DefaultApprovalWait, "how long a destructive/external call waits for the controller to raise its approval before reporting 'running'")
	fs.BoolVar(&cfg.strictSurfaceApproval, "strict-surface-approval", false, "fail closed if a gated/destructive surface action completes without a correlated approval.requested event")
	if err := fs.Parse(args); err != nil {
		return config{}, err
	}
	cfg.policyPath = strings.TrimSpace(cfg.policyPath)
	cfg.capHolder = strings.TrimSpace(cfg.capHolder)
	cfg.recipeDir = strings.TrimSpace(cfg.recipeDir)
	if cfg.policyPath == "" && cfg.capHolder == "" {
		return config{}, errors.New("--policy or --cap-holder is required (there is no default allow-all)")
	}
	return cfg, nil
}

func configureGateway(cfg config, conn gatewayConn) (*gateway.Gateway, error) {
	if cfg.policy == nil && cfg.policyPath == "" && cfg.capHolder == "" {
		return nil, errors.New("--policy or --cap-holder is required (there is no default allow-all)")
	}
	pol := cfg.policy
	if pol == nil && cfg.policyPath != "" {
		var err error
		pol, err = gateway.LoadPolicy(cfg.policyPath)
		if err != nil {
			return nil, err
		}
	}
	var g *gateway.Gateway
	if cfg.capHolder != "" {
		g = gateway.New(conn, conn, nil)
		g.Caps = conn
		g.CapHolder = cfg.capHolder
		g.BasePolicy = pol
	} else {
		g = gateway.New(conn, conn, pol)
	}
	g.UI = conn
	g.ApprovalWait = cfg.approvalWait
	g.RecipeDir = cfg.recipeDir
	g.StrictSurfaceApproval = cfg.strictSurfaceApproval
	return g, nil
}

func startupSummary(g *gateway.Gateway) string {
	switch {
	case g.CapHolder != "" && g.BasePolicy != nil:
		p := g.BasePolicy
		return fmt.Sprintf("aurora-gateway: serving MCP on stdio for cap-holder %q narrowed by policy %q (apps %v, effects %v, roots %v, system verbs %v, ui services %v, recipe-dir %q, strict-surface-approval=%t)",
			g.CapHolder, p.Label, p.Apps, p.Effects, p.Roots, p.SystemVerbs, p.UIServices, g.RecipeDir, g.StrictSurfaceApproval)
	case g.CapHolder != "":
		return fmt.Sprintf("aurora-gateway: serving MCP on stdio for cap-holder %q (live capability policy, recipe-dir %q, strict-surface-approval=%t)",
			g.CapHolder, g.RecipeDir, g.StrictSurfaceApproval)
	default:
		p := g.Policy
		return fmt.Sprintf("aurora-gateway: serving MCP on stdio for policy %q (apps %v, effects %v, roots %v, system verbs %v, ui services %v, recipe-dir %q, strict-surface-approval=%t)",
			p.Label, p.Apps, p.Effects, p.Roots, p.SystemVerbs, p.UIServices, g.RecipeDir, g.StrictSurfaceApproval)
	}
}

func main() {
	cfg, err := parseConfig(os.Args[1:])
	if err != nil {
		if errors.Is(err, flag.ErrHelp) {
			os.Exit(0)
		}
		fmt.Fprintln(os.Stderr, "aurora-gateway:", err)
		os.Exit(2)
	}
	if cfg.policyPath != "" {
		p, err := gateway.LoadPolicy(cfg.policyPath)
		if err != nil {
			fmt.Fprintln(os.Stderr, "aurora-gateway:", err)
			os.Exit(2)
		}
		cfg.policy = p
	}
	conn, err := gateway.Dial(cfg.socket, cfg.timeout)
	if err != nil {
		fmt.Fprintln(os.Stderr, "aurora-gateway:", err)
		os.Exit(1)
	}
	defer conn.Close()
	g, err := configureGateway(cfg, conn)
	if err != nil {
		fmt.Fprintln(os.Stderr, "aurora-gateway:", err)
		os.Exit(2)
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt)
	defer stop()
	if err := g.Start(ctx); err != nil {
		fmt.Fprintln(os.Stderr, "aurora-gateway:", err)
		os.Exit(1)
	}
	fmt.Fprintln(os.Stderr, startupSummary(g))
	s := &gateway.Server{G: g}
	if err := s.Serve(ctx, os.Stdin, os.Stdout); err != nil {
		fmt.Fprintln(os.Stderr, "aurora-gateway:", err)
		os.Exit(1)
	}
}
