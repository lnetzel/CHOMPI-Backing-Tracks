import assert from "node:assert/strict";
import {
  Command,
  decode7,
  decodeFrame,
  encode7,
  encodeFrame,
  MidiEditorDevice,
  packUploadChunk,
} from "../protocol.js";
import {
  parseBpmHundredths,
  parseSetJson,
  serializeSet,
  validateDraft,
  validatePath,
} from "../validation.js";

for (const [token, expected] of [
  ["30", 3000],
  ["30.004", 3000],
  ["30.005", 3001],
  ["3e1", 3000],
  ["1.2e2", 12000],
  ["300", 30000],
]) {
  assert.equal(parseBpmHundredths(token), expected);
}
for (const token of ["29.999", "300.001", "0", "-120", "1e10001", "30."] ) {
  assert.equal(parseBpmHundredths(token), null, token);
}

for (const path of ["TRACKS/song.wav", "TRACKS/live/set.wav"]) {
  assert.equal(validatePath(path), true, path);
}
for (const path of [
  "song.wav",
  "TRACKS/../secret.wav",
  "TRACKS//song.wav",
  "TRACKS/dir\\song.wav",
  "TRACKS/C:/song.wav",
  'TRACKS/quoted"name.wav',
  "TRACKS/café.wav",
  `TRACKS/${"a".repeat(121)}.wav`,
]) {
  assert.equal(validatePath(path), false, path);
}

const original = `{
  "version": 1,
  "songs": [{
    "file": "TRACKS/song.wav",
    "bpm": 120.123456,
    "meter": [4, 4],
    "first_downbeat_ms": 12,
    "advance": "wait"
  }]
}`;
const parsed = parseSetJson(original);
assert.equal(parsed.songs[0].midi_clock, true);
assert.match(serializeSet(parsed), /"bpm": 120\.123456/);
parsed.songs[0].bpm = "121.2";
assert.match(serializeSet(parsed), /"bpm": 121\.20/);
assert.deepEqual(validateDraft(parsed), []);
parsed.songs[0].first_downbeat_ms = 0x100000000;
assert.ok(validateDraft(parsed).some((error) => error.includes("downbeat")));

const payload = [0, 1, 0x7f, 64];
const frame = encodeFrame(7, 23, payload);
const decoded = decodeFrame(frame);
assert.equal(decoded.command, 7);
assert.equal(decoded.sequence, 23);
assert.deepEqual([...decoded.payload], payload);
const damaged = frame.slice();
damaged[damaged.length - 2] ^= 1;
assert.throws(() => decodeFrame(damaged));
assert.deepEqual(encode7(0x1ffff, 3), [127, 127, 7]);
assert.equal(decode7(encode7(0x1ffff, 3), 0, 3), 0x1ffff);
assert.deepEqual(
  packUploadChunk(Uint8Array.from([0x81, 0x7f, 0x82, 0x7e, 0x83, 0x7d, 0x84])),
  [0x55, 1, 0x7f, 2, 0x7e, 3, 0x7d, 4],
);

class FakeInput extends EventTarget {
  constructor() {
    super();
    this.id = "input";
    this.name = "CHOMPI MIDI In";
    this.state = "connected";
    this.onmidimessage = null;
  }
  async open() {}
  async close() {}
}

class FakeOutput extends EventTarget {
  constructor(input, setJson) {
    super();
    this.id = "output";
    this.name = "CHOMPI MIDI Out";
    this.state = "connected";
    this.input = input;
    this.setBytes = new TextEncoder().encode(setJson);
    this.revision = 0x1234;
    this.paths = ["TRACKS/song.wav"];
    this.commands = [];
    this.expireNextStatus = null;
  }
  async open() {}
  async close() {}
  send(message) {
    const request = decodeFrame(message);
    this.commands.push({ command: request.command, payload: [...request.payload] });
    let response = [];
    switch (request.command) {
      case Command.hello:
        response = [0, ...encode7(0x1234, 2), ...encode7(16384, 3), 20, 7, 0];
        break;
      case Command.status:
        if (this.expireNextStatus !== null) {
          response = [this.expireNextStatus];
          this.expireNextStatus = null;
        } else {
          response = [
            0, 0, 3, ...encode7(this.revision, 5),
            ...encode7(this.setBytes.length, 3), ...encode7(16384, 3),
          ];
        }
        break;
      case Command.readSet: {
        const offset = decode7(request.payload, 2, 3);
        const count = request.payload[5];
        response = [
          0, ...encode7(this.revision, 5), ...encode7(this.setBytes.length, 3),
          ...encode7(offset, 3), ...this.setBytes.slice(offset, offset + count),
        ];
        break;
      }
      case Command.listTracks: {
        const index = decode7(request.payload, 2, 2);
        const offset = request.payload[4];
        const path = this.paths[index] ?? "";
        response = [
          0, ...encode7(this.paths.length, 2), path.length, offset,
          ...new TextEncoder().encode(path).slice(offset, offset + 100),
        ];
        break;
      }
      case Command.beginSet:
      case Command.writeSet:
      case Command.validateSet:
      case Command.commitSet:
      case Command.cancel:
        response = [0];
        break;
      case Command.uploadBegin:
        response = [0, 0];
        break;
      case Command.uploadData: {
        const offset = decode7(request.payload, 2, 4);
        response = [0, ...encode7(offset + request.payload[6], 4)];
        break;
      }
      case Command.uploadCommit:
      case Command.uploadCancel:
        response = [0];
        break;
      default:
        return;
    }
    queueMicrotask(() => this.input.onmidimessage?.({
      data: encodeFrame(request.command | 0x40, request.sequence, response),
    }));
  }
}

const fakeSet = JSON.stringify({
  version: 1,
  songs: [{
    file: `TRACKS/${"a".repeat(80)}.wav`,
    bpm: 120,
    meter: [4, 4],
    first_downbeat_ms: 0,
    advance: "wait",
  }],
});
const fakeInput = new FakeInput();
const fakeOutput = new FakeOutput(fakeInput, fakeSet);
const fakeAccess = new EventTarget();
fakeAccess.inputs = new Map([[fakeInput.id, fakeInput]]);
fakeAccess.outputs = new Map([[fakeOutput.id, fakeOutput]]);
const device = new MidiEditorDevice(fakeAccess, { timeoutMs: 100 });
await device.selectPorts(fakeInput.id, fakeOutput.id);
assert.equal(device.session, 0x1234);
assert.equal(device.maxChunk, 20);
const status = await device.status();
assert.equal(status.revision, 0x1234);
assert.equal(await device.readSet(status), fakeSet);
assert.deepEqual(await device.listTracks(), ["TRACKS/song.wav"]);
await device.saveSet(fakeSet, status.revision);
assert.ok(fakeOutput.commands.some(({ command }) => command === Command.validateSet));
assert.ok(fakeOutput.commands.filter(({ command }) => command === Command.writeSet).length > 1);
const localBytes = Uint8Array.from({ length: 205 }, (_, index) => (index * 53) & 0xff);
const localFile = {
  name: "local.wav",
  size: localBytes.length,
  slice(start, end) {
    return {
      async arrayBuffer() {
        const sliced = localBytes.slice(start, end);
        return sliced.buffer;
      },
    };
  },
};
const upload = await device.uploadFile(localFile);
assert.equal(upload.path, "TRACKS/local.wav");
assert.ok(fakeOutput.commands.filter(({ command }) => command === Command.uploadData).length > 1);
assert.ok(fakeOutput.commands.some(({ command }) => command === Command.uploadCommit));
fakeOutput.expireNextStatus = 7;
assert.equal((await device.status()).revision, status.revision);
assert.equal(fakeOutput.commands.filter(({ command }) => command === Command.hello).length, 2);
fakeOutput.expireNextStatus = 1;
assert.equal((await device.status()).revision, status.revision);
assert.equal(fakeOutput.commands.filter(({ command }) => command === Command.hello).length, 3);
await device.close();

console.log("web editor tests: OK");
