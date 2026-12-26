#include <Clipboard.h>
#include <Message.h>

#include "../clipboard_backend.h"
#include "server.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace {
bool gHasText = false;
std::string gText;

int has_text() { return gHasText ? 1 : 0; }

int get_text(char* buffer, int capacity)
{
	if (!gHasText || !buffer || capacity <= 1) return 0;
	const size_t n = std::min(gText.size(), static_cast<size_t>(capacity - 1));
	memcpy(buffer, gText.data(), n);
	buffer[n] = '\0';
	return static_cast<int>(n);
}

int set_text(const char* text)
{
	if (!text) return 0;
	gText = text;
	gHasText = true;
	return 1;
}

bool expect(bool condition, const char* message)
{
	if (condition) return true;
	fprintf(stderr, "clipboard bridge: %s\n", message);
	return false;
}

bool contains_text(BClipboard* clipboard, const std::string& expected)
{
	const void* bytes = nullptr;
	ssize_t size = 0;
	if (clipboard->Data()->FindData("text/plain", B_MIME_TYPE, &bytes, &size) != B_OK ||
		size < 0 || static_cast<size_t>(size) != expected.size()) return false;
	return size == 0 || (bytes && memcmp(bytes, expected.data(), expected.size()) == 0);
}
}  // namespace

int main()
{
	// Initialize the normal appserver first; the test backend then stands in for its Wayland selection.
	(void)aurora::appserver_port();
	aurora::clipboard_install_backend(has_text, get_text, set_text);
	BClipboard* clipboard = be_clipboard;
	int checks = 0;
	bool ok = true;

	gHasText = true;
	gText = "copied from host";
	ok &= expect(clipboard->SystemCount() > 0, "host text should enable Paste"); ++checks;
	ok &= expect(clipboard->Lock(), "Lock should succeed for host text"); ++checks;
	ok &= expect(contains_text(clipboard, gText), "Lock should import the offered text/plain payload"); ++checks;
	clipboard->Unlock();

	gText = "updated by another app";
	ok &= expect(clipboard->Lock(), "Lock should refresh changed host text"); ++checks;
	ok &= expect(contains_text(clipboard, gText), "Lock should replace stale text with the current selection"); ++checks;
	clipboard->Unlock();

	gHasText = false;
	ok &= expect(clipboard->SystemCount() == 0, "cleared host selection should disable Paste"); ++checks;
	ok &= expect(clipboard->Lock(), "Lock should accept an empty host selection"); ++checks;
	ok &= expect(clipboard->Data()->IsEmpty(), "clearing the host selection should discard bridged text"); ++checks;
	clipboard->Unlock();

	const char local[] = "copied from Haiku";
	ok &= expect(clipboard->Lock(), "Lock should succeed before copying local text"); ++checks;
	ok &= expect(clipboard->Clear() == B_OK, "Clear should succeed while locked"); ++checks;
	ok &= expect(clipboard->Data()->AddData("text/plain", B_MIME_TYPE, local, sizeof(local) - 1) == B_OK,
		"Haiku text/plain data should be accepted"); ++checks;
	ok &= expect(clipboard->Commit() == B_OK, "Commit should publish the local selection"); ++checks;
	ok &= expect(gHasText && gText == local, "Commit should publish text to the shared selection backend"); ++checks;
	clipboard->Unlock();

	ok &= expect(clipboard->Lock(), "Lock should succeed before clearing the selection"); ++checks;
	ok &= expect(clipboard->Clear() == B_OK && clipboard->Commit() == B_OK,
		"committing an empty clipboard should succeed"); ++checks;
	ok &= expect(gHasText && gText.empty(), "an empty committed clipboard should clear stale external text"); ++checks;
	clipboard->Unlock();

	fprintf(ok ? stdout : stderr, "%d clipboard bridge checks, %s\n", checks, ok ? "passed" : "failed");
	return ok ? 0 : 1;
}
