package service

import (
	"sort"

	"github.com/antiartificial/aurora/contracts/manifest"
	"github.com/antiartificial/aurora/contracts/surface"
	"github.com/antiartificial/aurora/controller/internal/apps"
)

// surfaceEffect maps a manifest effect onto the surface contract's three
// classes. The manifest says more than the surface needs to know: destructive
// and external are both things a person must be told about, which is exactly
// what surface.EffectWrite means, so they map up rather than staying distinct.
// Anything else maps to "" and is left for Validate to refuse -- a default of
// "nominal" here would turn an unpoliced effect into one the shell draws as
// harmless, which is the failure the contract exists to prevent.
func surfaceEffect(e manifest.Effect) string {
	switch e {
	case manifest.EffectRead:
		return surface.EffectRead
	case manifest.EffectWrite, manifest.EffectDestructive, manifest.EffectExternal:
		return surface.EffectWrite
	}
	return ""
}

// descriptorGrants is the app's manifest-level [capabilities] section in the
// descriptor's own vocabulary ("path:<p>", "net:<host>", "device:<d>", "ui:<class>"). It is
// the same set heldCapabilities polices actions against -- the manifest
// validator already held every verb capability to one of these -- and it is
// what the shell draws as the band's grants chip. Network hosts are included
// because the launch domain enforces them through its host-side proxy. The result
// is sorted so the descriptor is canonical before Marshal, which sorts again
// but must not be the only thing making it so. It is never nil: an app with no
// capabilities holds an empty set, not an unknown one.
func descriptorGrants(c manifest.Capabilities) []string {
	out := make([]string, 0, len(c.Paths)+len(c.Network)+len(c.Devices)+len(c.UI))
	for _, p := range c.Paths {
		out = append(out, "path:"+p.Path)
	}
	for _, d := range c.Devices {
		out = append(out, "device:"+d)
	}
	for _, h := range c.Network {
		out = append(out, "net:"+h)
	}
	for _, u := range c.UI {
		out = append(out, "ui:"+u)
	}
	sort.Strings(out)
	return out
}

// windowSurface is the descriptor of one app's window: its identity, the whole
// set of grants the app holds, and its verbs as the actions the chrome offers.
// It reads the manifest's verbs rather than one verb because a Descriptor
// describes a whole surface, and the shell draws the whole set; the caller's
// per-verb reply fields are built separately.
//
// The descriptor's top-level grants are the app's manifest capabilities: the
// band's grants chip is drawn from that field, so a descriptor that carried
// only per-action grants would render every window as holding nothing.
//
// The action's grants are the verb's declared capability references,
// unchanged. They are what the manifest asked for, not what the controller
// inferred from a call, and the manifest validator has already held each to an
// app-level declaration.
func windowSurface(app *apps.App) surface.Descriptor {
	verbs := app.Manifest.Verbs
	d := surface.Descriptor{
		App:     app.ID(),
		Title:   app.Manifest.App.Name,
		Actions: make([]surface.Action, 0, len(verbs)),
		Grants:  descriptorGrants(app.Manifest.Capabilities),
	}
	for _, v := range verbs {
		d.Actions = append(d.Actions, surface.Action{
			ID:     v.Name,
			Label:  v.Name, // the verb is the header; Summary is prose, not a label
			Effect: surfaceEffect(v.Effect),
			Grants: append([]string(nil), v.Capabilities...),
		})
	}
	return d
}
