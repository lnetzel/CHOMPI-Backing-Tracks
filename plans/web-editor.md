# Web editor for backing-track sets

## Problem and goal

Issue #1 asks for a web interface to view, add, reorder, delete, and edit
tracks in a live set, choose WAV files, save the set, and try it on CHOMPI.
The existing firmware reads one set from `BACKING-TRACKS/set.json` and WAVs
from the SD card; it has no editor protocol. The browser should connect to
CHOMPI over USB, rather than requiring users to remove the SD card.

The user confirmed: a static HTTPS-hosted app for desktop Chromium-based
browsers; Web MIDI with SysEx over the existing USB MIDI connection; WAV
upload if feasible; and apply only while fully stopped, reporting busy rather
than stopping playback. Browser USB MIDI has worked on the same hardware and
toolchain in sibling projects. This plan does not authorize implementation.
After approval, first save this plan as `plans/web-editor.md`; the feature
itself requires separate approval.

## Recommended approach

- Build a client-only static web app, served over HTTPS. Request Web MIDI
  access with SysEx permission, then let the musician select the CHOMPI MIDI
  input/output ports and verify the pair by a protocol handshake. Clearly
  explain denied permission, unavailable Web MIDI and disconnected ports.
  Keep set data and WAV bytes between the browser and device; do not upload
  them to the hosting service or add telemetry.
- Reuse the existing external `MidiUsbHandler` connection; do not introduce a
  separate CDC, WebUSB, or composite interface by default. The current
  firmware initializes and listens on USB MIDI, but does not yet dispatch
  editor messages. Check libDaisy's SysEx receive/transmit limits and event
  handling on the target, then implement the bounded receive and response
  paths while preserving USB and DIN MIDI output.
- Define a versioned, bounded SysEx request/response protocol: identification
  and capabilities, status, read set and revision, paginated WAV listing, and
  staged set validation/commit/reload. Use an appropriate manufacturer ID
  (or the non-commercial ID where applicable) plus a project identifier,
  7-bit-safe encoding for binary payloads, bounded packets, sequence IDs,
  integrity checks, acknowledgements, backpressure, timeouts and cancellation.
  Handle malformed/truncated messages, resynchronization, and interleaved
  MIDI real-time bytes without changing MIDI clock/transport behavior. Support
  one editor session; disconnect or incomplete input must not change the set.
  Return explicit error and busy states, and never forward editor SysEx to DIN.
- Edit the existing version 1 set format, without adding unsupported fields:
  `file`, `bpm`, `meter`, `first_downbeat_ms`, `advance`, and optional
  `midi_clock`. Show the ordered list, slot selection, add/remove, accessible
  move-up/down controls, full field editing, and file selection. Duplicate WAV
  references are valid. Allow a temporary empty draft but reject saving it;
  enforce the 30-entry maximum.
- Show per-field and device validation errors before applying. Match the actual
  parser: 16 KiB set limit; printable ASCII relative `TRACKS/` paths of at
  most 127 bytes with no traversal, empty segments, backslashes, or colon;
  BPM 30-300 with exact decimal half-up rounding to hundredths; meters 2/4
  through 12/4 or 3/8 through 12/8; integer downbeat 0 through UINT32_MAX;
  advance `auto`, `wait`, or `loop`; optional boolean `midi_clock` defaults
  true. Preserve an unchanged higher-precision BPM token rather than
  silently normalizing it. The device parser remains authoritative, including
  duplicate/unknown fields and any JSON/path escaping restrictions.
- Apply is a stopped-only transaction, not just a file copy. Acquire exclusive
  foreground storage/transport ownership, reject playback, BPM/advance edits,
  reload and conflicting storage operations while committing, and maintain aux
  audio and watchdog servicing. Recheck stopped state and card health before
  commit. Reject a stale revision if the on-device set changed since it was
  read; retain the browser draft and require an explicit reload or conflict
  resolution instead of overwriting newer physical edits.
- Stage a candidate separately from the active RAM set; parse it and preflight
  every referenced WAV, including downbeat vs. duration, before replacing
  anything. Reuse/adapt the verified temporary-file, backup and rename
  mechanism in `SaveSetJson()` without overwriting existing recovery data.
  Publish the new RAM set only after verified persistence, select its first
  entry and report success only after successful activation. On a failure,
  preserve the previous active set when provably unchanged; report uncertain
  commits explicitly and require stopped-state recovery/reload. Define and
  test the recovery state for disconnect, power loss, rename failures, and
  card removal; FAT renames do not promise power-fail atomicity.
- If upload feasibility is established, upload in bounded, acknowledged
  chunks to a temporary file under `TRACKS/`, with progress and cancellation.
  Validate the complete file with `ParseBackingWav`, sync/close and verify
  before a safe final rename. Do not silently overwrite an existing WAV or
  expose partial uploads as selectable files; handle no space, disconnect,
  invalid format, and stale temporary files explicitly. Apply the set only
  after referenced uploads have completed. If upload cannot coexist safely
  with the hardware and storage constraints, explicitly report that limitation
  and retain file browsing; do not imply upload is supported.
- Keep firmware FatFS and protocol servicing in the foreground with bounded
  work and static DMA-accessible buffers. No file I/O, blocking USB operation,
  or heap allocation in the audio/timing callbacks. Block file transfer and
  storage-mutating operations during playing, paused, loading, or pending
  resume; keep connection/status behavior responsive and make busy visible.

## Affected files/components

- New `web/` static application, Web MIDI/SysEx transport, editor, client
  validation and automated tests; choose the smallest existing-compatible
  tooling.
- [`code/src/backing_tracks_main.cpp`](../code/src/backing_tracks_main.cpp):
  foreground protocol service, storage arbitration, preflight, save/reload,
  generation and explicit error/recovery integration.
- [`code/src/BackingSet.h`](../code/src/BackingSet.h),
  [`BackingTypes.h`](../code/src/BackingTypes.h), and
  [`BackingWav.h`](../code/src/BackingWav.h): reuse authoritative limits,
  parsing and WAV validation; extract shared helpers only where needed.
- USB MIDI/SysEx receive/transmit handling in the existing libDaisy integration
  and [`code/src/Makefile`](../code/src/Makefile) if needed; retain the
  existing MIDI device and do not break `MidiUsbHandler` or DIN MIDI.
- [`code/tests/backing_format_test.cpp`](../code/tests/backing_format_test.cpp)
  and new focused host protocol/storage tests wired into
  [`code/tests/Makefile`](../code/tests/Makefile).
- [`docs/specification.md`](../docs/specification.md),
  [`docs/stage-checklist.md`](../docs/stage-checklist.md) and user-facing web
  instructions: connection, browser requirements, editor workflow, recovery,
  format limits, deployment, and hardware checks.
- Static HTTPS hosting/deployment configuration, after confirming the
  repository's available hosting mechanism; avoid introducing a backend.

## Step-by-step tasks

1. Inspect and exercise the existing USB MIDI path on the actual CHOMPI:
   confirm Web MIDI SysEx permission, device-port pairing, libDaisy receive
   and transmit limits, packet handling and MIDI coexistence. Measure transfer
   throughput and record constraints; prior browser MIDI success does not
   establish SysEx handling or practical large-file upload throughput.
2. Specify the protocol, storage transaction and revision/conflict rules;
   define precise states, failure/recovery behavior, capability negotiation,
   message and file limits, and host-side tests.
3. Implement bounded foreground device service, read/list/status, storage
   exclusion, validated staged set commit and RAM activation. Integrate with
   physical controls, SD recovery, MIDI, and the watchdog.
4. Implement the browser editor and device connection, complete ordered-set
   editing and validation, stale-edit handling, device error feedback, and
   responsive accessible controls. Configure static HTTPS deployment.
5. If the spike and storage tests establish feasibility, implement chunked WAV
   upload and safe promotion; otherwise present the unsupported capability and
   provide browsing of existing tracks.
6. Run targeted host/browser tests and firmware build; exercise end-to-end
   behavior and the failure matrix on real hardware. Update documentation and
   stage checklist with measured results and any limitations.

## Risks, open questions, memory, CPU and timing

- Browser MIDI over USB has worked in sibling projects, but SysEx permissions,
  firmware parsing/response limits, port pairing and sustained throughput for
  WAV uploads still need verification on this firmware. Web MIDI with SysEx
  needs an HTTPS origin and explicit permission; document supported
  browser/OS combinations. Deployment must not expose a server-side upload.
- SysEx carries seven-bit data, so WAV transfer requires binary encoding and
  has extra overhead. Use bounded chunks with acknowledgements and measure
  real transfer times before claiming upload is practical. Preserve MIDI
  real-time processing and never send editor messages over DIN.
- Hardware has limited SRAM and SDRAM and an allocation-free real-time audio
  path. Measure firmware SRAM, SRAM_EXEC and SDRAM after the build, bound all
  buffers and foreground operations, and prove no audio underruns, watchdog
  resets or DIN MIDI clock jitter regressions. Large WAVs must be streamed,
  not buffered in full.
- A host connection is a privileged local writer. Restrict operations to
  `BACKING-TRACKS/` and valid track paths; validate lengths, framing, command
  state, filenames and all data on the device. Never expose arbitrary FatFS
  operations, and handle hostile web pages/device input as untrusted.
- Media failure, disconnect, concurrent physical edits and power loss can
  leave a FAT commit uncertain. Make recovery visible, preserve backups and
  never claim success before persistence and activation are verified.
- Existing invalid/missing sets must be repairable: display the explicit
  device error and allow creating a new draft without silently replacing
  recoverable data. Confirm recovery semantics during the protocol design.

## Testing and validation

- Host tests: SysEx framing, 7-bit encoding/decoding, integrity, fragmented
  and interleaved MIDI real-time messages, size/ordering, unsupported versions,
  malformed data, disconnects, busy and stale revisions, mutual exclusion, and
  injected read/write/sync/rename/card-removal failures. Assert old-set
  preservation or explicit uncertainty; verify activation and first-entry
  selection.
- Parser parity: reuse existing format cases for 1/30/31 songs, duplicate WAV
  references, 16 KiB boundaries, path/escaping rules, decimal/exponent BPM
  and unchanged precision, meters, downbeat bounds, default MIDI and invalid
  fields. Verify supported/unsupported WAVs and downbeat beyond duration.
- Browser tests with simulated MIDI ports: SysEx permission denial, missing or
  mismatched ports, handshake, disconnect and reconnection,
  add/delete/reorder, edit each field, listing pagination, validation, draft
  recovery, busy, stale set conflicts and save/reload. If enabled, cover
  upload progress, cancel, duplicate names, interruption and invalid files.
- Run `make -C code/tests test` and the firmware build using the repository's
  build procedure; report SRAM, SRAM_EXEC and SDRAM. Exercise real CHOMPI Web
  MIDI/SysEx permissions and port pairing, USB and DIN MIDI, stopped-only
  writes, recovery, failed media, upload if supported, physical-edit conflicts,
  aux monitoring and reboot.
  Measure MIDI DIN jitter under SD/LED load against the existing 1 ms limit
  and perform the documented full-set soak; a successful compile is not
  stage-readiness evidence.
