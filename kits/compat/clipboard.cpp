/*
 * BClipboard shim backed by the appserver and Wayland's plain-text selection.
 *
 * Rich BMessage clipboard payloads remain local to a process. The system clipboard also publishes and reads the
 * text/plain flavour through the same Wayland connection as the appserver, so ordinary text copy/paste crosses
 * Haiku apps, Aurora apps, and the host desktop. Clipboard watchers receive B_CLIPBOARD_CHANGED for local commits
 * and changes to the host selection.
 */
#include <Clipboard.h>
#include <Message.h>
#include "clipboard_backend.h"
#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <string.h>
#include <stdlib.h>
#include <vector>
#include <condition_variable>
#include <deque>
#include <set>
#include <thread>
#include <new>

namespace {
std::mutex gMu;
std::mutex gBackendMu;
struct Backend {
	aurora::ClipboardHasText hasText = nullptr;
	aurora::ClipboardGetText getText = nullptr;
	aurora::ClipboardSetText setText = nullptr;
} gBackend;
struct Slot { BMessage data; uint32 count = 0; bool textBridge = false; };
std::map<std::string, Slot>& slots() { static std::map<std::string, Slot> m; return m; }
struct Watcher { std::string name; BMessenger target; };
struct WatcherService {
	std::mutex mu;
	std::vector<Watcher> watchers;
	std::deque<std::string> notifications;
	std::set<std::string> queued;
	std::condition_variable cv;
	bool thread_started = false;
};
constexpr int32 kClipboardTextLimit = 16 * 1024 * 1024;

WatcherService* WatcherState()
{
	// The event thread is process-lifetime. Keeping its queue alive through static teardown prevents
	// a late Wayland selection event from touching already-destroyed mutexes and containers.
	static WatcherService* state = []() noexcept -> WatcherService* {
		try { return new(std::nothrow) WatcherService; }
		catch (...) { return nullptr; }
	}();
	return state;
}

void NotificationLoop(WatcherService* state)
{
	std::unique_lock<std::mutex> lock(state->mu);
	for (;;) {
		state->cv.wait(lock, [state] { return !state->notifications.empty(); });
		std::string name = std::move(state->notifications.front());
		state->notifications.pop_front();
		state->queued.erase(name);
		std::vector<BMessenger> targets;
		for (const Watcher& watcher : state->watchers)
			if (watcher.name == name) {
				try { targets.push_back(watcher.target); }
				catch (...) { break; }
			}
		lock.unlock();
		BMessage changed(B_CLIPBOARD_CHANGED);
		for (const BMessenger& target : targets) {
			if (!target.IsValid()) continue;
			// A full or stopped target must not stall the Wayland event thread that queued this notice.
			(void)target.SendMessage(&changed, (BHandler*)NULL, 100000);
		}
		lock.lock();
		state->watchers.erase(std::remove_if(state->watchers.begin(), state->watchers.end(),
			[](const Watcher& watcher) { return !watcher.target.IsValid(); }), state->watchers.end());
	}
}

void QueueNotification(const std::string& name)
{
	WatcherService* state = WatcherState();
	if (!state) return;
	std::lock_guard<std::mutex> lock(state->mu);
	if (state->watchers.empty()) return;
	try {
		if (!state->queued.insert(name).second) return;
		state->notifications.push_back(name);
	} catch (...) {
		state->queued.erase(name);
		return;
	}
	state->cv.notify_one();
}
}

namespace aurora {
void clipboard_install_backend(ClipboardHasText has_text, ClipboardGetText get_text,
							   ClipboardSetText set_text)
{
	std::lock_guard<std::mutex> g(gBackendMu);
	gBackend = Backend{has_text, get_text, set_text};
}

int appserver_clipboard_has_text()
{
	ClipboardHasText call;
	{ std::lock_guard<std::mutex> g(gBackendMu); call = gBackend.hasText; }
	return call ? call() : -1;
}

int appserver_clipboard_get_text(char* buffer, int capacity)
{
	ClipboardGetText call;
	{ std::lock_guard<std::mutex> g(gBackendMu); call = gBackend.getText; }
	return call ? call(buffer, capacity) : 0;
}

int appserver_clipboard_set_text(const char* utf8)
{
	ClipboardSetText call;
	{ std::lock_guard<std::mutex> g(gBackendMu); call = gBackend.setText; }
	return call ? call(utf8) : 0;
}

void clipboard_notify_system_changed()
{
	QueueNotification("system");
}
}  // namespace aurora

BClipboard* be_clipboard = new BClipboard("system");

BClipboard::BClipboard(const char* name, bool) : _reserved0(0), fData(new BMessage), fLock("clipboard"), fCount(0), fName(strdup(name ? name : "system"))
{
	std::lock_guard<std::mutex> g(gMu);
	slots()[fName];
}
BClipboard::~BClipboard() { delete fData; free(fName); }
const char* BClipboard::Name() const { return fName; }
uint32 BClipboard::LocalCount() const { return fCount; }
uint32 BClipboard::SystemCount() const
{
	uint32 local = 0;
	bool bridged = false;
	{
		std::lock_guard<std::mutex> g(gMu);
		const Slot& s = slots()[fName];
		local = s.count;
		bridged = s.textBridge;
	}
	if (strcmp(fName, "system") != 0) return local;
	const int external = aurora::appserver_clipboard_has_text();
	if (external > 0) return local ? local : 1;
	if (external == 0 && bridged) return 0;
	return local;
}
status_t BClipboard::StartWatching(BMessenger target)
{
	if (!target.IsValid()) return B_BAD_VALUE;
	WatcherService* state = WatcherState();
	if (!state) return B_NO_MEMORY;
	std::lock_guard<std::mutex> lock(state->mu);
	for (const Watcher& watcher : state->watchers)
		if (watcher.name == fName && watcher.target == target) return B_OK;
	if (!state->thread_started) {
		try {
			std::thread(NotificationLoop, state).detach();
			state->thread_started = true;
		} catch (...) {
			return B_NO_MEMORY;
		}
	}
	try { state->watchers.push_back(Watcher{fName, target}); }
	catch (...) { return B_NO_MEMORY; }
	return B_OK;
}

status_t BClipboard::StopWatching(BMessenger target)
{
	if (!target.IsValid()) return B_BAD_VALUE;
	WatcherService* state = WatcherState();
	if (!state) return B_ERROR;
	std::lock_guard<std::mutex> lock(state->mu);
	const auto it = std::find_if(state->watchers.begin(), state->watchers.end(), [&](const Watcher& watcher) {
		return watcher.name == fName && watcher.target == target;
	});
	if (it == state->watchers.end()) return B_ERROR;
	state->watchers.erase(it);
	return B_OK;
}
bool BClipboard::Lock() { if (!fLock.Lock()) return false; _DownloadFromSystem(); return true; }
void BClipboard::Unlock() { fLock.Unlock(); }
bool BClipboard::IsLocked() const { return fLock.IsLocked(); }
status_t BClipboard::Clear() { if (!_AssertLocked()) return B_NOT_ALLOWED; fData->MakeEmpty(); return B_OK; }
status_t BClipboard::Commit() { return Commit(false); }
status_t BClipboard::Commit(bool failIfChanged)
{
	if (!_AssertLocked()) return B_NOT_ALLOWED;
	{
		std::lock_guard<std::mutex> g(gMu);
		Slot& s = slots()[fName];
		if (failIfChanged && s.count != fCount) return B_ERROR;
		s.data = *fData; fCount = ++s.count;
		s.textBridge = false;
	}
	if (strcmp(fName, "system") == 0) {
		const void* bytes = NULL;
		ssize_t size = 0;
		std::string text;
		if (fData->FindData("text/plain", B_MIME_TYPE, &bytes, &size) == B_OK && size >= 0 &&
			(size == 0 || bytes != NULL)) {
			if (size > 0 && size <= kClipboardTextLimit)
				text.assign(static_cast<const char*>(bytes), static_cast<size_t>(size));
		} else if (!fData->IsEmpty()) {
			// We do not advertise rich Haiku-only flavors to the Wayland clipboard. Publish an empty
			// text offer so the host cannot paste stale text left by a previous owner.
			text.clear();
		}
		const int published = aurora::appserver_clipboard_set_text(text.c_str());
		if (published > 0) {
			std::lock_guard<std::mutex> g(gMu);
			slots()[fName].textBridge = true;
		}
	}
	{
		QueueNotification(fName);
	}
	return B_OK;
}
status_t BClipboard::Revert() { if (!_AssertLocked()) return B_NOT_ALLOWED; return _DownloadFromSystem(true); }
BMessenger BClipboard::DataSource() const { return fDataSource; }
BMessage* BClipboard::Data() const { return _AssertLocked() ? fData : nullptr; }
void BClipboard::_ReservedClipboard1() {}
void BClipboard::_ReservedClipboard2() {}
void BClipboard::_ReservedClipboard3() {}
bool BClipboard::_AssertLocked() const { return fLock.IsLocked(); }
status_t BClipboard::_DownloadFromSystem(bool force)
{
	{
		std::lock_guard<std::mutex> g(gMu);
		Slot& s = slots()[fName];
		if (force || s.count != fCount) { *fData = s.data; fCount = s.count; }
	}
	if (strcmp(fName, "system") != 0) return B_OK;
	const int external = aurora::appserver_clipboard_has_text();
	if (external < 0) return B_OK;
	if (external == 0) {
		std::lock_guard<std::mutex> g(gMu);
		Slot& s = slots()[fName];
		if (s.textBridge) {
			fData->MakeEmpty();
			s.data = *fData;
			fCount = ++s.count;
			s.textBridge = false;
		}
		return B_OK;
	}
	std::vector<char> buffer(static_cast<size_t>(kClipboardTextLimit) + 1);
	const int length = aurora::appserver_clipboard_get_text(buffer.data(), static_cast<int>(buffer.size()));
	if (length < 0) return B_OK;
	BMessage incoming;
	if (incoming.AddData("text/plain", B_MIME_TYPE, buffer.data(), length) != B_OK) return B_OK;
	std::lock_guard<std::mutex> g(gMu);
	Slot& s = slots()[fName];
	const void* oldBytes = NULL;
	ssize_t oldSize = 0;
	const bool same = fData->FindData("text/plain", B_MIME_TYPE, &oldBytes, &oldSize) == B_OK &&
		oldSize == length && (length == 0 || (oldBytes && memcmp(oldBytes, buffer.data(), static_cast<size_t>(length)) == 0));
	if (!same) {
		*fData = incoming;
		s.data = incoming;
		fCount = ++s.count;
	}
	s.textBridge = true;
	return B_OK;
}
status_t BClipboard::_UploadToSystem() { return Commit(); }
