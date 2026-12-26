/*
 * Wayland presenter: xdg_toplevel + wl_shm, plus a pointer for the first control. Written fresh in C against
 * libwayland-client and the scanner-generated xdg-shell glue (generated at build time from xdg-shell.xml).
 * One connection, one event thread; every window shares it. All wl_* calls hold g->mu.
 */
#define _GNU_SOURCE
#include "present.h"
#include "xdg-shell-client-protocol.h"
#include "aurora-atlas-panel-v1-client-protocol.h"

#include <errno.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>
#include <sys/mman.h>

struct offer_info {
	struct wl_data_offer* offer;
	int text, uri;
	struct offer_info* next;
};

struct au_wl {
	struct wl_display* dpy;
	struct wl_registry* reg;
	struct wl_compositor* comp;
	struct wl_shm* shm;
	struct xdg_wm_base* wm;
	struct aurora_atlas_panel_manager_v1* atlas_panel_manager;
	struct wl_seat* seat;
	struct wl_pointer* ptr;
	struct wl_surface* cursor_surface;
	struct wl_cursor_theme* cursor_theme;
	struct wl_cursor* cursors[5];
	struct wl_keyboard* kbd;
	struct xkb_context* xkb;
	struct xkb_keymap* keymap;
	struct xkb_state* xstate;
	struct au_wl_win* kfocus;
	uint32_t mods;
	int rep_rate, rep_delay;			/* repeat_info: keys/s, ms */
	int rep_key;					/* xkb keycode being repeated, 0 = none */
	au_key rep;
	struct timespec rep_next;
	struct wl_output* out;
	int mode_w, mode_h;	/* wl_output.mode (physical px) */
	int scale;
	pthread_mutex_t mu;
	pthread_t thread;
	int wake;			/* eventfd: the event thread bumps it, au_wl_wait sleeps on it */
	uint32_t last_serial;		/* most recent pointer/keyboard serial; cursor and clipboard requests use it */
	uint32_t popup_serial;		/* most recent seat input press that opened a popup (pointer or keyboard) */
	int popup_grab;			/* when set, popups created next take a grab (au_wl_popups_grab) */
	struct wl_data_device_manager* ddm;
	struct wl_data_device* dd;
	struct wl_data_offer* clip;	/* the current selection offer, when it has text */
	int clip_text;			/* the offer above advertised a text flavour */
	struct offer_info* offers;
	struct wl_data_offer* dnd_offer;
	struct au_wl_win* dnd_win;
	uint32_t dnd_serial;
	int dnd_uri, dnd_accepted;
	au_clipboard_changed_fn clip_changed;
	void* clip_changed_user;
	int running;
	int lost;			/* the compositor went away: see event_thread */
	struct au_wl_win* focus;
	int nwins;
};

/* A reusable shm buffer. The one-shot path above makes and destroys one per frame; this one is
 * kept and reused, because at window size the memfd, mmap and copy dominate the frame.
 *
 * `owed` is what makes a POOL safe to copy damage into. A buffer may only receive the damaged
 * rectangles if it already holds every earlier frame, and a pooled buffer does not: while one
 * slot is on screen the other is being drawn into, so each slot misses the damage that went to
 * the other. Copying only this frame's rects into a slot that is two frames behind leaves the
 * regions that changed in between showing stale pixels, and copying them into a slot that was
 * allocated this frame leaves the rest of the window showing the ZEROED memfd -- black.
 *
 * Neither is visible while the compositor releases a buffer before the next frame is drawn,
 * because then slot 0 is always free and slot 1 is never allocated at all. A resize is exactly
 * when that stops holding: the size change invalidates both slots and the compositor is busy
 * enough to still hold one. That was the flicker. harness/present-pool proves it.
 *
 * So each slot carries the damage it still owes, and a present copies this frame's rects plus
 * that backlog. The backlog is normally empty or tiny, which is why this keeps damage
 * tracking's whole benefit; `owes_all` is the fallback when a slot is fresh or the backlog
 * outgrows the array. */
#define AU_OWED_MAX 24

struct pbuf {
	struct wl_buffer* b;
	void* mem;
	size_t size;
	int w, h, busy;
	int owed[AU_OWED_MAX * 4];	/* {x,y,w,h} quadruples this slot has not received */
	int nowed;
	int owes_all;			/* this slot owes the whole surface */
};

struct au_wl_win {
	au_wl* g;
	struct pbuf pool[2];		/* reused by au_wl_win_present_damage; unused by the one-shot path */
	int extra_buttons;		/* deliver right and middle buttons; see present.h */
	int notify_done;		/* deliver AU_EV_CLOSE on xdg_popup.popup_done */
	struct wl_surface* surf;
	struct xdg_surface* xs;
	struct xdg_toplevel* top;
	struct xdg_popup* pop;
	uint32_t popup_grab_serial; /* inherited by nested popups in the same xdg grab chain */
	au_event_fn fn;
	au_key_fn kfn;
	void* user;
	int configured, lw, lh;
	int destroyed;
	char* dnd_payload;
	size_t dnd_payload_len;
	int has_presented;
	struct aurora_atlas_panel_v1* atlas_panel;
	int atlas_policy_seen;
	uint32_t atlas_policy_enabled, atlas_policy_region_milli, atlas_policy_fps;
	uint32_t atlas_policy_strength_milli, atlas_policy_motion;
	int atlas_state_valid;
	int32_t atlas_state_x, atlas_state_y;
	uint32_t atlas_state[9];
	int atlas_sent_valid;
	int32_t atlas_sent_x, atlas_sent_y;
	uint32_t atlas_sent[9];
};

struct buf { struct wl_buffer* b; void* mem; size_t size; };

static void buffer_release(void* data, struct wl_buffer* b)
{
	struct buf* x = data;
	wl_buffer_destroy(b);
	munmap(x->mem, x->size);
	free(x);
}
static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void pbuf_release(void* data, struct wl_buffer* b)
{
	(void)b;
	((struct pbuf*)data)->busy = 0;
}
static const struct wl_buffer_listener pbuf_listener = { pbuf_release };

static void pbuf_drop(struct pbuf* p)
{
	if (p->b) wl_buffer_destroy(p->b);
	if (p->mem) munmap(p->mem, p->size);
	p->b = NULL; p->mem = NULL; p->size = 0; p->w = p->h = 0; p->busy = 0;
	p->nowed = 0; p->owes_all = 1;
}

/* This slot now owes the whole surface. */
static void owed_all(struct pbuf* p) { p->owes_all = 1; p->nowed = 0; }

/* Record damage this slot did not receive. nrects <= 0 means the whole surface changed. */
static void owed_add(struct pbuf* p, const int* rects, int nrects)
{
	if (p->owes_all) return;
	if (nrects <= 0 || !rects || p->nowed + nrects > AU_OWED_MAX) { owed_all(p); return; }
	memcpy(p->owed + (size_t)p->nowed * 4, rects, (size_t)nrects * 4 * sizeof(int));
	p->nowed += nrects;
}

/* Copy `nrects` clipped rectangles of `argb` into the slot. */
static void pbuf_copy_rects(struct pbuf* p, const uint32_t* argb, int pw, int ph, size_t stride,
                            const int* rects, int nrects)
{
	for (int i = 0; i < nrects; i++) {
		int x = rects[i * 4], y = rects[i * 4 + 1];
		int rw = rects[i * 4 + 2], rh = rects[i * 4 + 3];
		if (x < 0) { rw += x; x = 0; }
		if (y < 0) { rh += y; y = 0; }
		if (x >= pw || y >= ph || rw <= 0 || rh <= 0) continue;
		if (x + rw > pw) rw = pw - x;
		if (y + rh > ph) rh = ph - y;
		for (int row = y; row < y + rh; row++)
			memcpy((char*)p->mem + (size_t)row * stride + (size_t)x * 4,
			       (const char*)argb + (size_t)row * stride + (size_t)x * 4,
			       (size_t)rw * 4);
	}
}

static void wm_ping(void* d, struct xdg_wm_base* wm, uint32_t serial) { (void)d; xdg_wm_base_pong(wm, serial); }
static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void xs_configure(void* data, struct xdg_surface* xs, uint32_t serial)
{
	struct au_wl_win* w = data;
	xdg_surface_ack_configure(xs, serial);
	w->configured = 1;
}
static const struct xdg_surface_listener xs_listener = { xs_configure };

static void top_configure(void* data, struct xdg_toplevel* t, int32_t width, int32_t height, struct wl_array* states)
{
	struct au_wl_win* w = data; (void)t; (void)states;
	if (width > 0 && height > 0 && (width != w->lw || height != w->lh)) {
		w->lw = width; w->lh = height;
		if (w->fn && w->configured) w->fn(w->user, AU_EV_RESIZE, width, height);
	}
}
static void top_close(void* data, struct xdg_toplevel* t)
{
	struct au_wl_win* w = data; (void)t;
	if (w->fn) w->fn(w->user, AU_EV_CLOSE, 0, 0);
}
static const struct xdg_toplevel_listener top_listener = { top_configure, top_close, NULL, NULL };

static void out_geometry(void* d, struct wl_output* o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp, const char* mk, const char* md, int32_t tr)
{ (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sp; (void)mk; (void)md; (void)tr; }
static void out_mode(void* d, struct wl_output* o, uint32_t f, int32_t w, int32_t h, int32_t r) { au_wl* g = d; (void)o; (void)r; if (f & WL_OUTPUT_MODE_CURRENT) { g->mode_w = w; g->mode_h = h; } }
static void out_done(void* d, struct wl_output* o) { (void)d; (void)o; }
static void out_scale(void* d, struct wl_output* o, int32_t f) { au_wl* g = d; (void)o; if (f >= 1) g->scale = f; }
static const struct wl_output_listener out_listener = { out_geometry, out_mode, out_done, out_scale };

static void p_enter(void* d, struct wl_pointer* p, uint32_t s, struct wl_surface* sf, wl_fixed_t x, wl_fixed_t y)
{
	au_wl* g = d; (void)p;
	g->last_serial = s;
	g->focus = wl_surface_get_user_data(sf);
	if (g->focus && g->focus->fn) g->focus->fn(g->focus->user, AU_EV_POINTER_MOVE, (int)(wl_fixed_to_double(x) * 256), (int)(wl_fixed_to_double(y) * 256));
}
static void p_leave(void* d, struct wl_pointer* p, uint32_t s, struct wl_surface* sf)
{
	au_wl* g = d; (void)p; (void)s; (void)sf;
	if (g->focus && g->focus->fn) g->focus->fn(g->focus->user, AU_EV_POINTER_LEAVE, 0, 0);
	g->focus = NULL;
}
static void p_motion(void* d, struct wl_pointer* p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
	au_wl* g = d; (void)p; (void)t;
	if (g->focus && g->focus->fn) g->focus->fn(g->focus->user, AU_EV_POINTER_MOVE, (int)(wl_fixed_to_double(x) * 256), (int)(wl_fixed_to_double(y) * 256));
}
static void p_button(void* d, struct wl_pointer* p, uint32_t s, uint32_t t, uint32_t button, uint32_t state)
{
	au_wl* g = d; (void)p; (void)t;
	g->last_serial = s;
	if (!g->focus || !g->focus->fn) return;
	const int pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
	if (pressed) g->popup_serial = s;
	if (button == 0x110) {					/* BTN_LEFT */
		g->focus->fn(g->focus->user, AU_EV_POINTER_BUTTON, 1, pressed);
		return;
	}
	if (!g->focus->extra_buttons) return;			/* off by default: see present.h */
	if (button == 0x111) g->focus->fn(g->focus->user, AU_EV_POINTER_BUTTON, 2, pressed);
	else if (button == 0x112) g->focus->fn(g->focus->user, AU_EV_POINTER_BUTTON, 3, pressed);
}

void au_wl_win_extra_buttons(au_wl_win* w, int on) { if (w) w->extra_buttons = on ? 1 : 0; }
/* Wheel: wl_pointer.axis value is in surface px (a notch is about 10-15). a = axis (0 vertical, 1 horizontal),
 * b = value * 256. The first version left every listener past `axis` NULL; libwayland aborts the client the
 * moment the compositor sends wl_pointer.frame, i.e. on the first real pointer event. */
static void p_axis(void* d, struct wl_pointer* p, uint32_t t, uint32_t a, wl_fixed_t v)
{
	au_wl* g = d; (void)p; (void)t;
	if (g->focus && g->focus->fn) g->focus->fn(g->focus->user, AU_EV_WHEEL, (int)a, (int)(wl_fixed_to_double(v) * 256));
}
static void p_frame(void* d, struct wl_pointer* p) { (void)d; (void)p; }
static void p_axis_source(void* d, struct wl_pointer* p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_axis_stop(void* d, struct wl_pointer* p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_axis_discrete(void* d, struct wl_pointer* p, uint32_t a, int32_t n) { (void)d; (void)p; (void)a; (void)n; }
static const struct wl_pointer_listener ptr_listener = { p_enter, p_leave, p_motion, p_button, p_axis, p_frame, p_axis_source, p_axis_stop, p_axis_discrete };

/* ---- keyboard: wl_keyboard + xkbcommon. The keymap is whatever the compositor sends (it is configurable and
 * hot-reloadable there; a new wl_keyboard.keymap event replaces ours). ---- */
static uint32_t mods_now(au_wl* g)
{
	uint32_t m = 0;
	if (!g->xstate) return 0;
	if (xkb_state_mod_name_is_active(g->xstate, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= AU_MOD_SHIFT;
	if (xkb_state_mod_name_is_active(g->xstate, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) m |= AU_MOD_CTRL;
	if (xkb_state_mod_name_is_active(g->xstate, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= AU_MOD_ALT;
	if (xkb_state_mod_name_is_active(g->xstate, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) m |= AU_MOD_LOGO;
	if (xkb_state_mod_name_is_active(g->xstate, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_EFFECTIVE) > 0) m |= AU_MOD_CAPS;
	if (xkb_state_mod_name_is_active(g->xstate, XKB_MOD_NAME_NUM, XKB_STATE_MODS_EFFECTIVE) > 0) m |= AU_MOD_NUM;
	return m;
}

/* BeOS character for the keys that are not text: the arrows, Home, Enter, ... (InterfaceDefs.h). 0 = none. */
static uint32_t special_char(xkb_keysym_t s)
{
	switch (s) {
	case XKB_KEY_Left: return 0x1c;  case XKB_KEY_Right: return 0x1d;
	case XKB_KEY_Up: return 0x1e;    case XKB_KEY_Down: return 0x1f;
	case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_ISO_Enter: return 0x0a;
	case XKB_KEY_BackSpace: return 0x08;
	case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: return 0x09;
	case XKB_KEY_Escape: return 0x1b;
	case XKB_KEY_Delete: return 0x7f;
	case XKB_KEY_Home: return 0x01;  case XKB_KEY_End: return 0x04;
	case XKB_KEY_Insert: return 0x05;
	case XKB_KEY_Page_Up: return 0x0b; case XKB_KEY_Page_Down: return 0x0c;
	}
	if (s >= XKB_KEY_F1 && s <= XKB_KEY_F12) return 0x10;	/* B_FUNCTION_KEY; the key code says which */
	return 0;
}

static void emit_key(au_wl* g, uint32_t evdev, int pressed, int repeat, au_key* out)
{
	xkb_keycode_t kc = evdev + 8;
	memset(out, 0, sizeof(*out));
	out->evdev = evdev; out->pressed = pressed; out->repeat = repeat; out->mods = g->mods;
	if (!g->xstate) return;
	xkb_keysym_t sym = xkb_state_key_get_one_sym(g->xstate, kc);
	uint32_t sp = special_char(sym);
	if (sp) {
		out->utf8[0] = (char)sp;
	} else {
		xkb_state_key_get_utf8(g->xstate, kc, out->utf8, sizeof(out->utf8));
		/* modifier keys and dead keys type nothing */
		if ((unsigned char)out->utf8[0] < 0x20 && out->utf8[0] != 0 && !(g->mods & AU_MOD_CTRL)) out->utf8[0] = 0;
	}
	/* raw_char: the symbol at level 0 of this layout (no shift/caps/ctrl) */
	xkb_layout_index_t lay = xkb_state_key_get_layout(g->xstate, kc);
	const xkb_keysym_t* syms; int n = xkb_keymap_key_get_syms_by_level(g->keymap, kc, lay, 0, &syms);
	out->raw_char = 0;
	if (n > 0) {
		uint32_t s2 = special_char(syms[0]);
		out->raw_char = s2 ? s2 : xkb_keysym_to_utf32(syms[0]);
	}
}

static void deliver_key(au_wl* g, const au_key* k)
{
	if (g->kfocus && g->kfocus->kfn) g->kfocus->kfn(g->kfocus->user, k);
}

static void kb_keymap(void* d, struct wl_keyboard* kb, uint32_t fmt, int32_t fd, uint32_t size)
{
	au_wl* g = d; (void)kb;
	if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
	char* map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED) return;
	struct xkb_keymap* km = xkb_keymap_new_from_string(g->xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map, size);
	if (!km) { fprintf(stderr, "present_wl: compositor keymap did not compile\n"); return; }
	if (g->xstate) xkb_state_unref(g->xstate);
	if (g->keymap) xkb_keymap_unref(g->keymap);
	g->keymap = km; g->xstate = xkb_state_new(km); g->mods = 0; g->rep_key = 0;
}
static void kb_enter(void* d, struct wl_keyboard* kb, uint32_t s, struct wl_surface* sf, struct wl_array* keys)
{
	au_wl* g = d; (void)kb; (void)s; (void)keys;
	g->kfocus = wl_surface_get_user_data(sf);
	if (g->kfocus && g->kfocus->fn) g->kfocus->fn(g->kfocus->user, AU_EV_ACTIVATE, 1, 0);
}
static void kb_leave(void* d, struct wl_keyboard* kb, uint32_t s, struct wl_surface* sf)
{
	au_wl* g = d; (void)kb; (void)s; (void)sf;
	g->rep_key = 0;
	if (g->kfocus && g->kfocus->fn) g->kfocus->fn(g->kfocus->user, AU_EV_ACTIVATE, 0, 0);
	g->kfocus = NULL;
}
static void kb_key(void* d, struct wl_keyboard* kb, uint32_t s, uint32_t t, uint32_t key, uint32_t state)
{
	au_wl* g = d; (void)kb; (void)t;
	if (!g->xstate) return;
	int pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
	/* Clipboard selection needs the serial of a real input event. A stale pointer serial
	 * is not valid when the user copies with the keyboard, so remember the key press too. */
	if (pressed) {
		g->last_serial = s;
		g->popup_serial = s;
	}
	au_key k; emit_key(g, key, pressed, 0, &k);
	deliver_key(g, &k);
	if (pressed && g->rep_rate > 0 && xkb_keymap_key_repeats(g->keymap, key + 8)) {
		g->rep_key = key; g->rep = k;
		clock_gettime(CLOCK_MONOTONIC, &g->rep_next);
		long ms = g->rep_delay; g->rep_next.tv_sec += ms / 1000; g->rep_next.tv_nsec += (ms % 1000) * 1000000L;
		if (g->rep_next.tv_nsec >= 1000000000L) { g->rep_next.tv_sec++; g->rep_next.tv_nsec -= 1000000000L; }
	} else if (!pressed && (int)key == g->rep_key)
		g->rep_key = 0;
}
static void kb_mods(void* d, struct wl_keyboard* kb, uint32_t s, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp)
{
	au_wl* g = d; (void)kb; (void)s;
	if (!g->xstate) return;
	xkb_state_update_mask(g->xstate, dep, lat, lock, 0, 0, grp);
	uint32_t old = g->mods, now = mods_now(g);
	g->mods = now;
	if (now != old && g->kfocus && g->kfocus->fn) g->kfocus->fn(g->kfocus->user, AU_EV_MODS, (int)now, (int)old);
}
static void kb_repeat(void* d, struct wl_keyboard* kb, int32_t rate, int32_t delay)
{
	au_wl* g = d; (void)kb;
	g->rep_rate = rate; g->rep_delay = delay;
}
static const struct wl_keyboard_listener kb_listener = { kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_repeat };

/* Client-side key repeat: the compositor only tells us the rate (repeat_info) and expects us to generate it. */
static void repeat_tick(au_wl* g)
{
	if (!g->rep_key || g->rep_rate <= 0) return;
	struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
	while (g->rep_key && (now.tv_sec > g->rep_next.tv_sec || (now.tv_sec == g->rep_next.tv_sec && now.tv_nsec >= g->rep_next.tv_nsec))) {
		au_key k = g->rep; k.repeat = 1; k.pressed = 1;
		deliver_key(g, &k);
		long step = 1000000000L / g->rep_rate;
		g->rep_next.tv_nsec += step;
		while (g->rep_next.tv_nsec >= 1000000000L) { g->rep_next.tv_sec++; g->rep_next.tv_nsec -= 1000000000L; }
	}
}

static void seat_caps(void* d, struct wl_seat* s, uint32_t caps)
{
	au_wl* g = d;
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g->ptr) {
		g->ptr = wl_seat_get_pointer(s);
		wl_pointer_add_listener(g->ptr, &ptr_listener, g);
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !g->kbd) {
		g->kbd = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(g->kbd, &kb_listener, g);
	}
}
static void seat_name(void* d, struct wl_seat* s, const char* n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

static void reg_global(void* data, struct wl_registry* r, uint32_t name, const char* iface, uint32_t ver)
{
	au_wl* g = data;
	if (!strcmp(iface, "wl_compositor")) g->comp = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
	else if (!strcmp(iface, "wl_shm")) g->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, "xdg_wm_base")) { g->wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1); xdg_wm_base_add_listener(g->wm, &wm_listener, g); }
	else if (!strcmp(iface, "aurora_atlas_panel_manager_v1") && ver >= 1)
		g->atlas_panel_manager = wl_registry_bind(r, name, &aurora_atlas_panel_manager_v1_interface, 1);
	else if (!strcmp(iface, "wl_seat")) { g->seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5); wl_seat_add_listener(g->seat, &seat_listener, g); }
	else if (!strcmp(iface, "wl_data_device_manager")) {
		g->ddm = wl_registry_bind(r, name, &wl_data_device_manager_interface, ver < 3 ? ver : 3);
	}
	else if (!strcmp(iface, "wl_output") && !g->out) { g->out = wl_registry_bind(r, name, &wl_output_interface, ver < 2 ? ver : 2); wl_output_add_listener(g->out, &out_listener, g); }
}
/* ---- clipboard ------------------------------------------------------------------------------ */

/* Each selection source owns the exact bytes it advertised. A later copy may replace the
 * selection before the old source receives its cancellation event, so these bytes cannot live
 * in one mutable au_wl field shared by every source. */
struct clipboard_source {
	char* text;
};

static int is_text_mime(const char* m)
{
	return m && (!strcmp(m, "text/plain;charset=utf-8") || !strcmp(m, "text/plain") ||
		     !strcmp(m, "UTF8_STRING") || !strcmp(m, "STRING"));
}

static struct offer_info* offer_find(au_wl* g, struct wl_data_offer* o)
{
	for (struct offer_info* i = g->offers; i; i = i->next)
		if (i->offer == o) return i;
	return NULL;
}

static int dnd_trace(void) { return getenv("AURORA_DND_TRACE") != NULL; }

static void offer_forget(au_wl* g, struct wl_data_offer* o)
{
	struct offer_info** at = &g->offers;
	while (*at) {
		if ((*at)->offer == o) {
			struct offer_info* old = *at;
			*at = old->next;
			free(old);
			return;
		}
		at = &(*at)->next;
	}
}

static void offer_destroy(au_wl* g, struct wl_data_offer* o)
{
	if (!o) return;
	wl_data_offer_destroy(o);
	offer_forget(g, o);
}

static void offer_mime(void* d, struct wl_data_offer* o, const char* mime)
{
	struct offer_info* i = d; (void)o;
	if (!i || !mime) return;
	if (is_text_mime(mime)) i->text = 1;
	if (!strcmp(mime, "text/uri-list")) i->uri = 1;
	if (dnd_trace()) fprintf(stderr, "present_wl: offer mime=%s uri=%d text=%d\n", mime, i->uri, i->text);
}
static void offer_source_actions(void* d, struct wl_data_offer* o, uint32_t a) { (void)d; (void)o; (void)a; }
static void offer_action(void* d, struct wl_data_offer* o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_listener = { offer_mime, offer_source_actions, offer_action };

static void dd_data_offer(void* d, struct wl_data_device* dev, struct wl_data_offer* o)
{
	au_wl* g = d;
	(void)dev;
	/* MIME events precede selection/enter, so retain them with the offer itself. */
	struct offer_info* i = calloc(1, sizeof(*i));
	if (!i) { wl_data_offer_destroy(o); return; }
	i->offer = o; i->next = g->offers; g->offers = i;
	if (dnd_trace()) fprintf(stderr, "present_wl: data offer=%p\n", (void*)o);
	wl_data_offer_add_listener(o, &offer_listener, i);
}
static void dd_selection(void* d, struct wl_data_device* dev, struct wl_data_offer* o)
{
	au_wl* g = d;
	(void)dev;
	if (g->clip && g->clip != o) {
		wl_data_offer_destroy(g->clip);
		offer_forget(g, g->clip);
	}
	g->clip = o;			/* NULL means the selection was cleared */
	struct offer_info* i = o ? offer_find(g, o) : NULL;
	g->clip_text = i ? i->text : 0;
	if (g->clip_changed) g->clip_changed(g->clip_changed_user);
}
static void dd_enter(void* d, struct wl_data_device* v, uint32_t s, struct wl_surface* sf,
		     wl_fixed_t x, wl_fixed_t y, struct wl_data_offer* o)
{
	au_wl* g = d; (void)v;
	g->dnd_offer = o; g->dnd_win = sf ? wl_surface_get_user_data(sf) : NULL;
	g->dnd_serial = s;
	struct offer_info* info = offer_find(g, o);
	g->dnd_uri = info ? info->uri : 0;
	/* The presenter callback only enqueues UI input. Accept the URI offer here so a fast
	 * pointer/drop sequence cannot reach dd_drop before the UI thread gets to answer. The UI
	 * still decides whether to invoke a drop target after it receives the payload. */
	g->dnd_accepted = g->dnd_uri && g->dnd_win ? 1 : 0;
	if (g->dnd_accepted) {
		wl_data_offer_accept(o, s, "text/uri-list");
		/* Negotiating a MIME type alone does not choose an operation for wl_data_offer v3+.
		 * The host bridge reports action=none until the target selects Copy explicitly. */
		if (wl_data_offer_get_version(o) >= 3)
			wl_data_offer_set_actions(o, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
				WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
		wl_display_flush(g->dpy);
	}
	if (dnd_trace()) fprintf(stderr, "present_wl: enter offer=%p win=%p uri=%d accepted=%d serial=%u at=%f,%f\n",
		(void*)o, (void*)g->dnd_win, g->dnd_uri, g->dnd_accepted, s,
		wl_fixed_to_double(x), wl_fixed_to_double(y));
	if (g->dnd_win && g->dnd_win->fn)
		g->dnd_win->fn(g->dnd_win->user, AU_EV_DND_ENTER,
			(int)(wl_fixed_to_double(x) * 256), (int)(wl_fixed_to_double(y) * 256));
}
static void dd_leave(void* d, struct wl_data_device* v)
{
	au_wl* g = d; (void)v;
	if (g->dnd_win && g->dnd_win->fn) g->dnd_win->fn(g->dnd_win->user, AU_EV_DND_LEAVE, 0, 0);
	offer_destroy(g, g->dnd_offer);
	g->dnd_offer = NULL; g->dnd_win = NULL; g->dnd_uri = g->dnd_accepted = 0;
}
static void dd_motion(void* d, struct wl_data_device* v, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{
	au_wl* g = d; (void)v; (void)t;
	if (dnd_trace()) fprintf(stderr, "present_wl: motion win=%p accepted=%d at=%f,%f\n",
		(void*)g->dnd_win, g->dnd_accepted, wl_fixed_to_double(x), wl_fixed_to_double(y));
	if (g->dnd_win && g->dnd_win->fn)
		g->dnd_win->fn(g->dnd_win->user, AU_EV_DND_MOTION,
			(int)(wl_fixed_to_double(x) * 256), (int)(wl_fixed_to_double(y) * 256));
}
struct dnd_read { au_wl* g; struct au_wl_win* w; struct wl_data_offer* offer; int fd; };
static void* dnd_read_thread(void* arg)
{
	struct dnd_read* r = arg;
	char* data = malloc(1024 * 1024 + 1); size_t used = 0;
	if (data) while (used < 1024 * 1024) {
		ssize_t n = read(r->fd, data + used, 1024 * 1024 - used);
		if (n > 0) { used += (size_t)n; continue; }
		if (n < 0 && errno == EINTR) continue;
		break;
	}
	if (data) data[used] = 0;
	close(r->fd);
	pthread_mutex_lock(&r->g->mu);
	struct au_wl_win* w = r->w;
	if (w && !w->destroyed && data) {
		free(w->dnd_payload); w->dnd_payload = data; w->dnd_payload_len = used; data = NULL;
		if (w->fn) w->fn(w->user, AU_EV_DND_DROP, 0, 0);
		uint64_t one = 1; (void)write(r->g->wake, &one, sizeof one);
	}
	if (r->offer) {
		if (wl_data_offer_get_version(r->offer) >= 3) wl_data_offer_finish(r->offer);
		offer_destroy(r->g, r->offer); wl_display_flush(r->g->dpy);
	}
	pthread_mutex_unlock(&r->g->mu);
	free(data); free(r); return NULL;
}
static void dd_drop(void* d, struct wl_data_device* v)
{
	au_wl* g = d; (void)v;
	if (dnd_trace()) fprintf(stderr, "present_wl: drop offer=%p win=%p uri=%d accepted=%d\n",
		(void*)g->dnd_offer, (void*)g->dnd_win, g->dnd_uri, g->dnd_accepted);
	struct wl_data_offer* o = g->dnd_offer;
	struct au_wl_win* w = g->dnd_win;
	if (!o || !w || !g->dnd_accepted || !g->dnd_uri) {
		offer_destroy(g, o);
		goto done;
	}
	int fds[2];
	if (pipe2(fds, O_CLOEXEC) < 0) { offer_destroy(g, o); goto done; }
	wl_data_offer_receive(o, "text/uri-list", fds[1]); close(fds[1]); wl_display_flush(g->dpy);
	struct dnd_read* r = calloc(1, sizeof(*r));
	if (!r) { close(fds[0]); offer_destroy(g, o); goto done; }
	r->g = g; r->w = w; r->offer = o; r->fd = fds[0];
	pthread_t th;
	if (pthread_create(&th, NULL, dnd_read_thread, r) != 0) { close(fds[0]); free(r); offer_destroy(g, o); }
	else pthread_detach(th);
done:
	g->dnd_offer = NULL; g->dnd_win = NULL; g->dnd_uri = g->dnd_accepted = 0;
}
static const struct wl_data_device_listener dd_listener = {
	dd_data_offer, dd_enter, dd_leave, dd_motion, dd_drop, dd_selection
};

static void src_send(void* d, struct wl_data_source* s, const char* mime, int32_t fd)
{
	struct clipboard_source* source = d;
	(void)s;
	if (source && source->text && is_text_mime(mime)) {
		const size_t n = strlen(source->text);
		ssize_t off = 0;
		while ((size_t)off < n) {
			const ssize_t w = write(fd, source->text + off, n - (size_t)off);
			if (w <= 0) break;
			off += w;
		}
	}
	close(fd);
}
static void src_cancelled(void* d, struct wl_data_source* s)
{
	struct clipboard_source* source = d;
	wl_data_source_destroy(s);
	if (source) {
		free(source->text);
		free(source);
	}
}
static void src_dnd_drop(void* d, struct wl_data_source* s) { (void)d; (void)s; }
static void src_dnd_finished(void* d, struct wl_data_source* s) { (void)d; (void)s; }
static void src_target(void* d, struct wl_data_source* s, const char* m) { (void)d; (void)s; (void)m; }
static void src_action(void* d, struct wl_data_source* s, uint32_t a) { (void)d; (void)s; (void)a; }
static const struct wl_data_source_listener src_listener = {
	src_target, src_send, src_cancelled, src_dnd_drop, src_dnd_finished, src_action
};

int au_clipboard_get_text(au_wl* g, char* buf, int cap)
{
	if (!g || !buf || cap <= 1) return 0;
	buf[0] = 0;
	pthread_mutex_lock(&g->mu);
	struct wl_data_offer* o = g->clip;
	const int has = g->clip_text;
	int fds[2] = { -1, -1 };
	if (o && has && pipe(fds) == 0) {
		wl_data_offer_receive(o, "text/plain;charset=utf-8", fds[1]);
		wl_display_flush(g->dpy);
	}
	pthread_mutex_unlock(&g->mu);
	if (fds[1] < 0) return 0;
	close(fds[1]);
	/* Read with a deadline. The owner may be slow or gone; a paste must not hang the loop. */
	int total = 0;
	for (int waited = 0; waited < 200 && total < cap - 1; waited += 10) {
		struct pollfd pfd = { fds[0], POLLIN, 0 };
		const int r = poll(&pfd, 1, 10);
		if (r <= 0) continue;
		const ssize_t n = read(fds[0], buf + total, (size_t)(cap - 1 - total));
		if (n <= 0) break;
		total += (int)n;
	}
	close(fds[0]);
	buf[total] = 0;
	return total;
}

int au_clipboard_set_text(au_wl* g, const char* utf8)
{
	if (!g || !g->ddm || !g->dd || !utf8) return 0;
	pthread_mutex_lock(&g->mu);
	struct clipboard_source* source = calloc(1, sizeof(*source));
	if (!source) { pthread_mutex_unlock(&g->mu); return 0; }
	source->text = strdup(utf8);
	if (!source->text) { free(source); pthread_mutex_unlock(&g->mu); return 0; }
	struct wl_data_source* src = wl_data_device_manager_create_data_source(g->ddm);
	if (!src) {
		free(source->text);
		free(source);
		pthread_mutex_unlock(&g->mu);
		return 0;
	}
	wl_data_source_add_listener(src, &src_listener, source);
	wl_data_source_offer(src, "text/plain;charset=utf-8");
	wl_data_source_offer(src, "text/plain");
	wl_data_device_set_selection(g->dd, src, g->last_serial);
	wl_display_flush(g->dpy);
	pthread_mutex_unlock(&g->mu);
	return 1;
}

int au_clipboard_has_text(au_wl* g)
{
	if (!g) return -1;
	pthread_mutex_lock(&g->mu);
	const int has = g->clip && g->clip_text;
	pthread_mutex_unlock(&g->mu);
	return has;
}

void au_wl_set_clipboard_changed_callback(au_wl* g, au_clipboard_changed_fn callback, void* user)
{
	if (!g) return;
	pthread_mutex_lock(&g->mu);
	g->clip_changed = callback;
	g->clip_changed_user = user;
	pthread_mutex_unlock(&g->mu);
}

static void atlas_policy(void* data, struct aurora_atlas_panel_v1* effect,
	uint32_t enabled, uint32_t region_milli, uint32_t fps,
	uint32_t strength_milli, uint32_t motion)
{
	au_wl_win* w = data;
	(void)effect;
	w->atlas_policy_enabled = enabled;
	w->atlas_policy_region_milli = region_milli;
	w->atlas_policy_fps = fps;
	w->atlas_policy_strength_milli = strength_milli;
	w->atlas_policy_motion = motion;
	w->atlas_policy_seen = 1;
	if (w->fn) w->fn(w->user, AU_EV_ATLAS_PANEL_POLICY, (int)enabled, (int)motion);
}
static const struct aurora_atlas_panel_v1_listener atlas_panel_listener = {
	.policy = atlas_policy,
};

static void reg_remove(void* d, struct wl_registry* r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

/* The compositor is gone. A Wayland client cannot do anything without one -- it cannot draw,
 * it will never be told anything again, and nothing it does can reach a screen.
 *
 * This is not a tidy-up detail. Before it existed the loop below only ever looked at POLLIN, so
 * a hangup made poll() return immediately with POLLHUP forever and the client span at 50 ms for
 * the rest of the session. The processes stayed alive holding ports in the 128-slot table in
 * /dev/shm, and once that filled, EVERY new app died at startup with
 * "BApplication: GUI init failed (-23)" -- B_NO_MORE_PORTS, which is -ENFILE, and which says
 * nothing about ports to whoever reads it. Eighteen orphans had accumulated in one session.
 *
 * So the client leaves, which is what Qt and GTK do on the same event, and which lets the port
 * table reclaim its slots by the only means it has: the owning process actually dying. */
static void connection_lost(au_wl* g)
{
	if (g->lost) return;
	g->lost = 1;
	g->running = 0;
	fprintf(stderr, "aurora: the compositor closed the connection; exiting\n");
	if (g->wake >= 0) { uint64_t one = 1; ssize_t n = write(g->wake, &one, sizeof one); (void)n; }
	/* _exit, not exit: atexit handlers here would run on the event thread while the main thread
	 * is mid-draw against a display that is already gone. */
	_exit(0);
}

static void* event_thread(void* arg)
{
	au_wl* g = arg;
	while (g->running) {
		pthread_mutex_lock(&g->mu);
		while (wl_display_prepare_read(g->dpy) != 0) {
			if (wl_display_dispatch_pending(g->dpy) < 0) { pthread_mutex_unlock(&g->mu); connection_lost(g); return NULL; }
		}
		if (wl_display_flush(g->dpy) < 0 && errno != EAGAIN) { pthread_mutex_unlock(&g->mu); wl_display_cancel_read(g->dpy); connection_lost(g); return NULL; }
		pthread_mutex_unlock(&g->mu);
		struct pollfd pfd = { wl_display_get_fd(g->dpy), POLLIN, 0 };
		int r = poll(&pfd, 1, g->rep_key ? 5 : 50);
		/* POLLHUP and POLLERR are the hangup itself. Looking only at POLLIN is what made this
		 * loop spin instead of stopping. */
		if (r > 0 && (pfd.revents & (POLLHUP | POLLERR))) {
			pthread_mutex_lock(&g->mu); wl_display_cancel_read(g->dpy); pthread_mutex_unlock(&g->mu);
			connection_lost(g);
			return NULL;
		}
		pthread_mutex_lock(&g->mu);
		int bad = 0;
		if (r > 0 && (pfd.revents & POLLIN)) bad = wl_display_read_events(g->dpy) < 0;
		else wl_display_cancel_read(g->dpy);
		if (!bad) bad = wl_display_dispatch_pending(g->dpy) < 0;
		if (bad) { pthread_mutex_unlock(&g->mu); connection_lost(g); return NULL; }
		repeat_tick(g);
		pthread_mutex_unlock(&g->mu);
		/* Wake a main loop sleeping in au_wl_wait. Done outside the lock: the waiter may
		 * immediately want g->mu to draw, and holding it here would hand it a stall. */
		if (g->wake >= 0 && r > 0) { uint64_t one = 1; ssize_t n = write(g->wake, &one, sizeof one); (void)n; }
	}
	return NULL;
}

int au_wl_wait(au_wl* g, int timeout_ms)
{
	if (!g || g->wake < 0) return 0;
	struct pollfd pfd = { g->wake, POLLIN, 0 };
	const int r = poll(&pfd, 1, timeout_ms);
	if (r > 0 && (pfd.revents & POLLIN)) {
		uint64_t sink;
		ssize_t n = read(g->wake, &sink, sizeof sink);	/* drain: one wake per batch */
		(void)n;
		return 1;
	}
	return 0;
}

void au_wl_wake(au_wl* g)
{
	if (!g || g->wake < 0) return;
	uint64_t one = 1;
	ssize_t n = write(g->wake, &one, sizeof one);
	(void)n; /* eventfd is already readable when a wake is pending */
}

au_wl* au_wl_connect(void)
{
	au_wl* g = calloc(1, sizeof(*g));
	g->dpy = wl_display_connect(NULL);
	if (!g->dpy) { free(g); return NULL; }
	g->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	g->scale = 1;
	g->xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	g->rep_rate = 25; g->rep_delay = 400;
	pthread_mutex_init(&g->mu, NULL);
	g->reg = wl_display_get_registry(g->dpy);
	wl_registry_add_listener(g->reg, &reg_listener, g);
	wl_display_roundtrip(g->dpy);
	wl_display_roundtrip(g->dpy);	/* seat caps and output scale arrive after the binds */
	if (g->ddm && g->seat) {
		g->dd = wl_data_device_manager_get_data_device(g->ddm, g->seat);
		wl_data_device_add_listener(g->dd, &dd_listener, g);
		wl_display_roundtrip(g->dpy);	/* the current selection arrives here */
	}
	if (!g->comp || !g->shm || !g->wm) {
		fprintf(stderr, "present_wl: compositor lacks wl_compositor/wl_shm/xdg_wm_base\n");
		wl_display_disconnect(g->dpy); free(g); return NULL;
	}
	if (g->comp && g->shm) {
		g->cursor_surface = wl_compositor_create_surface(g->comp);
		g->cursor_theme = wl_cursor_theme_load(NULL, 24, g->shm);
		static const char* names[] = { "left_ptr", "pointer", "text", "ew-resize", "ns-resize" };
		if (g->cursor_theme)
			for (int i = 0; i < 5; ++i) g->cursors[i] = wl_cursor_theme_get_cursor(g->cursor_theme, names[i]);
	}
	g->running = 1;
	pthread_create(&g->thread, NULL, event_thread, g);
	return g;
}

void au_wl_win_set_parent(au_wl_win* child, au_wl_win* parent)
{
	if (!child || !parent || !child->top || !parent->top) return;
	pthread_mutex_lock(&child->g->mu);
	xdg_toplevel_set_parent(child->top, parent->top);
	wl_display_flush(child->g->dpy);
	pthread_mutex_unlock(&child->g->mu);
}

int au_wl_output_scale(au_wl* g) { return g->scale; }
int au_wl_output_size(au_wl* g, int* w, int* h) { if (g->mode_w <= 0) return 0; *w = g->mode_w / g->scale; *h = g->mode_h / g->scale; return 1; }

/* Called with g->mu held, after this surface has committed its first buffer. */
static int atlas_panel_publish_locked(au_wl_win* w)
{
	au_wl* g = w->g;
	if (!g->atlas_panel_manager || !w->atlas_state_valid || !w->has_presented) return 0;
	if (!w->atlas_panel) {
		w->atlas_panel = aurora_atlas_panel_manager_v1_get_effect(g->atlas_panel_manager, w->surf);
		if (!w->atlas_panel) return 0;
		aurora_atlas_panel_v1_add_listener(w->atlas_panel, &atlas_panel_listener, w);
	}
	if (w->atlas_sent_valid && w->atlas_sent_x == w->atlas_state_x &&
		w->atlas_sent_y == w->atlas_state_y &&
		memcmp(w->atlas_sent, w->atlas_state, sizeof(w->atlas_sent)) == 0) return 1;
	aurora_atlas_panel_v1_set_state(w->atlas_panel, w->atlas_state_x, w->atlas_state_y,
		w->atlas_state[0], w->atlas_state[1], w->atlas_state[2], w->atlas_state[3],
		w->atlas_state[4], w->atlas_state[5], w->atlas_state[6], w->atlas_state[7],
		w->atlas_state[8]);
	w->atlas_sent_x = w->atlas_state_x;
	w->atlas_sent_y = w->atlas_state_y;
	memcpy(w->atlas_sent, w->atlas_state, sizeof(w->atlas_sent));
	w->atlas_sent_valid = 1;
	wl_display_flush(g->dpy);
	return 1;
}

int au_wl_win_set_atlas_panel_state(au_wl_win* w, int x, int y,
	uint32_t width, uint32_t height, uint32_t palette_seed,
	uint32_t image_count, uint32_t video_count, uint32_t document_count,
	uint32_t selected_x, uint32_t selected_y, uint32_t selected_count)
{
	if (!w || !w->g || x < 0 || y < 0 || width == 0 || height == 0) return -1;
	const int32_t values_x = x, values_y = y;
	const uint32_t values[9] = { width, height, palette_seed, image_count, video_count,
		document_count, selected_x, selected_y, selected_count };
	au_wl* g = w->g;
	pthread_mutex_lock(&g->mu);
	w->atlas_state_x = values_x;
	w->atlas_state_y = values_y;
	memcpy(w->atlas_state, values, sizeof(values));
	w->atlas_state_valid = 1;
	const int result = atlas_panel_publish_locked(w);
	pthread_mutex_unlock(&g->mu);
	return result;
}

int au_wl_win_get_atlas_panel_policy(au_wl_win* w, int* enabled, uint32_t* region_milli,
	uint32_t* max_fps, uint32_t* strength_milli, uint32_t* motion)
{
	if (!w || !w->g) return 0;
	au_wl* g = w->g;
	pthread_mutex_lock(&g->mu);
	const int seen = w->atlas_policy_seen;
	if (enabled) *enabled = (int)w->atlas_policy_enabled;
	if (region_milli) *region_milli = w->atlas_policy_region_milli;
	if (max_fps) *max_fps = w->atlas_policy_fps;
	if (strength_milli) *strength_milli = w->atlas_policy_strength_milli;
	if (motion) *motion = w->atlas_policy_motion;
	pthread_mutex_unlock(&g->mu);
	return seen;
}

void au_wl_win_set_app_id(au_wl_win* w, const char* id)
{
	if (!w || !w->top) return;
	pthread_mutex_lock(&w->g->mu);
	xdg_toplevel_set_app_id(w->top, id && *id ? id : "org.aurora.interface-kit");
	wl_surface_commit(w->surf);
	wl_display_flush(w->g->dpy);
	pthread_mutex_unlock(&w->g->mu);
}

void au_wl_win_set_title(au_wl_win* w, const char* title)
{
	if (!w || !w->top) return;
	pthread_mutex_lock(&w->g->mu);
	xdg_toplevel_set_title(w->top, title && *title ? title : "Aurora");
	wl_surface_commit(w->surf);
	wl_display_flush(w->g->dpy);
	pthread_mutex_unlock(&w->g->mu);
}

void au_wl_win_set_cursor(au_wl_win* w, int shape)
{
	if (!w || !w->g) return;
	au_wl* g = w->g;
	if (shape < AU_CURSOR_DEFAULT || shape > AU_CURSOR_RESIZE_VERTICAL) shape = AU_CURSOR_DEFAULT;
	pthread_mutex_lock(&g->mu);
	if (g->ptr && g->focus == w && g->cursor_surface && g->cursors[shape] && g->last_serial) {
		struct wl_cursor* c = g->cursors[shape];
		struct wl_cursor_image* image = c->images[0];
		struct wl_buffer* buffer = wl_cursor_image_get_buffer(image);
		if (buffer) {
			wl_pointer_set_cursor(g->ptr, g->last_serial, g->cursor_surface,
			                      (int32_t)image->hotspot_x, (int32_t)image->hotspot_y);
			wl_surface_attach(g->cursor_surface, buffer, 0, 0);
			wl_surface_damage(g->cursor_surface, 0, 0, image->width, image->height);
			wl_surface_commit(g->cursor_surface);
			wl_display_flush(g->dpy);
		}
	}
	pthread_mutex_unlock(&g->mu);
}

au_wl_win* au_wl_win_create(au_wl* g, const char* title, int lw, int lh, au_event_fn fn, void* user)
{
	struct au_wl_win* w = calloc(1, sizeof(*w));
	w->g = g; w->fn = fn; w->user = user; w->lw = lw; w->lh = lh;
	pthread_mutex_lock(&g->mu);
	w->surf = wl_compositor_create_surface(g->comp);
	wl_surface_set_user_data(w->surf, w);
	w->xs = xdg_wm_base_get_xdg_surface(g->wm, w->surf);
	xdg_surface_add_listener(w->xs, &xs_listener, w);
	w->top = xdg_surface_get_toplevel(w->xs);
	xdg_toplevel_add_listener(w->top, &top_listener, w);
	xdg_toplevel_set_title(w->top, title && *title ? title : "Aurora");
	xdg_toplevel_set_app_id(w->top, "org.aurora.interface-kit");
	wl_surface_commit(w->surf);
	wl_display_flush(g->dpy);
	pthread_mutex_unlock(&g->mu);
	/* the event thread dispatches the configure; wait for it (the first present needs the ack) */
	for (int i = 0; i < 200 && !w->configured; i++) { struct timespec ts = {0, 10 * 1000 * 1000}; nanosleep(&ts, NULL); }
	if (!w->configured) fprintf(stderr, "present_wl: no xdg_surface.configure within 2 s\n");
	g->nwins++;
	return w;
}

static void pop_configure(void* d, struct xdg_popup* p, int32_t x, int32_t y, int32_t w, int32_t h) { (void)d; (void)p; (void)x; (void)y; (void)w; (void)h; }
static void pop_done(void* d, struct xdg_popup* p)
{
	/* The compositor dismissed it. The app_server's BMenu has its own tracking thread that
	 * closes the popup itself, so telling it again would be a double close -- hence the flag,
	 * set only for popups that asked for a grab. A toolkit menu needs to know: without this it
	 * runs blind until its own timeout, which is how a dismissal looked like a hang. */
	(void)p;
	au_wl_win* w = d;
	if (w && w->notify_done && w->fn) w->fn(w->user, AU_EV_CLOSE, 0, 0);
}
static void pop_repos(void* d, struct xdg_popup* p, uint32_t t) { (void)d; (void)p; (void)t; }
static const struct xdg_popup_listener pop_listener = { pop_configure, pop_done, pop_repos };

/* A menu: an xdg_popup of `parent`, lw x lh, whose top-left sits at (x, y) in the parent's window coordinates. */
static au_wl_win* popup_create(au_wl* g, au_wl_win* parent, int x, int y, int lw, int lh,
				      au_event_fn fn, void* user, int request_grab)
{
	struct au_wl_win* w = calloc(1, sizeof(*w));
	w->g = g; w->fn = fn; w->user = user; w->lw = lw; w->lh = lh;
	pthread_mutex_lock(&g->mu);
	w->surf = wl_compositor_create_surface(g->comp);
	wl_surface_set_user_data(w->surf, w);
	w->xs = xdg_wm_base_get_xdg_surface(g->wm, w->surf);
	xdg_surface_add_listener(w->xs, &xs_listener, w);
	struct xdg_positioner* pos = xdg_wm_base_create_positioner(g->wm);
	xdg_positioner_set_size(pos, lw, lh);
	xdg_positioner_set_anchor_rect(pos, x, y, 1, 1);
	xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_TOP_LEFT);
	xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
	/* Flip first, then slide, so menus near an output edge remain fully visible. */
	xdg_positioner_set_constraint_adjustment(pos,
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
		XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
	w->pop = xdg_surface_get_popup(w->xs, parent->xs, pos);
	xdg_positioner_destroy(pos);
	xdg_popup_add_listener(w->pop, &pop_listener, w);
	if (request_grab || g->popup_grab) {
		w->notify_done = 1;
		uint32_t serial = g->popup_serial;
		if (!serial && parent) serial = parent->popup_grab_serial;
		if (g->seat && serial) {
			xdg_popup_grab(w->pop, g->seat, serial);
			w->popup_grab_serial = serial;
			if (g->popup_serial == serial) g->popup_serial = 0;
		}
		else if (getenv("AURORA_UI_TRACE"))
				fprintf(stderr, "present_wl: popup grab skipped (seat=%p press_serial=%u)\n",
					(void*)g->seat, g->popup_serial);
	}
	wl_surface_commit(w->surf);
	wl_display_flush(g->dpy);
	pthread_mutex_unlock(&g->mu);
	for (int i = 0; i < 200 && !w->configured; i++) { struct timespec ts = {0, 10 * 1000 * 1000}; nanosleep(&ts, NULL); }
	if (!w->configured) fprintf(stderr, "present_wl: no xdg_surface.configure for a popup within 2 s\n");
	g->nwins++;
	return w;
}

au_wl_win* au_wl_popup_create(au_wl* g, au_wl_win* parent, int x, int y, int lw, int lh,
				      au_event_fn fn, void* user)
{
	return popup_create(g, parent, x, y, lw, lh, fn, user, 0);
}

au_wl_win* au_wl_popup_create_grabbed(au_wl* g, au_wl_win* parent, int x, int y, int lw, int lh,
					      au_event_fn fn, void* user)
{
	return popup_create(g, parent, x, y, lw, lh, fn, user, 1);
}

/* Take an explicit grab for a popup: without it the compositor gives the popup no keyboard focus
 * and does not route the pointer to it exclusively, so a menu draws but cannot be driven. It is
 * opt-in because a grab changes how a click outside a popup behaves. Must be called before the
 * popup's first commit is answered, which
 * is why it takes the lock itself rather than relying on the caller's ordering. */
void au_wl_popups_grab(au_wl* g, int on) { if (g) g->popup_grab = on ? 1 : 0; }

void au_wl_popup_grab(au_wl_win* w)
{
	if (!w || !w->pop) return;
	au_wl* g = w->g;
	pthread_mutex_lock(&g->mu);
	if (g->seat && g->popup_serial) {
		xdg_popup_grab(w->pop, g->seat, g->popup_serial);
		g->popup_serial = 0;
	}
	wl_display_flush(g->dpy);
	pthread_mutex_unlock(&g->mu);
}

int au_wl_win_present(au_wl_win* w, const uint32_t* argb, int pw, int ph, int bscale)
{
	au_wl* g = w->g;
	if (w->destroyed || !w->configured) return -1;
	size_t stride = (size_t)pw * 4, size = stride * ph;
	int fd = memfd_create("aurora-frame", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0) return -1;
	void* mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED) { close(fd); return -1; }
	memcpy(mem, argb, size);
	pthread_mutex_lock(&g->mu);
	struct wl_shm_pool* pool = wl_shm_create_pool(g->shm, fd, (int32_t)size);
	/* Keep the alpha channel end-to-end for clients that opted into per-pixel transparency.
	 * Opaque UI canvases still write alpha=255, so their appearance is unchanged. */
	struct wl_buffer* b = wl_shm_pool_create_buffer(pool, 0, pw, ph, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	struct buf* x = malloc(sizeof(*x));
	x->b = b; x->mem = mem; x->size = size;
	wl_buffer_add_listener(b, &buffer_listener, x);
	wl_surface_set_buffer_scale(w->surf, bscale);
	wl_surface_attach(w->surf, b, 0, 0);
	wl_surface_damage_buffer(w->surf, 0, 0, pw, ph);
	wl_surface_commit(w->surf);
	w->has_presented = 1;
	(void)atlas_panel_publish_locked(w);
	wl_display_flush(g->dpy);
	pthread_mutex_unlock(&g->mu);
	close(fd);
	return 0;
}

int au_wl_win_present_damage(au_wl_win* w, const uint32_t* argb, int pw, int ph, int bscale,
                             const int* rects, int nrects)
{
	au_wl* g = w->g;
	if (w->destroyed || !w->configured) return -1;
	const size_t stride = (size_t)pw * 4, size = stride * ph;

	pthread_mutex_lock(&g->mu);

	/* Pick a buffer the compositor has handed back. Two is enough for a single surface: one
	 * on screen, one to draw into. If both are still held we fall through to the slow path
	 * rather than block, because stalling a frame is worse than one extra allocation. */
	struct pbuf* p = NULL;
	for (int i = 0; i < 2; i++) {
		struct pbuf* c = &w->pool[i];
		if (c->busy) continue;
		if (c->b && (c->w != pw || c->h != ph)) pbuf_drop(c);	/* a resize invalidates it */
		p = c;
		break;
	}
	if (p && !p->b) {
		const int fd = memfd_create("aurora-ui-frame", MFD_CLOEXEC);
		if (fd >= 0 && ftruncate(fd, size) == 0) {
			void* mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			if (mem != MAP_FAILED) {
				struct wl_shm_pool* pool = wl_shm_create_pool(g->shm, fd, (int32_t)size);
				p->b = wl_shm_pool_create_buffer(pool, 0, pw, ph, (int32_t)stride,
				                                 WL_SHM_FORMAT_ARGB8888);
				wl_shm_pool_destroy(pool);
				p->mem = mem; p->size = size; p->w = pw; p->h = ph;
				owed_all(p);	/* a fresh memfd is zero: it holds no earlier frame */
				wl_buffer_add_listener(p->b, &pbuf_listener, p);
			}
		}
		if (fd >= 0) close(fd);
	}
	if (!p || !p->b) {
		/* The one-shot path presents a whole new buffer, so both slots now miss this
		 * frame's damage as surely as if we had written to the other one. */
		owed_add(&w->pool[0], rects, nrects);
		owed_add(&w->pool[1], rects, nrects);
		pthread_mutex_unlock(&g->mu);
		return au_wl_win_present(w, argb, pw, ph, bscale);	/* no pooled buffer: one-shot */
	}

	/* Copy what changed, plus what this slot missed while the other one was in use. This is
	 * where damage tracking pays: a hover that restyles one row copies that row's scanlines,
	 * not the window. The backlog is what keeps that honest across the two slots. */
	const int full = (nrects <= 0 || !rects || p->owes_all);
	if (full) {
		memcpy(p->mem, argb, size);
	} else {
		pbuf_copy_rects(p, argb, pw, ph, stride, p->owed, p->nowed);
		pbuf_copy_rects(p, argb, pw, ph, stride, rects, nrects);
	}

	p->busy = 1;
	wl_surface_set_buffer_scale(w->surf, bscale);
	wl_surface_attach(w->surf, p->b, 0, 0);
	/* Damage is how this buffer differs from what the compositor last saw, which is the other
	 * slot: this frame's rects AND the backlog, the same set that was copied. */
	if (full) {
		wl_surface_damage_buffer(w->surf, 0, 0, pw, ph);
	} else {
		for (int i = 0; i < p->nowed; i++)
			wl_surface_damage_buffer(w->surf, p->owed[i * 4], p->owed[i * 4 + 1],
			                         p->owed[i * 4 + 2], p->owed[i * 4 + 3]);
		for (int i = 0; i < nrects; i++)
			wl_surface_damage_buffer(w->surf, rects[i * 4], rects[i * 4 + 1],
			                         rects[i * 4 + 2], rects[i * 4 + 3]);
	}
	/* This slot is now current, and the other one has just fallen behind by this frame. */
	p->nowed = 0;
	p->owes_all = 0;
	owed_add(&w->pool[p == &w->pool[0] ? 1 : 0], rects, nrects);
	wl_surface_commit(w->surf);
	w->has_presented = 1;
	(void)atlas_panel_publish_locked(w);
	wl_display_flush(g->dpy);
	pthread_mutex_unlock(&g->mu);
	return 0;
}

void au_wl_win_set_key_fn(au_wl_win* w, au_key_fn fn) { w->kfn = fn; }
void au_wl_win_accept_uri_drop(au_wl_win* w, int accept)
{
	if (!w) return;
	au_wl* g = w->g;
	pthread_mutex_lock(&g->mu);
	if (g->dnd_offer && g->dnd_win == w && g->dnd_uri && !w->destroyed) {
		wl_data_offer_accept(g->dnd_offer, g->dnd_serial, accept ? "text/uri-list" : NULL);
		g->dnd_accepted = accept ? 1 : 0;
		wl_display_flush(g->dpy);
	}
	if (dnd_trace()) fprintf(stderr, "present_wl: ui accept request win=%p uri=%d accept=%d active=%d\n",
		(void*)w, g->dnd_uri, accept, g->dnd_offer != NULL);
	pthread_mutex_unlock(&g->mu);
}
int au_wl_win_take_uri_drop(au_wl_win* w, char* out, size_t cap)
{
	if (!w || !out) return -1;
	au_wl* g = w->g;
	pthread_mutex_lock(&g->mu);
	size_t n = w->dnd_payload_len;
	int result = n + 1 > cap ? -1 : (int)n;
	if (result >= 0) { if (n) memcpy(out, w->dnd_payload, n); out[n] = 0; }
	free(w->dnd_payload); w->dnd_payload = NULL; w->dnd_payload_len = 0;
	pthread_mutex_unlock(&g->mu);
	return result;
}

void au_wl_win_destroy(au_wl_win* w)
{
	au_wl* g = w->g;
	pthread_mutex_lock(&g->mu);
	w->destroyed = 1;
	if (g->dnd_win == w) {
		offer_destroy(g, g->dnd_offer);
		g->dnd_offer = NULL; g->dnd_win = NULL; g->dnd_uri = g->dnd_accepted = 0;
	}
	if (g->focus == w) g->focus = NULL;
	if (g->kfocus == w) { g->kfocus = NULL; g->rep_key = 0; }
	/* Drop pooled buffers before the surface: a wl_buffer outliving its surface is legal but
	 * its release never arrives, so the mapping would leak for the life of the process. */
	pbuf_drop(&w->pool[0]);
	pbuf_drop(&w->pool[1]);
	if (w->atlas_panel) aurora_atlas_panel_v1_destroy(w->atlas_panel);
	if (w->pop) xdg_popup_destroy(w->pop);
	if (w->top) xdg_toplevel_destroy(w->top);
	xdg_surface_destroy(w->xs);
	wl_surface_destroy(w->surf);
	free(w->dnd_payload); w->dnd_payload = NULL;
	wl_display_flush(g->dpy);
	pthread_mutex_unlock(&g->mu);
}
