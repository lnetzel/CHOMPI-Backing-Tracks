const BPM_TOKEN = /^(-?)(0|[1-9]\d*)(?:\.(\d+))?(?:[eE]([+-]?\d+))?$/;
const MAX_U32 = 0xffffffff;

// Decimal-string math keeps half-up rounding identical to the device parser.
export function parseBpmHundredths(token) {
  if (typeof token !== "string" || token.length === 0 || token.length >= 64) return null;
  const match = BPM_TOKEN.exec(token);
  if (!match || match[1] === "-") return null;
  const integer = match[2];
  const fraction = match[3] ?? "";
  const exponent = Number(match[4] ?? "0");
  if (!Number.isInteger(exponent) || Math.abs(exponent) > 10000) return null;
  const digits = integer + fraction;
  let first = 0;
  while (first < digits.length && digits[first] === "0") first += 1;
  if (first === digits.length) return null;
  const significant = digits.slice(first);
  const decimalOrder = exponent - fraction.length + significant.length - 1;
  if (decimalOrder === 1) {
    if (significant[0] < "3") return null;
  } else if (decimalOrder === 2) {
    if (significant[0] > "3" ||
        (significant[0] === "3" && /[1-9]/.test(significant.slice(1)))) return null;
  } else {
    return null;
  }

  const shift = exponent - fraction.length + 2;
  let rounded;
  if (shift >= 0) {
    if (significant.length + shift > 5) return null;
    rounded = BigInt(significant) * (10n ** BigInt(shift));
  } else {
    const discarded = -shift;
    const kept = Math.max(0, significant.length - discarded);
    if (kept > 5) return null;
    rounded = kept ? BigInt(significant.slice(0, kept)) : 0n;
    if (discarded <= significant.length &&
        significant[kept] >= "5") rounded += 1n;
  }
  if (rounded < 3000n || rounded > 30000n) return null;
  return Number(rounded);
}

export function validatePath(path) {
  if (typeof path !== "string" || !/^[\x20-\x7e]+$/.test(path) ||
      path.length > 127 || !path.startsWith("TRACKS/")) return false;
  const segments = path.split("/");
  return segments.length >= 2 &&
    segments.every((segment) => segment.length > 0 && segment !== "." &&
      segment !== ".." && !segment.includes("\\") && !segment.includes(":") &&
      !segment.includes('"'));
}

export function validateDraft(draft) {
  const errors = [];
  if (!draft || !Array.isArray(draft.songs)) return ["The set must contain a songs array."];
  if (draft.songs.length < 1 || draft.songs.length > 30) {
    errors.push("The set must contain 1 to 30 tracks.");
  }
  draft.songs.forEach((song, index) => {
    const prefix = `Track ${index + 1}: `;
    if (!validatePath(song.file)) errors.push(`${prefix}choose a valid TRACKS/ WAV path.`);
    if (parseBpmHundredths(song.bpm) === null) {
      errors.push(`${prefix}BPM must be 30–300; at most two decimal places are saved for edits.`);
    }
    const [numerator, denominator] = song.meter ?? [];
    if (!Number.isInteger(numerator) || !Number.isInteger(denominator) ||
        numerator < 2 || numerator > 12 ||
        (denominator !== 4 && denominator !== 8) ||
        (denominator === 8 && numerator < 3)) {
      errors.push(`${prefix}meter must be 2/4–12/4 or 3/8–12/8.`);
    }
    if (!Number.isInteger(song.first_downbeat_ms) || song.first_downbeat_ms < 0 ||
        song.first_downbeat_ms > MAX_U32) {
      errors.push(`${prefix}first downbeat must be an integer from 0 to 4294967295 ms.`);
    }
    if (!["auto", "wait", "loop"].includes(song.advance)) {
      errors.push(`${prefix}advance must be auto, wait, or loop.`);
    }
    if (typeof song.midi_clock !== "boolean") {
      errors.push(`${prefix}MIDI clock must be on or off.`);
    }
  });
  return errors;
}

export function parseSetJson(json) {
  const value = JSON.parse(json);
  if (value.version !== 1 || !Array.isArray(value.songs)) {
    throw new Error("The device set is not a version 1 backing-track set.");
  }
  const bpmTokens = [...json.matchAll(/"bpm"\s*:\s*(-?(?:0|[1-9]\d*)(?:\.\d+)?(?:[eE][+-]?\d+)?)/g)]
    .map((match) => match[1]);
  if (bpmTokens.length !== value.songs.length) {
    throw new Error("Could not preserve the device's original BPM values.");
  }
  return {
    version: 1,
    songs: value.songs.map((song, index) => ({
      file: song.file,
      bpm: bpmTokens[index],
      bpmToken: bpmTokens[index],
      meter: [...song.meter],
      first_downbeat_ms: song.first_downbeat_ms,
      advance: song.advance,
      midi_clock: song.midi_clock ?? true,
    })),
  };
}

export function serializeSet(draft) {
  const songs = draft.songs.map((song) => {
    const hundredths = parseBpmHundredths(song.bpm);
    const bpm = song.bpm === song.bpmToken ? song.bpmToken :
      `${Math.floor(hundredths / 100)}.${String(hundredths % 100).padStart(2, "0")}`;
    return {
      file: song.file,
      bpm,
      meter: song.meter,
      first_downbeat_ms: song.first_downbeat_ms,
      advance: song.advance,
      midi_clock: song.midi_clock,
    };
  });
  const entries = songs.map((song) =>
    `    {\n` +
    `      "file": ${JSON.stringify(song.file)},\n` +
    `      "bpm": ${song.bpm},\n` +
    `      "meter": [${song.meter[0]}, ${song.meter[1]}],\n` +
    `      "first_downbeat_ms": ${song.first_downbeat_ms},\n` +
    `      "advance": ${JSON.stringify(song.advance)},\n` +
    `      "midi_clock": ${song.midi_clock}\n` +
    `    }`);
  return `{\n  "version": 1,\n  "songs": [\n${entries.join(",\n")}\n  ]\n}\n`;
}
