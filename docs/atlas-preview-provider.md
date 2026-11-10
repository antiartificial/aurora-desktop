# Atlas image and PDF preview boundary

Atlas's preview panel currently produces text previews locally. Image and PDF
previews stay unavailable until an isolated decoder is deployed. The toolkit
contract in `kits/ui/preview_provider.h` provides the asynchronous request,
cancellation, stale-result filtering, and bounded display reply shape. Its
`UnavailableProvider` reports `Unsupported` explicitly when no decoder is
installed.

## Access rule

A preview request may read a file only when that file is already covered by an
existing read-only path grant for the requesting app. The preview path does not
mint a grant, convert a read/write grant into a broader grant, or authorize an
arbitrary host path. If the requesting app has no matching read-only grant, the
service must refuse the request. Atlas running as a session utility with no
manifest grants therefore cannot ask the decoder to read arbitrary files; a
future product flow would need to provide a file through an existing approved
read-only capability before previewing it.

## Worker boundary

The controller-facing service should validate the caller identity and the
requested media kind, resolve the requested file under an existing read-only
grant, and pass only that file into a dedicated decoder domain. The mount must
be read-only and limited to the one file. The worker must not receive the bus
socket, network access, other host paths, or write access to the source.

The worker should run with enforced memory, process-count, and CPU/time limits.
The service must cap source bytes, decoded dimensions, total output pixels,
text bytes, and response size before accepting a result. It should start with a
small allowlist of tested image formats. PDF support should be added only with
an isolated parser/renderer that can enforce the same limits; the host process
must not call a PDF utility directly on user input.

## Response shape

The UI contract carries a generation, status, title/message, and either bounded
RGBA8 pixels or bounded text. The provider must return the same generation,
complete at most once, and ignore or cancel stale work after selection changes.
The UI thread must receive completion through `Window::Defer`; decoder work and
bus calls must never block the window loop. Errors and unsupported formats are
ordinary `Unsupported` or `Failed` replies, not empty successful previews.

## Why the service is not enabled yet

The repository has no `preview@v1` service or packaged decoder worker. The
existing `apps/ffmpeg/cmd/mediacheck` image path is a test utility that decodes
host-side bytes; it is not a sandboxed preview worker and is not suitable for
production preview. The controller can run commands in domains, but no current
protocol proves that an arbitrary path requested by a window is already within
that window's read-only grants. Passing a path string to a decoder without that
check would widen file access. Until the grant check and worker packaging land,
Atlas keeps image/PDF preview unavailable and never falls back to in-process
decoding.
