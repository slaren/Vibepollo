# Client-drawn cursor (cursor shapes)

A client that sends absolute positions — Nightjar's "Desktop pointer" mouse mode on Windows,
Linux and macOS, and its "Local cursor" touch mode on Android — can draw the pointer itself, so
it follows the hand with no round trip to the PC. Without help from the host it does not know
what the cursor looks like: the desktop client hides its own pointer and shows the PC's cursor
in the video, a full round trip behind, and the touch mode draws a plain arrow while the PC's
cursor may still show in the video.

The cursor-shape extension lets the host send its cursor image, hotspot and visibility over the
control stream, and leave the cursor out of the captured frames while the client draws it. The
client keeps sending absolute positions; there is no position message in either direction.

Vibepollo implements the host side on the KMS capture backend, so a Moonlight-compatible client
that speaks the extension draws the pointer locally with the PC's real cursor shapes.

## What the host advertises

Two fields, both required by the client:

- `serverinfo` (`/serverinfo`): `<CursorShapeVersion>1</CursorShapeVersion>`.
- The RTSP `DESCRIBE` answer: `a=x-rl-control:0x5540`.

The second one is per stream, because it says *this* stream can keep the cursor out of the
video. Vibepollo adds it when the capture method can: the KMS backend reads the cursor plane
separately and can hand it over, while the compositor-facing backends (wlroots screencopy, KDE
screencast, the XDG portal) ask the compositor for a stream with the cursor embedded and cannot
take it out again. That check is `platf::cursor_shape_supported()`.

A client only asks for shapes when both are present, it is in a locally drawn-pointer mode, and
the host looks like Sunshine (`appversion` ending in `.-1`, encrypted control stream).

## Which outputs this works on

The KMS backend reads the cursor from the DRM cursor plane, so the output needs one and the
compositor has to use it. Check the log at stream start: `Found cursor plane [` (supported) or
`No KMS cursor plane found` (not). Without a cursor plane the compositor draws the cursor into
the scanout buffer; the session then sends `Hide` and the client shows the cursor that is in the
video, exactly as on a host without the extension.

Managed virtual outputs get a cursor plane per pipeline from libvirtualdisplay's display pool.
That plane offers only linear `ARGB8888`/`XRGB8888`, so the compositor fills it through its CPU
cursor path and the capture can map it directly; the primary plane keeps the renderer's tiled
layouts, so scanout stays on the GPU.

## What the host does

1. **Request** (client to host, 4 bytes): version, enabled, max edge. A client sends it when it
   enters or leaves a locally drawn-pointer mode, so an enable also *disables* the cursor in the
   video. Every enable is a fresh session: both sides drop their cached ids and the host sends
   the current shape straight away.
2. **Shape** (host to client): `Hide`, `Default`, `Show` (a cached id) or `Image` (a new bitmap).
   The host sends one whenever the image, the hotspot or the visibility changes, and only then;
   an unchanged cursor is silent.
3. **Suppression**: while a session is attached, the capture path skips compositing the cursor
   into the frame (`display_ram_t` blends it on the CPU, `display_vram_t` hands it to the
   encoder, both skip it). Detaching restores the old behaviour on the next frame.

The image is sent at captured-surface size with the display's scale in the `scale` field, so the
client draws it at `width * 100 / scale`; a desktop streamed smaller than it is captured carries
`scale` 200 and the client halves the image. A bitmap larger than the client's maximum edge (96)
is shrunk with an alpha-premultiplied filter, and its hotspot and scale follow the same ratio.

### Hotspot

A DRM cursor plane does not carry a hotspot: the compositor simply puts the plane at the pointer
position minus the hotspot. Vibepollo therefore derives it from the last absolute position the
client asked for and where the compositor put the plane. The first sample for an image is sent as
a provisional hotspot; once the pointer has been still for 50 ms the hotspot of that image is
fixed, so each image is sent at most twice however much the pointer moves. Relative mouse motion
forgets the client's position, and with no position to learn from the hotspot is the image's
top-left corner, which is right for arrow cursors.

## Threading

`cursor_shape::session_t` is the per-stream state. `offer()` runs on the video thread (one call
per cursor change, plus a resync after an enable), `drain()` and `apply_request()` run on the
control thread, and the send itself happens outside the session's lock. A capture backend finds
the session through `cursor_shape::active()`, which holds a weak reference: a stream that ends
while a frame is in flight cannot leave a dangling sink.

## Testing

- `tests/unit/test_cursor_shape.cpp` covers the wire format against the client's decoder rules,
  the image pipeline (crop, alpha straightening, scaling), the hotspot settlement, the id cache
  and the session state machine.
- `tests/unit/test_stream.cpp` (`ControlPacketEncoding`) covers the control framing every shape is
  sent in: the type and length header, and that an extension payload keeps its own type.
- On a host with the KMS backend, connect a client in a locally drawn-pointer mode (Nightjar's
  **Desktop pointer**). The log says `Client draws its own pointer; host cursor shapes on`; the
  video cursor disappears and the local pointer takes the PC's shapes (I-beam over text, resize
  arrows on window borders, a game's own cursor). Leaving the mode brings the video cursor back
  on the next frame.
