import { Command, EditorProtocolError, MidiEditorDevice } from "./protocol.js?v=6";
import { parseSetJson, serializeSet, validateDraft } from "./validation.js?v=6";

const $ = (id) => document.getElementById(id);
const STORAGE_KEY = "chompi-backing-tracks-editor-draft-v1";
const elements = {
  requestMidi: $("request-midi"),
  disconnectMidi: $("disconnect-midi"),
  input: $("midi-input"),
  output: $("midi-output"),
  connect: $("connect-device"),
  refresh: $("refresh-device"),
  connectionStatus: $("connection-status"),
  deviceMessage: $("device-message"),
  deviceStatus: $("device-status"),
  setSummary: $("set-summary"),
  trackList: $("track-list"),
  form: $("track-form"),
  selectedTitle: $("selected-track-title"),
  file: $("track-file"),
  sdFile: $("sd-wave-file"),
  localWav: $("local-wav"),
  uploadWav: $("upload-wav"),
  cancelUpload: $("cancel-upload"),
  uploadProgress: $("upload-progress"),
  uploadMessage: $("upload-message"),
  bpm: $("track-bpm"),
  meterNumerator: $("meter-numerator"),
  meterDenominator: $("meter-denominator"),
  downbeat: $("first-downbeat"),
  advance: $("advance"),
  midiClock: $("midi-clock"),
  add: $("add-track"),
  remove: $("remove-track"),
  moveUp: $("move-up"),
  moveDown: $("move-down"),
  save: $("save-set"),
  exportDraft: $("export-draft"),
  validationErrors: $("validation-errors"),
  draftMessage: $("draft-message"),
  conflictActions: $("conflict-actions"),
  reload: $("reload-device"),
  overwrite: $("overwrite-device"),
};

let access = null;
let device = null;
let draft = { version: 1, songs: [] };
let selectedIndex = -1;
let baseRevision = null;
let latestStatus = null;
let trackFiles = [];
let conflicted = false;
let busy = false;
let accessEnabled = false;
let accessPending = false;
let connecting = false;
let manualDisconnect = false;
let manualPortSelection = false;
let deviceKey = null;
let lastAttemptKey = null;
let lastAttemptAt = 0;
let keepaliveAt = 0;
let pollTimer = null;
let midiPermission = null;
let uploadAbort = null;
const state = { connected: false };

for (let numerator = 2; numerator <= 12; numerator += 1) {
  const option = document.createElement("option");
  option.value = String(numerator);
  option.textContent = String(numerator);
  elements.meterNumerator.append(option);
}

function message(element, text, kind = "") {
  element.textContent = text;
  element.className = `message${kind ? ` ${kind}` : ""}`;
}

function setConnectionLabel(text, status = "") {
  elements.connectionStatus.textContent = text;
  elements.connectionStatus.classList.toggle("connected", status === "connected");
  if (status === "error") elements.connectionStatus.classList.add("error");
  else elements.connectionStatus.classList.remove("error");
}

function explainError(error) {
  if (error instanceof EditorProtocolError) {
    const cancellation = error.cancelError
      ? " The device did not confirm cancellation; incomplete staging expires after 30 seconds."
      : "";
    if (error.result === 3) return `The device set changed. Your draft is retained; choose a conflict action below.${cancellation}`;
    if (error.result === 2) return `The device is busy. Stop playback and wait for storage operations to finish.${cancellation}`;
    if (error.result === 4 && error.command === Command.uploadCommit) {
      return "The uploaded file is not a supported 48 kHz, 16-bit PCM WAV or is incomplete.";
    }
    if (error.result === 4 && error.details[0] === 127) {
      return "The device parser rejected the set JSON or one of its fields.";
    }
    if (error.result === 4 && error.details.length && error.details[0] < 30) {
      return `Track ${error.details[0] + 1} has a missing/unsupported WAV or a first-downbeat offset beyond its duration.`;
    }
    if (error.result === 1 && error.details[0] === 1) {
      return "The set commit is uncertain. Stop using the device, preserve the SD card, and follow the recovery instructions before trying again.";
    }
    if (error.result === 1 && error.details[0] === 2) {
      return "A set.json.BAK recovery file already exists. It was preserved; inspect and back up the SD card before removing or recovering it.";
    }
    if (error.result === 6 && error.details[0] === 1) {
      return "The SD browser supports up to 512 WAV files under TRACKS/. Use a narrower folder or enter a path manually.";
    }
    if (error.result === 8) return "A file with that name already exists on the SD card. Rename the local file; CHOMPI never overwrites WAVs.";
    if (error.result === 9 && error.details[0] === 127) {
      return "The WAV upload failed its CRC-32 verification. The temporary file was discarded.";
    }
    if (error.result === 9) return "The device could not complete the WAV upload. The temporary file was not made selectable.";
    if (error.result === 7) return "The editor session expired. Reconnect and try again.";
    return `${error.message}${cancellation}`;
  }
  const cancellation = error?.cancelError
    ? " Device cancellation was not confirmed; incomplete staging expires after 30 seconds."
    : "";
  return `${error?.message ?? String(error)}${cancellation}`;
}

function populatePorts() {
  if (!access) return;
  const oldInput = elements.input.value;
  const oldOutput = elements.output.value;
  const replaceOptions = (select, ports, placeholder, previous) => {
    select.replaceChildren(new Option(placeholder, ""));
    for (const port of ports) {
      const option = new Option(`${port.name || "Unnamed"}${port.manufacturer ? ` — ${port.manufacturer}` : ""}`, port.id);
      select.append(option);
    }
    if (ports.some((port) => port.id === previous)) select.value = previous;
    else if (ports.length === 1) select.value = ports[0].id;
    select.disabled = ports.length === 0;
  };
  replaceOptions(elements.input, [...access.inputs.values()], "Select input", oldInput);
  replaceOptions(elements.output, [...access.outputs.values()], "Select output", oldOutput);
  elements.connect.disabled = !elements.input.value || !elements.output.value || busy;
  elements.input.disabled = busy || !accessEnabled;
  elements.output.disabled = busy || !accessEnabled;
}

function updateConnection(connected) {
  setConnectionLabel(connected ? "Connected" : "Not connected",
    connected ? "connected" : "");
  elements.requestMidi.textContent = connected
    ? "CHOMPI connected"
    : accessEnabled ? "Search for CHOMPI" : "Connect to CHOMPI";
  elements.requestMidi.disabled = busy || connecting || accessPending || connected;
  elements.disconnectMidi.disabled = busy || (!connected && !accessEnabled);
  elements.save.disabled = !connected || !draft.songs.length || busy || conflicted;
  elements.exportDraft.disabled = !draft.songs.length;
  elements.add.disabled = busy || draft.songs.length >= 30;
  elements.remove.disabled = busy || selectedIndex < 0;
  elements.moveUp.disabled = busy || selectedIndex <= 0;
  elements.moveDown.disabled = busy || selectedIndex < 0 || selectedIndex >= draft.songs.length - 1;
  elements.form.querySelectorAll("input, select").forEach((input) => { input.disabled = busy || selectedIndex < 0; });
  elements.localWav.disabled = busy;
  elements.uploadWav.disabled = !connected || busy || !latestStatus?.uploadSupported
    || !latestStatus?.cardPresent || latestStatus?.state !== 0
    || !elements.localWav.files?.length;
  elements.cancelUpload.disabled = !uploadAbort;
  elements.sdFile.disabled = busy || selectedIndex < 0 || trackFiles.length === 0;
  elements.connect.disabled = !accessEnabled || !elements.input.value || !elements.output.value || busy;
  elements.refresh.disabled = !connected || busy;
}

function statusName(state) {
  return ["Stopped", "Playing", "Paused", "Loading", "Pending resume", "Error"][state] ?? "Unknown state";
}

function renderStatus(status) {
  const recovery = status.recoveryBackup ? " · recovery backup present" : "";
  const statusText = `${status.cardPresent ? "SD card present" : "No SD card"} · ${status.validSet ? "set valid" : "set needs repair"} · ${statusName(status.state)}${recovery}`;
  elements.deviceStatus.textContent = statusText;
  elements.deviceStatus.hidden = false;
  elements.setSummary.textContent = `${draft.songs.length} tracks · revision ${status.revision}`;
}

function renderTrackList() {
  elements.trackList.replaceChildren();
  draft.songs.forEach((song, index) => {
    const item = document.createElement("li");
    const button = document.createElement("button");
    button.type = "button";
    button.setAttribute("aria-current", index === selectedIndex ? "true" : "false");
    const order = document.createElement("span");
    order.className = "track-order";
    order.textContent = `${String(index + 1).padStart(2, "0")}.`;
    const name = document.createElement("span");
    name.className = "track-name";
    name.textContent = song.file || "(choose a WAV file)";
    button.append(order, name);
    button.addEventListener("click", () => selectTrack(index));
    item.append(button);
    elements.trackList.append(item);
  });
  elements.selectedTitle.textContent = selectedIndex >= 0 ? `Track ${selectedIndex + 1}` : "No track selected";
  updateConnection(Boolean(device?.session));
}

function renderForm() {
  const song = draft.songs[selectedIndex];
  if (!song) {
    elements.form.reset();
    elements.sdFile.value = "";
    renderTrackList();
    return;
  }
  elements.file.value = song.file;
  elements.sdFile.value = trackFiles.includes(song.file) ? song.file : "";
  elements.bpm.value = song.bpm;
  elements.meterNumerator.value = String(song.meter[0]);
  elements.meterDenominator.value = String(song.meter[1]);
  elements.downbeat.value = String(song.first_downbeat_ms);
  elements.advance.value = song.advance;
  elements.midiClock.checked = song.midi_clock;
  renderTrackList();
}

function persistDraft() {
  try {
    if (!draft.songs.length) {
      localStorage.removeItem(STORAGE_KEY);
      return true;
    }
    localStorage.setItem(STORAGE_KEY, JSON.stringify({
      revision: baseRevision,
      draft,
      updatedAt: new Date().toISOString(),
    }));
    return true;
  } catch (error) {
    message(elements.draftMessage, `Draft could not be saved in this browser: ${error.message}`, "error");
    return false;
  }
}

function markChanged() {
  const saved = persistDraft();
  elements.validationErrors.hidden = true;
  if (saved) {
    message(elements.draftMessage, draft.songs.length
      ? "Draft changes are kept in this browser until applied."
      : "Draft is empty. Add a track before applying or exporting.");
  }
  renderTrackList();
}

function selectTrack(index) {
  selectedIndex = index;
  renderForm();
}

function updateSelected(patch) {
  if (selectedIndex < 0 || !draft.songs[selectedIndex]) return;
  Object.assign(draft.songs[selectedIndex], patch);
  markChanged();
}

function updateFileOptions() {
  elements.sdFile.replaceChildren(new Option("Select a WAV already on the SD card", ""));
  for (const path of trackFiles) {
    elements.sdFile.append(new Option(path, path));
  }
  const selectedFile = draft.songs[selectedIndex]?.file;
  elements.sdFile.value = trackFiles.includes(selectedFile) ? selectedFile : "";
}

function displayValidationErrors(errors) {
  elements.validationErrors.replaceChildren();
  const list = document.createElement("ul");
  for (const error of errors) {
    const item = document.createElement("li");
    item.textContent = error;
    list.append(item);
  }
  elements.validationErrors.append(list);
  elements.validationErrors.hidden = errors.length === 0;
}

async function uploadSelectedWav() {
  const [file] = elements.localWav.files ?? [];
  if (!file || !device?.session) return;
  let uploadedPath = null;
  try {
    busy = true;
    uploadAbort = new AbortController();
    elements.uploadProgress.value = 0;
    elements.uploadProgress.hidden = false;
    message(elements.uploadMessage, "Preparing local WAV upload…");
    updateConnection(true);

    const result = await device.uploadFile(file, {
      signal: uploadAbort.signal,
      onProgress: (progress, status) => {
        elements.uploadProgress.value = progress;
        message(elements.uploadMessage, status);
      },
    });
    uploadedPath = result.path;

    try {
      trackFiles = await device.listTracks();
      updateFileOptions();
      latestStatus = await device.status();
      renderStatus(latestStatus);
    } catch (refreshError) {
      message(elements.uploadMessage,
        `WAV was verified and saved as ${uploadedPath}, but the SD file list could not be refreshed: ${explainError(refreshError)}`,
        "error");
      return;
    }

    if (selectedIndex >= 0) {
      elements.file.value = uploadedPath;
      elements.sdFile.value = uploadedPath;
      updateSelected({ file: uploadedPath });
    }
    elements.localWav.value = "";
    message(elements.uploadMessage,
      result.staleTemporaryRemoved
        ? `Uploaded ${uploadedPath}. An incomplete temporary upload from an earlier session was removed.`
        : `Uploaded and verified ${uploadedPath}.`,
      "success");
  } catch (error) {
    message(elements.uploadMessage,
      uploadedPath
        ? `WAV was saved as ${uploadedPath}, but the editor could not finish: ${explainError(error)}`
        : explainError(error),
      error.name === "AbortError" ? "" : "error");
  } finally {
    busy = false;
    uploadAbort = null;
    elements.uploadProgress.hidden = true;
    updateConnection(Boolean(device?.session));
  }
}

function exportJson() {
  const errors = validateDraft(draft);
  displayValidationErrors(errors);
  if (errors.length) {
    message(elements.draftMessage, "Fix validation errors before downloading a device-ready set.", "error");
    return;
  }
  const json = serializeSet(draft);
  const blob = new Blob([json], { type: "application/json" });
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  link.href = url;
  link.download = "backing-track-set-draft.json";
  link.click();
  URL.revokeObjectURL(url);
}

function newSong(file = "") {
  return {
    file,
    bpm: "120",
    bpmToken: null,
    meter: [4, 4],
    first_downbeat_ms: 0,
    advance: "wait",
    midi_clock: true,
  };
}

async function loadDeviceSet({ allowDraftRestore = true, preserveDraft = true } = {}) {
  latestStatus = await device.status();
  renderStatus(latestStatus);
  if (latestStatus.state !== 0) {
    if (draft.songs.length && baseRevision !== null &&
        latestStatus.revision !== baseRevision) {
      conflicted = true;
      elements.conflictActions.hidden = false;
      message(elements.draftMessage, "The device changed while this draft was disconnected; resolve the conflict before applying.", "error");
    } else {
      if (baseRevision === null) baseRevision = latestStatus.revision;
      message(elements.draftMessage, "CHOMPI is not fully stopped. Stop it, then use Refresh set to browse or apply changes.", "error");
    }
    updateConnection(true);
    return;
  }
  trackFiles = await device.listTracks();
  updateFileOptions();
  if (preserveDraft && draft.songs.length && baseRevision !== null) {
    if (baseRevision !== latestStatus.revision) {
      conflicted = true;
      elements.conflictActions.hidden = false;
      message(elements.draftMessage, "The on-device set changed. Your draft is retained; choose a conflict action below.", "error");
    } else {
      conflicted = false;
      elements.conflictActions.hidden = true;
      message(elements.draftMessage, "Draft retained. The device set revision is unchanged.");
    }
    renderForm();
    return;
  }
  let deviceDraft = { version: 1, songs: [] };
  let readError = "";
  if (latestStatus.validSet) {
    try {
      deviceDraft = parseSetJson(await device.readSet(latestStatus));
    } catch (error) {
      readError = `Could not read the set: ${explainError(error)}`;
    }
  } else {
    readError = latestStatus.cardPresent
      ? "No valid set is loaded. Create a draft to repair or create set.json."
      : "Insert an SD card before applying a set.";
  }

  if (allowDraftRestore) {
    try {
      const stored = JSON.parse(localStorage.getItem(STORAGE_KEY) ?? "null");
      if (stored?.draft?.songs?.length) {
        if (stored.revision === null) {
          draft = stored.draft;
          baseRevision = latestStatus.revision;
          selectedIndex = Math.min(0, draft.songs.length - 1);
          conflicted = true;
          elements.conflictActions.hidden = false;
          message(elements.draftMessage, "This saved draft was created without reading the current device set. Explicitly confirm before replacing it.", "error");
        } else if (stored.revision === latestStatus.revision &&
            window.confirm("Restore the draft saved in this browser?")) {
          draft = stored.draft;
          baseRevision = stored.revision;
          conflicted = false;
          elements.conflictActions.hidden = true;
          selectedIndex = Math.min(0, draft.songs.length - 1);
          message(elements.draftMessage, "Restored this browser's saved draft.");
        } else if (stored.revision !== latestStatus.revision) {
          draft = stored.draft;
          baseRevision = stored.revision;
          selectedIndex = Math.min(0, draft.songs.length - 1);
          conflicted = true;
          elements.conflictActions.hidden = false;
          message(elements.draftMessage, "A saved draft is based on an older device revision; resolve the conflict before applying.", "error");
        } else {
          draft = deviceDraft;
          baseRevision = latestStatus.revision;
          selectedIndex = draft.songs.length ? 0 : -1;
          conflicted = false;
          elements.conflictActions.hidden = true;
          localStorage.removeItem(STORAGE_KEY);
        }
      } else {
        draft = deviceDraft;
        baseRevision = latestStatus.revision;
        selectedIndex = draft.songs.length ? 0 : -1;
        conflicted = false;
        elements.conflictActions.hidden = true;
      }
    } catch (error) {
      draft = deviceDraft;
      baseRevision = latestStatus.revision;
      selectedIndex = draft.songs.length ? 0 : -1;
      readError ||= `Could not restore a saved browser draft: ${error.message}`;
    }
  } else {
    draft = deviceDraft;
    baseRevision = latestStatus.revision;
    selectedIndex = draft.songs.length ? 0 : -1;
    conflicted = false;
    elements.conflictActions.hidden = true;
    localStorage.removeItem(STORAGE_KEY);
  }

  renderForm();
  updateConnection(true);
  if (readError) message(elements.draftMessage, readError, "error");
  else if (!conflicted) message(elements.draftMessage, "Set loaded. Changes remain local until you apply them.");
}

function findChompiPorts() {
  if (!device) return null;
  const isChompi = (port) => {
    if (port.state === "disconnected") return false;
    return `${port.name || ""} ${port.manufacturer || ""}`
      .toLowerCase().includes("chompi");
  };
  const inputs = device.inputs.filter(isChompi);
  const outputs = device.outputs.filter(isChompi);
  for (const input of inputs) {
    const output = outputs.find((port) => port.name === input.name)
      || (inputs.length === 1 && outputs.length === 1 ? outputs[0] : null);
    if (output) return { input, output };
  }
  return null;
}

function startPolling() {
  if (pollTimer !== null) return;
  pollTimer = window.setInterval(() => {
    void scanForChompi();
    void keepSessionAlive();
  }, 2000);
}

async function requestMidiAccess({ automatic = false } = {}) {
  if (!automatic) manualDisconnect = false;
  if (access && device) {
    startPolling();
    await scanForChompi();
    updateConnection(state.connected);
    return;
  }
  if (accessPending) return;
  accessPending = true;
  setConnectionLabel("Requesting MIDI/SysEx access");
  message(elements.deviceMessage,
    "Allow MIDI/SysEx access in the browser prompt. Once granted, CHOMPI will connect automatically.");
  updateConnection(false);
  try {
    access = await MidiEditorDevice.requestAccess();
    device = new MidiEditorDevice(access);
    device.addEventListener("statechange", handlePortChange);
    accessEnabled = true;
    populatePorts();
    startPolling();
    setConnectionLabel("Searching for CHOMPI");
    message(elements.deviceMessage,
      "MIDI/SysEx access is ready. Plug in CHOMPI and it will connect automatically.",
      "success");
    await scanForChompi();
  } catch (error) {
    accessEnabled = false;
    setConnectionLabel("MIDI access required", "error");
    message(elements.deviceMessage,
      automatic
        ? `Could not enable MIDI/SysEx automatically: ${explainError(error)} Select Connect to retry.`
        : `${explainError(error)} MIDI SysEx permission is required.`,
      "error");
  } finally {
    accessPending = false;
    updateConnection(state.connected);
  }
}

async function connectToPorts(inputId, outputId, { manual = false } = {}) {
  if (!device || connecting || busy) return;
  connecting = true;
  busy = true;
  manualPortSelection = manual;
  const selectedInput = access.inputs.get(inputId);
  const selectedOutput = access.outputs.get(outputId);
  const key = `${inputId}:${outputId}`;
  setConnectionLabel("CHOMPI found · checking protocol");
  message(elements.deviceMessage, "Verifying the CHOMPI connection and reading the set…");
  updateConnection(false);
  try {
    await device.selectPorts(inputId, outputId);
    state.connected = true;
    deviceKey = key;
    keepaliveAt = Date.now();
    lastAttemptKey = null;
    await loadDeviceSet();
    setConnectionLabel("Connected · protocol v1", "connected");
    message(elements.deviceMessage, "Connected to CHOMPI.");
  } catch (error) {
    state.connected = false;
    deviceKey = null;
    try {
      await device.disconnect();
    } catch (closeError) {
      message(elements.deviceMessage, `MIDI port cleanup failed: ${closeError.message}`, "error");
    }
    updateConnection(false);
    message(elements.deviceMessage, explainError(error), "error");
  } finally {
    busy = false;
    connecting = false;
    if (!selectedInput || !selectedOutput) {
      manualPortSelection = false;
    }
    populatePorts();
    updateConnection(state.connected);
  }
}

async function scanForChompi() {
  if (!accessEnabled || !device || manualDisconnect || connecting || busy) return;
  if (manualPortSelection && state.connected) {
    if (device.input?.state === "connected" && device.output?.state === "connected") return;
    manualPortSelection = false;
  }
  const ports = findChompiPorts();
  if (!ports) {
    if (state.connected &&
        (device.input?.state !== "connected" || device.output?.state !== "connected")) {
      state.connected = false;
      deviceKey = null;
      await device.disconnect().catch((error) =>
        message(elements.deviceMessage, `MIDI disconnect cleanup failed: ${error.message}`, "error"));
      latestStatus = null;
      message(elements.deviceMessage, "CHOMPI disconnected. Waiting for it to be plugged in again.");
    }
    if (!state.connected) setConnectionLabel("Waiting for CHOMPI");
    return;
  }
  const key = `${ports.input.id}:${ports.output.id}`;
  if (state.connected && deviceKey === key) return;
  if (lastAttemptKey === key && Date.now() - lastAttemptAt < 5000) return;
  lastAttemptKey = key;
  lastAttemptAt = Date.now();
  await connectToPorts(ports.input.id, ports.output.id);
}

async function keepSessionAlive() {
  if (!state.connected || !device || busy || connecting ||
      Date.now() - keepaliveAt < 10000) return;
  keepaliveAt = Date.now();
  try {
    latestStatus = await device.status();
    renderStatus(latestStatus);
    if (draft.songs.length && baseRevision !== null &&
        latestStatus.revision !== baseRevision) {
      conflicted = true;
      elements.conflictActions.hidden = false;
      message(elements.draftMessage,
        "The on-device set changed. Your draft is retained; choose a conflict action below.",
        "error");
      updateConnection(true);
    }
  } catch (error) {
    message(elements.deviceMessage, `Connection check failed: ${explainError(error)}`, "error");
    if (device.input?.state !== "connected" || device.output?.state !== "connected") {
      state.connected = false;
      deviceKey = null;
      updateConnection(false);
    }
  }
}

async function connectDevice() {
  manualDisconnect = false;
  await connectToPorts(elements.input.value, elements.output.value, { manual: true });
}

async function disconnectFromMidi() {
  manualDisconnect = true;
  if (pollTimer !== null) {
    window.clearInterval(pollTimer);
    pollTimer = null;
  }
  if (device) {
    try {
      await device.disconnect();
    } catch (error) {
      message(elements.deviceMessage, `MIDI port cleanup failed: ${error.message}`, "error");
    }
  }
  state.connected = false;
  deviceKey = null;
  manualPortSelection = false;
  setConnectionLabel("Disconnected");
  updateConnection(false);
  message(elements.deviceMessage, "Disconnected. Select Connect to search for CHOMPI again.");
}

function handlePortChange() {
  populatePorts();
  if (state.connected &&
      (device?.input?.state !== "connected" || device?.output?.state !== "connected")) {
    state.connected = false;
    deviceKey = null;
    manualPortSelection = false;
    device.disconnect().catch((error) =>
      message(elements.deviceMessage, `Could not close the disconnected MIDI ports: ${error.message}`, "error"));
    latestStatus = null;
    setConnectionLabel("Waiting for CHOMPI");
    message(elements.deviceMessage, "CHOMPI disconnected. Your draft is retained; waiting for it to reconnect.");
    updateConnection(false);
  }
  if (accessEnabled && !manualDisconnect) {
    void scanForChompi();
  }
}

async function checkMidiPermission() {
  setConnectionLabel("Checking MIDI/SysEx permission");
  message(elements.deviceMessage, "Searching for browser MIDI access and waiting for CHOMPI.");
  if (!navigator.permissions?.query) {
    await requestMidiAccess({ automatic: true });
    return;
  }
  let permission;
  try {
    permission = await navigator.permissions.query({ name: "midi", sysex: true });
  } catch (error) {
    message(elements.deviceMessage,
      `Could not check MIDI/SysEx permission: ${error.message} Trying to connect automatically.`,
      "error");
    await requestMidiAccess({ automatic: true });
    return;
  }
  midiPermission = permission;
  permission.onchange = () => {
    if (permission.state === "granted" && !accessEnabled && !manualDisconnect) {
      void requestMidiAccess({ automatic: true });
    } else if (permission.state === "denied") {
      if (accessEnabled) void disconnectFromMidi();
      accessEnabled = false;
      manualDisconnect = false;
      setConnectionLabel("MIDI/SysEx access blocked", "error");
      message(elements.deviceMessage,
        "Allow MIDI/SysEx access in browser settings, then select Connect.",
        "error");
    }
  };
  if (permission.state === "denied") {
    setConnectionLabel("MIDI/SysEx access blocked", "error");
    message(elements.deviceMessage,
      "Allow MIDI/SysEx access in browser settings, then select Connect.",
      "error");
    return;
  }
  await requestMidiAccess({ automatic: true });
}

async function saveDraft({ explicitOverwrite = false } = {}) {
  const errors = validateDraft(draft);
  displayValidationErrors(errors);
  if (errors.length) {
    message(elements.draftMessage, "Fix the listed validation errors before applying.", "error");
    return;
  }
  if (!device?.session || baseRevision === null) {
    message(elements.draftMessage, "Connect to the device before applying.", "error");
    return;
  }
  const json = serializeSet(draft);
  if (new TextEncoder().encode(json).length > 16 * 1024) {
    displayValidationErrors(["The serialized set exceeds the 16 KiB device limit."]);
    return;
  }

  try {
    busy = true;
    updateConnection(true);
    message(elements.draftMessage, "Validating WAV files and applying the set…");
    const revision = explicitOverwrite ? (await device.status()).revision : baseRevision;
    await device.saveSet(json, revision);
    latestStatus = await device.status();
    baseRevision = latestStatus.revision;
    conflicted = false;
    elements.conflictActions.hidden = true;
    const stored = persistDraft();
    renderStatus(latestStatus);
    message(elements.draftMessage,
      stored
        ? "Set saved and activated on CHOMPI."
        : "Set saved and activated on CHOMPI, but the updated browser draft could not be stored.",
      stored ? "success" : "error");
    displayValidationErrors([]);
  } catch (error) {
    if (error instanceof EditorProtocolError && error.result === 3) {
      conflicted = true;
      elements.conflictActions.hidden = false;
    }
    message(elements.draftMessage, explainError(error), "error");
  } finally {
    busy = false;
    updateConnection(Boolean(device?.session));
  }
}

elements.requestMidi.addEventListener("click", requestMidiAccess);
elements.disconnectMidi.addEventListener("click", disconnectFromMidi);
elements.connect.addEventListener("click", connectDevice);
elements.refresh.addEventListener("click", async () => {
  try {
    busy = true;
    updateConnection(Boolean(device?.session));
    await loadDeviceSet({ preserveDraft: true });
  } catch (error) {
    message(elements.deviceMessage, explainError(error), "error");
  } finally {
    busy = false;
    updateConnection(Boolean(device?.session));
  }
});
elements.input.addEventListener("change", () => populatePorts());
elements.output.addEventListener("change", () => populatePorts());
elements.sdFile.addEventListener("change", () => {
  if (elements.sdFile.value) {
    elements.file.value = elements.sdFile.value;
    updateSelected({ file: elements.sdFile.value });
  }
});
elements.file.addEventListener("input", () => {
  elements.sdFile.value = trackFiles.includes(elements.file.value)
    ? elements.file.value
    : "";
  updateSelected({ file: elements.file.value });
});
elements.localWav.addEventListener("change", () => updateConnection(state.connected));
elements.uploadWav.addEventListener("click", uploadSelectedWav);
elements.cancelUpload.addEventListener("click", () => uploadAbort?.abort());
elements.add.addEventListener("click", () => {
  if (draft.songs.length >= 30) return;
  draft.songs.push(newSong(trackFiles[0] ?? ""));
  selectedIndex = draft.songs.length - 1;
  markChanged();
  renderForm();
});
elements.remove.addEventListener("click", () => {
  if (selectedIndex < 0) return;
  draft.songs.splice(selectedIndex, 1);
  selectedIndex = draft.songs.length ? Math.min(selectedIndex, draft.songs.length - 1) : -1;
  markChanged();
  renderForm();
});
elements.moveUp.addEventListener("click", () => {
  if (selectedIndex <= 0) return;
  [draft.songs[selectedIndex - 1], draft.songs[selectedIndex]] =
    [draft.songs[selectedIndex], draft.songs[selectedIndex - 1]];
  selectedIndex -= 1;
  markChanged();
  renderForm();
});
elements.moveDown.addEventListener("click", () => {
  if (selectedIndex < 0 || selectedIndex >= draft.songs.length - 1) return;
  [draft.songs[selectedIndex + 1], draft.songs[selectedIndex]] =
    [draft.songs[selectedIndex], draft.songs[selectedIndex + 1]];
  selectedIndex += 1;
  markChanged();
  renderForm();
});
elements.bpm.addEventListener("input", () => updateSelected({ bpm: elements.bpm.value }));
elements.meterNumerator.addEventListener("change", () =>
  updateSelected({ meter: [Number(elements.meterNumerator.value), Number(elements.meterDenominator.value)] }));
elements.meterDenominator.addEventListener("change", () =>
  updateSelected({ meter: [Number(elements.meterNumerator.value), Number(elements.meterDenominator.value)] }));
elements.downbeat.addEventListener("input", () =>
  updateSelected({ first_downbeat_ms: elements.downbeat.value === "" ? "" : Number(elements.downbeat.value) }));
elements.advance.addEventListener("change", () => updateSelected({ advance: elements.advance.value }));
elements.midiClock.addEventListener("change", () => updateSelected({ midi_clock: elements.midiClock.checked }));
elements.save.addEventListener("click", () => saveDraft());
elements.exportDraft.addEventListener("click", exportJson);
elements.reload.addEventListener("click", async () => {
  if (!window.confirm("Discard this draft and reload the current on-device set?")) return;
  try {
    busy = true;
    updateConnection(true);
    await loadDeviceSet({ allowDraftRestore: false, preserveDraft: false });
    message(elements.draftMessage, "Reloaded the current device set.", "success");
  } catch (error) {
    message(elements.draftMessage, explainError(error), "error");
  } finally {
    busy = false;
    updateConnection(Boolean(device?.session));
  }
});
elements.overwrite.addEventListener("click", async () => {
  if (!window.confirm("This explicitly replaces the newer on-device set with your retained draft. Continue?")) return;
  await saveDraft({ explicitOverwrite: true });
});

updateConnection(false);
renderForm();
document.addEventListener("visibilitychange", () => {
  if (!document.hidden && state.connected) void keepSessionAlive();
});
void checkMidiPermission();
