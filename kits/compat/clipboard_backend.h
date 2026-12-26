#pragma once

namespace aurora {

using ClipboardHasText = int (*)();
using ClipboardGetText = int (*)(char* buffer, int capacity);
using ClipboardSetText = int (*)(const char* utf8);

// The appserver installs callbacks for its per-process Wayland connection at startup.
// The Interface Kit clipboard remains usable without an appserver or compositor.
void clipboard_install_backend(ClipboardHasText has_text, ClipboardGetText get_text,
                               ClipboardSetText set_text);
int appserver_clipboard_has_text();
int appserver_clipboard_get_text(char* buffer, int capacity);
int appserver_clipboard_set_text(const char* utf8);
// Called by the appserver when Wayland reports a new system clipboard selection.
void clipboard_notify_system_changed();

}  // namespace aurora
