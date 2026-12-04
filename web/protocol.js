export const Command = Object.freeze({
  hello: 1,
  status: 2,
  readSet: 3,
  listTracks: 4,
  beginSet: 5,
  writeSet: 6,
  validateSet: 7,
  commitSet: 8,
  cancel: 9,
  uploadBegin: 10,
  uploadData: 11,
  uploadCommit: 12,
  uploadCancel: 13,
});

export const Result = Object.freeze({
  ok: 0,
  error: 1,
  busy: 2,
  stale: 3,
  invalid: 4,
  notFound: 5,
  unsupported: 6,
  sessionExpired: 7,
  fileExists: 8,
  uploadError: 9,
});

const HEADER = [0x7d, 0x43, 0x48, 0x4d, 0x50, 1];
// Match the maximum SysEx payload accepted by the firmware parser.
const MAX_FRAME = 128;
const MAX_PAYLOAD = MAX_FRAME - 9;
const RESPONSE_BIT = 0x40;
const MAX_UPLOAD_BYTES = 64 * 1024 * 1024;
const MAX_UPLOAD_NAME_BYTES = 100;
const UPLOAD_CHUNK_BYTES = 96;
let midiAccessRequest = null;
const CRC32_TABLE = Uint32Array.from({ length: 256 }, (_, value) => {
  let crc = value;
  for (let bit = 0; bit < 8; bit += 1) {
    crc = (crc & 1) ? (crc >>> 1) ^ 0xedb88320 : crc >>> 1;
  }
  return crc >>> 0;
});

function assertUploadNotAborted(signal) {
  if (signal?.aborted) {
    const error = new Error("WAV upload canceled.");
    error.name = "AbortError";
    throw error;
  }
}

export function packUploadChunk(bytes) {
  const packed = [];
  for (let offset = 0; offset < bytes.length; offset += 7) {
    const count = Math.min(7, bytes.length - offset);
    let highBits = 0;
    for (let i = 0; i < count; i += 1) {
      if (bytes[offset + i] & 0x80) highBits |= 1 << i;
    }
    packed.push(highBits);
    for (let i = 0; i < count; i += 1) packed.push(bytes[offset + i] & 0x7f);
  }
  return packed;
}

async function computeFileCrc32(file, onProgress, signal) {
  let crc = 0xffffffff;
  const chunkSize = 64 * 1024;
  for (let offset = 0; offset < file.size; offset += chunkSize) {
    assertUploadNotAborted(signal);
    const bytes = new Uint8Array(await file.slice(offset, offset + chunkSize).arrayBuffer());
    for (const byte of bytes) {
      crc = CRC32_TABLE[(crc ^ byte) & 0xff] ^ (crc >>> 8);
    }
    onProgress(0.2 * Math.min(1, (offset + bytes.length) / file.size),
      "Checking local WAV file…");
  }
  return (crc ^ 0xffffffff) >>> 0;
}

export class EditorProtocolError extends Error {
  constructor(result, details = [], command = null) {
    super(result === Result.busy ? "CHOMPI is busy" :
      result === Result.stale ? "The set changed on the device" :
      result === Result.invalid ? "The device rejected the set" :
      result === Result.notFound ? "The requested data is unavailable" :
      "The device reported a protocol error");
    this.name = "EditorProtocolError";
    this.result = result;
    this.details = details;
    this.command = command;
  }
}

function crc7(bytes) {
  let crc = 0;
  for (const byte of bytes) {
    crc ^= byte & 0x7f;
    for (let bit = 0; bit < 7; bit += 1) {
      crc = (crc & 0x40) ? ((crc << 1) ^ 0x09) & 0x7f : (crc << 1) & 0x7f;
    }
  }
  return crc;
}

export function encodeFrame(command, sequence, payload = []) {
  if (!Number.isInteger(command) || command < 0 || command > 0x7f ||
      !Number.isInteger(sequence) || sequence < 0 || sequence > 0x7f ||
      payload.length > MAX_PAYLOAD ||
      payload.some((byte) => !Number.isInteger(byte) || byte < 0 || byte > 0x7f)) {
    throw new RangeError("Invalid or oversized SysEx frame");
  }
  const body = [...HEADER, command, sequence, ...payload];
  body.push(crc7(body));
  return new Uint8Array([0xf0, ...body, 0xf7]);
}

export function decodeFrame(message) {
  const bytes = Array.from(message);
  if (bytes[0] === 0xf0) bytes.shift();
  if (bytes.at(-1) === 0xf7) bytes.pop();
  if (bytes.length < 9 || bytes.length > MAX_FRAME ||
      HEADER.some((byte, index) => bytes[index] !== byte) ||
      bytes.some((byte) => byte > 0x7f) ||
      bytes[bytes.length - 1] !== crc7(bytes.slice(0, -1))) {
    throw new Error("Malformed CHOMPI SysEx message");
  }
  return {
    command: bytes[6],
    sequence: bytes[7],
    payload: Uint8Array.from(bytes.slice(8, -1)),
  };
}

export function encode7(value, digits) {
  if (!Number.isSafeInteger(value) || value < 0 || !Number.isInteger(digits) ||
      digits < 1 || digits > 5 || value >= 2 ** (7 * digits)) {
    throw new RangeError("Value does not fit the requested 7-bit width");
  }
  const bytes = [];
  for (let i = 0; i < digits; i += 1) {
    bytes.push(value & 0x7f);
    value = Math.floor(value / 128);
  }
  return bytes;
}

export function decode7(bytes, offset, digits) {
  if (offset < 0 || digits < 1 || digits > 5 || offset + digits > bytes.length) {
    throw new RangeError("Incomplete 7-bit integer");
  }
  let value = 0;
  for (let i = digits - 1; i >= 0; i -= 1) value = value * 128 + bytes[offset + i];
  return value;
}

export class MidiEditorDevice extends EventTarget {
  constructor(access, { timeoutMs = 3000 } = {}) {
    super();
    this.access = access;
    this.timeoutMs = timeoutMs;
    this.input = null;
    this.output = null;
    this.pending = new Map();
    this.sequence = 0;
    this.session = null;
    this.maxChunk = 0;
    this.onStateChange = () => this.dispatchEvent(new Event("statechange"));
    this.access.addEventListener("statechange", this.onStateChange);
  }

  static async requestAccess() {
    if (!navigator.requestMIDIAccess) {
      throw new Error("Web MIDI is unavailable. Use a desktop Chromium-based browser.");
    }
    if (!midiAccessRequest) {
      midiAccessRequest = navigator.requestMIDIAccess({ sysex: true })
        .finally(() => { midiAccessRequest = null; });
    }
    return midiAccessRequest;
  }

  get inputs() {
    return [...this.access.inputs.values()];
  }

  get outputs() {
    return [...this.access.outputs.values()];
  }

  async selectPorts(inputId, outputId) {
    await this.disconnect();
    this.input = this.access.inputs.get(inputId) ?? null;
    this.output = this.access.outputs.get(outputId) ?? null;
    if (!this.input || !this.output) throw new Error("Choose both a MIDI input and output.");
    await Promise.all([this.input.open(), this.output.open()]);
    this.input.onmidimessage = (event) => this.receive(event.data);
    this.input.addEventListener("statechange", this.onStateChange);
    this.output.addEventListener("statechange", this.onStateChange);
    await this.handshake();
  }

  async handshake() {
    if (!this.input || !this.output) {
      throw new Error("Choose both a MIDI input and output.");
    }
    const hello = await this.request(Command.hello);
    if (hello.length < 8) throw new Error("CHOMPI returned an incomplete handshake.");
    const session = decode7(hello, 0, 2);
    const maxChunk = hello[5];
    if (session === 0 || maxChunk === 0) {
      throw new Error("CHOMPI returned invalid editor capabilities.");
    }
    this.session = session;
    this.maxChunk = maxChunk;
  }

  async disconnect() {
    const oldInput = this.input;
    const oldOutput = this.output;
    if (this.input) {
      this.input.onmidimessage = null;
      this.input.removeEventListener("statechange", this.onStateChange);
    }
    if (this.output) this.output.removeEventListener("statechange", this.onStateChange);
    for (const pending of this.pending.values()) {
      clearTimeout(pending.timer);
      pending.reject(new Error("MIDI connection closed"));
    }
    this.pending.clear();
    this.input = null;
    this.output = null;
    this.session = null;
    const closing = [];
    if (oldInput) closing.push(oldInput.close());
    if (oldOutput) closing.push(oldOutput.close());
    await Promise.all(closing);
  }

  async close() {
    await this.disconnect();
    this.access.removeEventListener("statechange", this.onStateChange);
  }

  receive(message) {
    let frame;
    try {
      frame = decodeFrame(message);
    } catch {
      return;
    }
    const pending = this.pending.get(frame.sequence);
    if (!pending || frame.command !== (pending.command | RESPONSE_BIT)) return;
    this.pending.delete(frame.sequence);
    clearTimeout(pending.timer);
    if (frame.payload.length === 0) {
      pending.reject(new Error("CHOMPI returned an empty response."));
      return;
    }
    const result = frame.payload[0];
    if (result !== Result.ok) {
      pending.reject(new EditorProtocolError(
        result, [...frame.payload.slice(1)], pending.command,
      ));
      return;
    }
    pending.resolve(frame.payload.slice(1));
  }

  request(command, payload = []) {
    if (!this.output) return Promise.reject(new Error("No MIDI output is connected."));
    const sequence = this.sequence;
    this.sequence = (this.sequence + 1) & 0x7f;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(sequence);
        reject(new Error("CHOMPI did not respond. Check the selected ports and connection."));
      }, this.timeoutMs);
      this.pending.set(sequence, { command, resolve, reject, timer });
      try {
        this.output.send(encodeFrame(command, sequence, payload));
      } catch (error) {
        clearTimeout(timer);
        this.pending.delete(sequence);
        reject(error);
      }
    });
  }

  token() {
    if (this.session === null) throw new Error("Connect to CHOMPI first.");
    return encode7(this.session, 2);
  }

  async status() {
    if (this.session === null) await this.handshake();
    let response;
    try {
      response = await this.request(Command.status, this.token());
    } catch (error) {
      if (!(error instanceof EditorProtocolError) ||
          (error.result !== Result.sessionExpired && error.result !== Result.error) ||
          !this.input || !this.output) {
        throw error;
      }
      try {
        await this.handshake();
      } catch (handshakeError) {
        if (handshakeError instanceof EditorProtocolError &&
            handshakeError.result === Result.busy) throw error;
        throw handshakeError;
      }
      response = await this.request(Command.status, this.token());
    }
    if (response.length < 13) throw new Error("CHOMPI returned an incomplete status.");
    return {
      state: response[0],
      flags: response[1],
      validSet: Boolean(response[1] & 1),
      cardPresent: Boolean(response[1] & 2),
      uploadSupported: Boolean(response[1] & 4),
      recoveryBackup: Boolean(response[1] & 16),
      revision: decode7(response, 2, 5),
      setLength: decode7(response, 7, 3),
      maxSetBytes: decode7(response, 10, 3),
    };
  }

  async readSet(status) {
    if (!status.validSet) return null;
    const chunks = [];
    for (let offset = 0; offset < status.setLength;) {
      const amount = Math.min(80, status.setLength - offset);
      const response = await this.request(Command.readSet, [
        ...this.token(), ...encode7(offset, 3), amount,
      ]);
      if (response.length < 11) throw new Error("CHOMPI returned an incomplete set chunk.");
      const revision = decode7(response, 0, 5);
      const total = decode7(response, 5, 3);
      const returnedOffset = decode7(response, 8, 3);
      const bytes = response.slice(11);
      if (revision !== status.revision || total !== status.setLength ||
          returnedOffset !== offset || bytes.length === 0 || bytes.length > amount) {
        throw new Error("The set changed or the device returned an invalid chunk.");
      }
      chunks.push(...bytes);
      offset += bytes.length;
    }
    return new TextDecoder("ascii").decode(new Uint8Array(chunks));
  }

  async listTracks() {
    const results = [];
    for (let index = 0; index <= 512; index += 1) {
      let path = "";
      let total = 0;
      let length = 0;
      for (let offset = 0; ; ) {
        const response = await this.request(Command.listTracks, [
          ...this.token(), ...encode7(index, 2), offset,
        ]);
        if (response.length < 4) throw new Error("CHOMPI returned an incomplete file listing.");
        total = decode7(response, 0, 2);
        length = response[2];
        const returnedOffset = response[3];
        if (index >= total || length === 0) return results;
        if (returnedOffset !== offset || length > 127) {
          throw new Error("CHOMPI returned an invalid file listing.");
        }
        const bytes = response.slice(4);
        if (bytes.length === 0) throw new Error("CHOMPI returned an empty file-name chunk.");
        path += new TextDecoder("ascii").decode(bytes);
        offset += bytes.length;
        if (offset >= length) break;
      }
      if (path.length !== length) throw new Error("CHOMPI returned a truncated file name.");
      results.push(path);
    }
    throw new Error("CHOMPI file listing exceeded the safety limit.");
  }

  async saveSet(json, revision) {
    await this.status();
    const data = new TextEncoder().encode(json);
    if (data.length === 0 || data.length > 16 * 1024) {
      throw new Error("The set must be between 1 byte and 16 KiB.");
    }
    await this.request(Command.beginSet, [
      ...this.token(), ...encode7(revision, 5), ...encode7(data.length, 3),
    ]);
    try {
      const chunkSize = Math.min(this.maxChunk, 80);
      for (let offset = 0; offset < data.length; offset += chunkSize) {
        const chunk = [...data.slice(offset, offset + chunkSize)];
        await this.request(Command.writeSet, [
          ...this.token(), ...encode7(offset, 3), ...chunk,
        ]);
      }
      await this.request(Command.validateSet, this.token());
      await this.request(Command.commitSet, this.token());
    } catch (error) {
      try {
        await this.request(Command.cancel, this.token());
      } catch (cancelError) {
        error.cancelError = cancelError;
      }
      throw error;
    }
  }

  async uploadFile(file, { onProgress = () => {}, signal } = {}) {
      if (!file || !Number.isSafeInteger(file.size) || file.size < 44 ||
          file.size > MAX_UPLOAD_BYTES) {
        throw new Error("Choose a WAV between 44 bytes and 64 MiB.");
      }
      const name = file.name;
      if (typeof name !== "string" || name.length === 0 || name.length > MAX_UPLOAD_NAME_BYTES ||
          !/^[\x20-\x7e]+$/.test(name) ||
          /[\\/:*?"<>|]/.test(name) || name === "." || name === ".." ||
          /[ .]$/.test(name) || !/\.wav$/i.test(name)) {
        throw new Error("Use an ASCII .wav filename (max 100 characters) without path separators or FAT-forbidden characters.");
      }
      const nameBytes = [...new TextEncoder().encode(name)];
      if (nameBytes.length !== name.length) {
        throw new Error("The WAV filename must use ASCII characters.");
      }
      await this.status();
      assertUploadNotAborted(signal);
      const checksum = await computeFileCrc32(file, onProgress, signal);
      assertUploadNotAborted(signal);
      const begin = await this.request(Command.uploadBegin, [
        ...this.token(), ...encode7(file.size, 5), ...encode7(checksum, 5),
        nameBytes.length, ...nameBytes,
      ]);
      const staleTemporaryRemoved = begin[0] === 1;
      try {
        for (let offset = 0; offset < file.size; offset += UPLOAD_CHUNK_BYTES) {
          assertUploadNotAborted(signal);
          const bytes = new Uint8Array(
            await file.slice(offset, offset + UPLOAD_CHUNK_BYTES).arrayBuffer(),
          );
          const response = await this.request(Command.uploadData, [
            ...this.token(), ...encode7(offset, 4), bytes.length,
            ...packUploadChunk(bytes),
          ]);
          if (response.length < 4 ||
              decode7(response, 0, 4) !== offset + bytes.length) {
            throw new Error("CHOMPI acknowledged an unexpected WAV upload offset.");
          }
          onProgress(0.2 + 0.75 * ((offset + bytes.length) / file.size),
            `Uploading WAV… ${Math.floor(100 * (offset + bytes.length) / file.size)}%`);
        }
        assertUploadNotAborted(signal);
        await this.request(Command.uploadCommit, this.token());
        onProgress(1, "WAV uploaded and verified.");
        return { path: `TRACKS/${name}`, staleTemporaryRemoved };
      } catch (error) {
        try {
          await this.request(Command.uploadCancel, this.token());
        } catch (cancelError) {
          error.cancelError = cancelError;
        }
        throw error;
      }
    }
  }
