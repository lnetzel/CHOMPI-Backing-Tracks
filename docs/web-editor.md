# Web editor

The static editor in [`web/`](../web) edits a CHOMPI backing-track set over the
existing external USB MIDI connection. It does not use a server, upload set
data to the hosting site, or collect telemetry. Local WAV upload is supported,
but sustained SysEx throughput and storage recovery still need verification on
the target hardware.

## Requirements and connection

- Use desktop Chrome or Edge on a secure HTTPS origin. `http://localhost` is
  also a secure context for local development.
- Use firmware built from this repository with the editor protocol enabled.
- Allow MIDI access with SysEx when prompted. The editor searches for CHOMPI
  USB MIDI ports, verifies the pair using a protocol handshake, and connects
  automatically when the device is plugged in. It watches for unplug and
  reconnect events.
- If automatic discovery cannot identify the device, expand **Choose MIDI
  ports manually** and select its input and output.

The page reports unavailable Web MIDI, denied SysEx permission, missing ports,
disconnection, transport state, and device errors. Keep the editor open while
applying a set. While the page is active, it refreshes the session
periodically; if a backgrounded or idle page lets a session expire, it
re-handshakes before the next status request or save. Only one browser editor
session is accepted at a time.

## Editing and applying

The editor reads the version 1 set, displays it in order, and supports adding,
removing, moving, and editing tracks. It validates file paths, BPM, meter,
downbeat offset, advance mode, MIDI clock, the 30-entry maximum, and the 16 KiB
set-file limit before sending data. The device parser and WAV preflight remain
authoritative.

The SD-card picker lists `.wav` files under `BACKING-TRACKS/TRACKS/`, including
subfolders, up to 512 files per listing. Alternatively, choose a local WAV to
upload. Uploads are limited to 64 MiB and ASCII `.wav` filenames of at most 100
characters. Data is streamed in acknowledged chunks, then the device verifies
the checksum and WAV format before promoting the file from a hidden temporary
name. Existing filenames are never overwritten. Cancel removes the temporary
upload; interrupted temporary files are removed and reported on the next
upload attempt.

After uploading, select the new path for a set entry and apply the set
separately. Applying still requires the transport to be fully stopped.

Drafts are kept in this browser's local storage and can be downloaded as a
device-ready JSON file. A draft is not sent to CHOMPI until **Validate and
apply** is selected. Applying requires the transport to be fully stopped.
The device checks the set revision, parses the candidate, preflights every WAV
including the downbeat offset, persists the candidate, then activates it and
selects the first entry. It never stops playback on the user's behalf.

If the set changed after it was read, the draft remains available and the page
requires an explicit choice: reload the device set (discard the draft) or
confirm replacing the newer set with the retained draft. Busy, invalid WAV,
card, and storage errors do not report success.

After an uncertain commit or when `set.json.BAK` is reported, stop using the
editor and preserve a copy of the complete SD card before attempting recovery.
Do not delete or overwrite the backup blindly. Inspect `set.json` and
`set.json.BAK`, keep the known-good copy, and reload the set from the stopped
device state after restoring the intended file. FAT rename sequences are not
power-fail atomic.

## Protocol and limits

Protocol version 1 uses MIDI SysEx with the non-commercial manufacturer ID,
the `CHMP` project identifier, a 7-bit sequence number, and a CRC-7 integrity
check. Frames fit the existing 128-byte libDaisy SysEx receive buffer. Set
reads and writes use ordered, acknowledged chunks of at most 80 bytes. Upload
chunks contain up to 96 raw WAV bytes encoded into 7-bit-safe SysEx data; an
on-card CRC-32 and `ParseBackingWav` validation are required before promotion.
A session token scopes status, set reads, WAV listing, staged validation,
commit, upload, and cancellation. Set revisions are CRC-32 values over the
exact on-card JSON bytes. Disconnects and incomplete drafts do not mutate
`set.json`.

The device exposes no arbitrary filesystem commands. The file browser is
limited to 512 WAV files under `TRACKS/` and scans at most 4096 directory
entries per listing. Upload throughput has not been measured on the target
hardware; do not infer practical large-file performance from successful MIDI
handshakes or set editing.

## Static hosting

The repository includes a GitHub Pages workflow that publishes only `web/`.
Enable **Settings → Pages → Build and deployment → GitHub Actions** once for
the repository. Push to `main` or run the workflow manually to publish. The
editor can also be hosted from any static HTTPS origin without a backend.

For local development, serve this directory over localhost, for example:

```powershell
python -m http.server 8000 --directory web
```

Open `http://localhost:8000`. MIDI access is permission-gated by the browser;
never grant SysEx access to an origin you do not trust.

## Verification status

Host protocol/parser and browser validation tests are available in
`code/tests/backing_editor_protocol_test.cpp` and `web/tests/run.mjs`. Build the
firmware and run both test suites before deployment. Real CHOMPI tests are
still required for USB MIDI pairing, SysEx behavior, repeated/stale commits,
disconnect and card-removal recovery, USB/DIN MIDI coexistence, playback
underruns, watchdog servicing, and long-duration use. A host test or firmware
build alone is not hardware acceptance evidence.
