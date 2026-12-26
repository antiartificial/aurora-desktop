# Atlas media preview boundary

Atlas's preview panel produces text previews locally and bounded raster thumbnails
through isolated `org.aurora.magick` and `org.aurora.ffmpeg` services. The toolkit
contract in `kits/ui/preview_provider.h` provides the asynchronous request,
cancellation, stale-result filtering, and bounded display reply shape. Its
`UnavailableProvider` reports `Unsupported` explicitly when no decoder is
installed.

## Video frame selection

Yes. In the Preview pane or Quick Look, select a video, move the timeline
scrubber to the frame you want, and activate **Preview frame**. The scrubber
covers the whole clip: 50% selects its temporal midpoint, while any other
position selects that timestamp, including frames in the middle. For a
four-second clip, for example, 60% requests 2.4 seconds. Keyboard seeking is
available with Left/Down and Right/Up for fine steps, PageDown/PageUp for 20%
steps, and Home/End for the clip boundaries.

Seeking is on demand: moving the scrubber does not decode every intermediate
position. The requested timestamp is kept at millisecond precision; for
variable-frame-rate media, FFmpeg may return the frame at or immediately before
that timestamp. Masonry uses an automatic midpoint thumbnail. To choose a
different frame, select the video and use the shared Preview pane or Quick Look;
per-card Masonry timestamp overrides are not currently exposed.

**Milestone status (2026-11-12):** arbitrary timestamp extraction is implemented
and service-validated with synthetic MP4/WebM and real MP4 media. The 135-frame
Atlas walkthrough records midpoint and later-time selection in both preview
surfaces, and `harness/atlas-drop-preview` covers isolated dropped-file decode,
allow/deny, host-path redaction, and release. Remaining work is live acceptance
with user media and the pointer-driven dropped-file approval, browse, preview,
and release flow. Frame extraction itself is not outstanding.

## Dropped-file access

Atlas can browse a file or folder after the compositor's powerbox flow mounts it read-only
under `/run/aurora/drops/`. The selected entry can be previewed through the controller, which
resolves the guest path against that window's live drop records before asking an isolated decoder
to read it. The Atlas context menu now includes **Release dropped access** for entries in a drop.
That request is authenticated as the running Atlas window and the controller resolves the drop ID
from its own table; Atlas cannot choose another window's drop or submit a host path. Releasing an
entry revokes the entire originating drop mount, including a folder's descendants. The UI-triggered
release flow still needs hands-on acceptance in a live compositor session.
If the adapter cannot unmount a drop, the controller keeps its record and capability live and
returns the failure, so the operator can retry instead of losing track of still-mounted access.
Preview, manual release, and window teardown serialize per drop. Teardown also waits for an
already-admitted mount request to record or clean up its mount, then makes a final unmount attempt
before destroying the window domain.

## Access rule

A preview request may read a file only when that file is covered by the
decoder app's declared read-only path capability. The preview path does not
mint a grant, convert a read/write grant into a broader grant, or authorize an
arbitrary host path. Atlas currently limits media Quick Look to canonical
regular files under `~/Pictures` or `~/Videos`, matching those decoder
capabilities; unsupported locations receive an explicit scope message.
Powerbox drop paths under `/run/aurora/drops/` use `registry.media.preview@v1`.
Atlas sends only the guest path and media kind. The controller resolves the
path against that window's live drop records, confines directory symlinks to
the originally dropped root, and requests operator approval for that exact file
and isolated decoder on first use. Approval is remembered only while the drop
is live; each decode still uses a fresh, single-use, read-only ticket. Host
paths and invoke grant records are not returned to Atlas. Browsing and opening
the dropped file remain governed by the original Atlas drop grant.

## Worker boundary

The controller validates the app, verb, accepted MIME type, and read-only path
grant before executing each decoder verb in an isolated domain. The decoder
receives the granted input file and no network capability; Atlas makes no host
fallback if isolation is unavailable. The ImageMagick and FFmpeg wrappers cap
source size, dimensions or pixel output, memory, CPU and wall time, threads,
and temporary output. PDF rendering uses Poppler inside the same isolated
domain and renders only page one. Atlas never runs a media decoder directly on
user input.

## Response shape

The UI contract carries a generation, status, title/message, and either bounded
RGBA8 pixels or bounded text. The provider must return the same generation,
complete at most once, and ignore or cancel stale work after selection changes.
The UI thread must receive completion through `Window::Defer`; decoder work,
bus calls, and cache-key metadata reads (`stat`) must never block the window loop.
Cache lookup and hits also run on the provider worker, so a slow mount cannot
stall selection just because a thumbnail may already be cached. Errors and
unsupported formats are ordinary `Unsupported` or `Failed` replies, not empty
successful previews.

Theme PNG icons follow the same nonblocking rule: visible rows schedule at most
eight workers, which resolve and validate the theme path, compute the
file-version key, read the disk cache, then submit a miss to the isolated
provider. Atlas theme SVG icons use that bounded worker queue to resolve, read
at most 1 MiB, and parse the restricted vector subset. Parsed vectors are
immutable and shared with the Atlas render path, which only looks them up in
memory. The toolkit retains its legacy path-based SVG option for other callers.
Scrolled-away Atlas requests are discarded. Theme index loading and parsing run
on a joined background worker, and the index read is capped at 64 KiB before
parsing so an oversized file cannot force an unbounded read or allocation.

The toolkit's `Selection` coordinator accepts a dispatch hook for this handoff.
Its generation gate is synchronized, and it checks again when the dispatched
completion runs, so changing selection or closing Quick Look suppresses a reply
already queued for the UI. Atlas uses the full-request overload for the single
Preview/Quick Look decode, converts pixels on the provider worker, and defers
the final state update through `Window::Defer`; Masonry keeps its separate
concurrent request queue. The full request preserves video timestamps and
delegated-drop routing while the coordinator assigns its own generation.

The bus-backed provider owns two long-lived workers and a 64-request pending
limit. This bounds bus clients and decoder invocations when a large gallery
requests many visible thumbnails at once; excess work returns an explicit busy
reply and can be requested again as rows become visible. Cancellation removes
queued work immediately. For an in-flight request, the provider interrupts its
bus call without taking a lock held during the wait, then lets that worker
finish its own connection cleanup. A late selection-preview response is
discarded by the coordinator's generation gate. Provider shutdown interrupts
active calls and joins both workers.

The theme index itself is optional and is read and parsed on a joined background
worker. The worker caps the input at 64 KiB before parsing and falls back to
procedural icons if the theme is missing, malformed, or the worker cannot be
started. This keeps startup and drawing responsive without making theme files a
requirement for browsing.

## Current implementation and remaining media types

**Video frame selection:** Yes. Quick Look and the Preview pane open on the clip
midpoint. Both expose a timeline scrubber to choose any point from the start to
the end of the clip, including a point somewhere in the middle, then **Preview
frame** decodes that selection. Scrubbing is deliberately preview-on-demand, so
dragging the control does not launch a decoder request for every pointer update.
The scrubber starts at 50% (halfway through the clip); drag it to 60% for a point
just past the middle, or to any other position, and activate **Preview frame**.
The selected time is sent as `at` to `frame.thumbnail@v1`; the response includes
the clip duration and selected frame timestamp. Synthetic MP4/WebM and real MP4
service checks cover midpoint and selected-time extraction; trying it with user
media in a live Atlas window remains an acceptance check. The scrubber also
supports keyboard seeking: Left/Down and Right/Up move by 0.1%, PageDown/PageUp
by 20%, and Home/End jump to the start/end. The generic slider keeps its 5%
arrow step; Atlas opts into the finer video step, covered by the `slider` toolkit
test. Seeking is timestamp-based, so variable-frame-rate media can return the
frame at or just before the requested time. Focused review in a live Atlas
window remains open.

Video extraction is timestamp-based, not limited to the midpoint: the scrubber
selects an arbitrary timestamp and Atlas decodes it only after **Preview frame**
is activated. A service fixture confirms that 1.2 seconds in a 2-second clip
(60%) returns a different frame from the midpoint.

`thumbnail@v1` decodes PNG, JPEG, GIF, WebP, and BMP in a dedicated isolated
domain. It is bus-attested, receives one exact read-only file, has no network,
and returns at most 256×256 RGBA. `pdf.thumbnail@v1` renders only the first
page through Poppler in that isolated domain and returns the same bounded
RGBA shape. Theme PNG icons use the narrower
`icon.rasterise@v1` verb; supported SVG theme entries are parsed by the toolkit's
restricted vector reader and unsupported SVG features fall back to procedural
icons.

`frame.thumbnail@v1` decodes one selected frame from MP4 or WebM with FFmpeg in
an isolated, read-only domain. With no `at` argument it selects the clip
midpoint (`duration / 2`); otherwise `at` is a non-negative time in seconds. The response
includes clip duration and selected frame time so Atlas can show a timeline and
keep the chosen position visible. The initial Quick Look requests the midpoint.
Atlas presents a normalized scrubber in both the right Preview pane and the
Quick Look page; moving it alone does not start repeated decodes, and the explicit
Preview frame action requests the selected timestamp. After the decoder returns,
the scrubber stays at the requested position even if FFmpeg reports a nearby
preceding frame; the status text reports the decoded timestamp separately.
The verb limits source bytes, memory, CPU time, wall time, threads, and
raw output size; the rawvideo encoder is restricted to one thread to fit the
memory limit. Its file protocol whitelist blocks network URLs.
For dropped files, the controller checks that the guest path belongs to the
calling Atlas window's live drop and invokes the same bounded isolated verbs
using a one-file read ticket. Releasing the drop removes the remembered
approval and prevents further previews through that mount. An in-flight decode
holds only its own drop's release lock: releasing that same drop waits for the
bounded read to finish, while releasing another drop remains independent.

Atlas's surface grant chip is populated by controllerd from the app's validated
manifest when a domain publishes its surface. The app's own payload cannot hide
or invent a grant. The headless controller-launched walkthrough currently shows
both declared grants (Wayland and the fixture's read-only directory) on the
surface strip; this demonstrates the metadata path, while live visual review
remains part of the acceptance checklist.

The PDF worker requires Poppler to be present in the isolated Linux `/usr` mount;
missing tools produce an explicit failure, never a host-side fallback. Neither
format is decoded in Atlas's own process. The preview contract currently allows
only 256×256 output and 64 MiB video input. The synthetic two-second fixture
defaults to one second, and requesting 1.2 seconds (60% through the clip) returns
different pixels. This verifies selecting a point inside the clip, not only its
midpoint or an endpoint.
To add a real MP4 under the same size limit, run
`AURORA_FFMPEG_REVIEW_VIDEO=/path/to/clip.mp4 apps/ffmpeg/demo.sh`; the demo copies
it into its temporary fixture home and checks the midpoint, a selected timestamp
at 75% of the measured duration, and the isolated RGBA response. The isolated
FFmpeg demo also exercises six-second MP4 and WebM fixtures, verifying midpoint
behavior and selected frames after the midpoint. `apps/ffmpeg/demo.sh` completed
all 13 steps on 2026-11-11. The UI component preview suite also passes all 60
golden images; snapshots render with motion disabled, while live tree reveals
and chevrons use the shared Directory motion policy. The real-clip check passed again
on 2026-11-11 with a 30.2067 s 1080p MP4 (midpoint 15.103333 s; selected 22.655 s),
including a distinct bounded RGBA result for the selected frame. Hands-on review
of the scrubber and Quick Look in a live Atlas session remains acceptance work.
The live controller session mounted the walkthrough MP4 read-only into its
Atlas window at `/run/aurora/drops/1/atlas.mp4` and successfully released it.
This checks the controller's running-window mount lifecycle; host pointer drop
delivery, Atlas auto-browse, dropped-media approval/preview, and UI-triggered
release remain acceptance work.
