/* Presenter seam: where a finished frame goes. Wayland (present_wl.c) or nothing (tests read last_frame()). */
#ifndef AURORA_PRESENT_H
#define AURORA_PRESENT_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { AU_EV_CLOSE = 1, AU_EV_RESIZE = 2, AU_EV_POINTER_MOVE = 3, AU_EV_POINTER_BUTTON = 4, AU_EV_POINTER_LEAVE = 5, AU_EV_KEY = 8, AU_EV_WHEEL = 9, AU_EV_ATLAS_PANEL_POLICY = 10, AU_EV_DND_ENTER = 11, AU_EV_DND_MOTION = 12, AU_EV_DND_LEAVE = 13, AU_EV_DND_DROP = 14 };
/* a,b meaning: WHEEL: axis (0 vertical, 1 horizontal), value*256 in px. RESIZE: logical w,h. MOVE: x*256,y*256 logical. BUTTON: button(1=left), pressed(0/1). */
typedef void (*au_event_fn)(void* user, int kind, int a, int b);
/* Keyboard. AU_EV_ACTIVATE: a = 1 when the window gained keyboard focus, 0 when it lost it.
 * AU_EV_MODS: a = new modifier bits (AU_MOD_*), b = old ones. Keys arrive on the au_key_fn. */
enum { AU_EV_ACTIVATE = 6, AU_EV_MODS = 7 };
enum { AU_MOD_SHIFT = 1, AU_MOD_CTRL = 2, AU_MOD_ALT = 4, AU_MOD_LOGO = 8, AU_MOD_CAPS = 16, AU_MOD_NUM = 32 };
enum { AU_CURSOR_DEFAULT = 0, AU_CURSOR_POINTER = 1, AU_CURSOR_TEXT = 2,
	AU_CURSOR_RESIZE_HORIZONTAL = 3, AU_CURSOR_RESIZE_VERTICAL = 4 };
typedef struct {
	uint32_t evdev;		/* linux input code (KEY_*) */
	int pressed, repeat;
	uint32_t mods;		/* AU_MOD_* effective when the key went down/up */
	uint32_t raw_char;	/* the character without modifiers, as BeOS "raw_char" (special keys already mapped) */
	char utf8[8];		/* what the key types now (shift, caps and ctrl applied), NUL terminated; empty if nothing */
} au_key;
typedef void (*au_key_fn)(void* user, const au_key* k);

typedef struct au_wl au_wl;
typedef struct au_wl_win au_wl_win;

au_wl* au_wl_connect(void);					/* NULL when there is no compositor */
int au_wl_output_scale(au_wl*);
int au_wl_output_size(au_wl*, int* w, int* h);		/* logical size of the output; 0 if the compositor sent no mode */				/* integer wl_output scale, >= 1 */
au_wl_win* au_wl_win_create(au_wl*, const char* title, int logical_w, int logical_h, au_event_fn fn, void* user);
/* argb is px_w*px_h; buffer_scale tells the compositor how many device px make one logical px */
int au_wl_win_present(au_wl_win*, const uint32_t* argb, int px_w, int px_h, int buffer_scale);
au_wl_win* au_wl_popup_create(au_wl*, au_wl_win* parent, int x, int y, int logical_w, int logical_h, au_event_fn fn, void* user);
au_wl_win* au_wl_popup_create_grabbed(au_wl*, au_wl_win* parent, int x, int y, int logical_w, int logical_h, au_event_fn fn, void* user);
/* Make `child` a dialog of `parent` (xdg_toplevel.set_parent): the compositor centres it on its parent. */
// What the shell sees this window as. Without it every aurora::ui window is
// "org.aurora.interface-kit", so a surface descriptor can never bind to the app that published it.
void au_wl_win_set_app_id(au_wl_win*, const char* id);
void au_wl_win_set_title(au_wl_win*, const char* title);
/* Set the pointer cursor while this window owns pointer focus. Shape IDs are AU_CURSOR_*. */
void au_wl_win_set_cursor(au_wl_win*, int shape);

void au_wl_win_set_parent(au_wl_win* child, au_wl_win* parent);
void au_wl_win_set_key_fn(au_wl_win*, au_key_fn fn);
/* Accept/reject the current incoming text/uri-list offer for this window. */
void au_wl_win_accept_uri_drop(au_wl_win*, int accept);
/* Take the completed URI-list payload after AU_EV_DND_DROP. Returns its byte count, or -1 if
 * the caller's buffer is too small. The payload is consumed in either case. */
int au_wl_win_take_uri_drop(au_wl_win*, char* out, size_t capacity);
/* Submit bounded Atlas presentation hints for this window's own toplevel. A compositor without
 * the Atlas effect protocol ignores these calls. Coordinates are logical and surface-local. */
int au_wl_win_set_atlas_panel_state(au_wl_win*, int x, int y, uint32_t width, uint32_t height,
	uint32_t palette_seed, uint32_t image_count, uint32_t video_count, uint32_t document_count,
	uint32_t selected_x, uint32_t selected_y, uint32_t selected_count);
/* Read the last policy event delivered for this Atlas window. Returns 1 once the protocol object
 * has reported a policy, 0 before that or when this compositor has no Atlas panel protocol. */
int au_wl_win_get_atlas_panel_policy(au_wl_win*, int* enabled, uint32_t* region_milli,
	uint32_t* max_fps, uint32_t* strength_milli, uint32_t* motion);
void au_wl_win_destroy(au_wl_win*);

/* ---- additions for aurora::ui ------------------------------------------------------------
 * The app_server does not use these and its behaviour is unchanged.
 *
 * au_wl_wait: sleep until the event thread has dispatched something, or until timeout_ms.
 * Events already arrive on present_wl's own thread, so a toolkit's main loop needs to WAIT,
 * not spin. Returns 1 if woken by an event, 0 on timeout.
 *
 * au_wl_win_present_damage: like au_wl_win_present, but it reuses the window's shm buffers
 * instead of creating a memfd, pool and wl_buffer per frame, and it tells the compositor which
 * rectangles actually changed. The per-frame allocation is the expensive part at size: a
 * 1920x1200 window at scale 1.45 copies 19 MB every frame whether one pixel changed or not.
 * rects is nrects quadruples of {x, y, w, h} in BUFFER (device) pixels; nrects 0 damages all. */
int au_wl_wait(au_wl*, int timeout_ms);
/* Wake a thread sleeping in au_wl_wait, for worker completions that are not Wayland events. */
void au_wl_wake(au_wl*);

/* Deliver the secondary and middle buttons to this window, as AU_EV_POINTER_BUTTON with a = 2
 * (right) and a = 3 (middle). OFF by default, and that is deliberate: the app_server's own
 * handler ignores `a` and treats every button as B_PRIMARY_MOUSE_BUTTON, so forwarding these
 * unconditionally would make a right-click act as a left-click in every Haiku app. A toolkit
 * that distinguishes them opts in. */
void au_wl_win_extra_buttons(au_wl_win*, int on);

/* Popups created after this take an explicit xdg_popup.grab, which is what gives a menu keyboard
 * focus and exclusive pointer routing. OFF by default: the app_server's BMenu popups work
 * without one, and a grab changes what a click outside a popup does. */
void au_wl_popups_grab(au_wl*, int on);

/* ---- clipboard ---------------------------------------------------------------------------
 * Plain UTF-8 text only. A toolkit text field needs copy and paste and nothing more; richer
 * flavours are the compositor's clipboard story (ext_data_control and decision 0019's mediated
 * access), not a presenter's.
 *
 * au_clipboard_get_text blocks for up to ~200 ms waiting for the owner to write the pipe, and
 * returns the byte count, or 0 when there is no text offer. It is synchronous because a paste is
 * synchronous from the user's side; 200 ms is chosen to be under the threshold where a person
 * would read the delay as the program hanging rather than as the paste taking a moment. */
int au_clipboard_get_text(au_wl*, char* buf, int cap);
int au_clipboard_set_text(au_wl*, const char* utf8);
/* 1 when a text offer is current, 0 when there is no text offer, -1 without a Wayland connection. */
int au_clipboard_has_text(au_wl*);
typedef void (*au_clipboard_changed_fn)(void* user);
/* Called on the Wayland event thread with its presenter lock held when the current selection changes.
 * The callback must not call presenter APIs. */
void au_wl_set_clipboard_changed_callback(au_wl*, au_clipboard_changed_fn, void* user);
void au_wl_popup_grab(au_wl_win*);
int au_wl_win_present_damage(au_wl_win*, const uint32_t* argb, int px_w, int px_h,
                             int buffer_scale, const int* rects, int nrects);

#ifdef __cplusplus
}
#endif
#endif
