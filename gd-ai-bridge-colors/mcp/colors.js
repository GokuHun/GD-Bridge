// Color channels (the level's palette). Pure string logic, no I/O, so it can be tested on its own.
//
// The palette lives in the level header as  kS38,<entry>|<entry>|...|  with one entry per channel.
// An entry is "key_value_key_value": 1/2/3 = R/G/B, 4 = player color (-1 none, 1 = P1, 2 = P2),
// 5 = blending, 6 = channel id, 7 = opacity, 9 = copied channel id, 10 = copy HSV, 17 = copy opacity.
// The mod's C++ side (src/Api.cpp, "color channels") implements the same rules. Keep both in sync.

export const CHANNEL_NAMES = {
  1000: "BG", 1001: "G1", 1002: "Line", 1003: "3DL", 1004: "Obj", 1005: "P1", 1006: "P2",
  1007: "LBG", 1009: "G2", 1010: "Black", 1011: "White", 1012: "Lighter",
};

const MAX_CHANNEL = 1012;

// What GD writes for a channel nobody has touched: white, fully opaque, no blending.
export const defaultEntry = (id) => `1_255_2_255_3_255_11_255_12_255_13_255_4_-1_6_${id}_7_1_15_1_18_0_8_1`;

export function parseEntry(entry) {
  const parts = entry.split("_");
  const fields = [];
  for (let i = 0; i + 1 < parts.length; i += 2) fields.push([parts[i], parts[i + 1]]);
  return fields;
}

export const joinEntry = (fields) => fields.map(([k, v]) => `${k}_${v}`).join("_");

const get = (fields, key) => fields.find(([k]) => k === key)?.[1];
const getNum = (fields, key, fallback = 0) => {
  const v = get(fields, key);
  return v === undefined || Number.isNaN(Number(v)) ? fallback : Number(v);
};

function set(fields, key, value) {
  const f = fields.find(([k]) => k === key);
  if (f) f[1] = String(value);
  else fields.push([key, String(value)]);
}

// --- header <-> channel entries ---

// Split a level header ("kS38,...,kA13,0,...") into its comma-separated parts and find the palette value.
function locatePalette(header) {
  const parts = header.split(",");
  for (let i = 0; i + 1 < parts.length; i += 2) if (parts[i] === "kS38") return { parts, index: i + 1 };
  return { parts, index: -1 };
}

// [{ id, raw }] in file order.
function readEntries(header) {
  const { parts, index } = locatePalette(header);
  if (index < 0) return [];
  return parts[index]
    .split("|")
    .filter((e) => e.trim())
    .map((raw) => ({ id: getNum(parseEntry(raw), "6"), raw }))
    .filter((e) => e.id > 0);
}

function writeEntries(header, entries) {
  const value = entries.map((e) => e.raw + "|").join("");
  const { parts, index } = locatePalette(header);
  if (index >= 0) parts[index] = value;
  else parts.push("kS38", value);
  return parts.join(",");
}

// --- JSON view of a channel ---

export function channelToJson(id, fields) {
  const r = getNum(fields, "1", 255), g = getNum(fields, "2", 255), b = getNum(fields, "3", 255);
  const hex = "#" + [r, g, b].map((v) => Math.max(0, Math.min(255, Math.round(v))).toString(16).padStart(2, "0")).join("");
  const out = {
    id,
    ...(CHANNEL_NAMES[id] ? { name: CHANNEL_NAMES[id] } : {}),
    r, g, b, hex,
    opacity: getNum(fields, "7", 1),
    blending: getNum(fields, "5") !== 0,
    player_color: getNum(fields, "4", -1),
  };
  if (getNum(fields, "9") > 0) {
    out.copy_id = getNum(fields, "9");
    out.copy_hsv = get(fields, "10") ?? "0a1a1a0a0";
    out.copy_opacity = getNum(fields, "17") !== 0;
  }
  out.raw = joinEntry(fields);
  return out;
}

export function getColors(header) {
  return {
    channels: readEntries(header).map((e) => channelToJson(e.id, parseEntry(e.raw))),
    note:
      "Only channels that exist in the level are listed; any other id is white, opaque. " +
      "Channels: 1-999 numbered, 1000 BG, 1001 G1, 1002 Line, 1003 3DL, 1004 Obj, 1005 P1, 1006 P2, 1007 LBG, 1009 G2, 1010 Black, 1011 White, 1012 Lighter.",
  };
}

// --- changing channels ---

function parseHex(hex) {
  const m = /^#?([0-9a-f]{6})$/i.exec(String(hex).trim());
  if (!m) throw new Error(`Bad hex color "${hex}". Use "#rrggbb".`);
  const n = parseInt(m[1], 16);
  return [(n >> 16) & 255, (n >> 8) & 255, n & 255];
}

const intIn = (v, lo, hi, name) => {
  const n = Math.round(Number(v));
  if (Number.isNaN(n) || n < lo || n > hi) throw new Error(`${name} must be a whole number from ${lo} to ${hi}`);
  return n;
};

// Merge one requested change into a channel's current entry (or a fresh default). Throws on bad input.
export function mergeChannel(id, base, c) {
  const fields = base.map(([k, v]) => [k, v]);

  if (c.raw !== undefined) {
    // A full entry, e.g. one returned earlier as "raw" (this is how to restore a previous state).
    const parsed = parseEntry(String(c.raw));
    fields.length = 0;
    fields.push(...parsed);
  }
  if (c.hex !== undefined) {
    const [r, g, b] = parseHex(c.hex);
    set(fields, "1", r); set(fields, "2", g); set(fields, "3", b);
  } else {
    if (c.r !== undefined) set(fields, "1", intIn(c.r, 0, 255, "r"));
    if (c.g !== undefined) set(fields, "2", intIn(c.g, 0, 255, "g"));
    if (c.b !== undefined) set(fields, "3", intIn(c.b, 0, 255, "b"));
  }
  if (c.opacity !== undefined) {
    const o = Number(c.opacity);
    if (Number.isNaN(o) || o < 0 || o > 1) throw new Error("opacity must be between 0 and 1");
    set(fields, "7", o);
  }
  // Absent keys are written as explicit 0 so a loaded entry can't keep an old value.
  if (c.blending !== undefined) set(fields, "5", c.blending ? 1 : 0);
  if (c.player_color !== undefined) {
    const pc = Number(c.player_color) === 0 ? -1 : intIn(c.player_color, -1, 2, "player_color");
    set(fields, "4", pc);
  }
  if (c.copy_id !== undefined) {
    const copy = intIn(c.copy_id, 0, MAX_CHANNEL, "copy_id");
    if (copy === id) throw new Error("A channel can't copy itself");
    set(fields, "9", copy);
    if (copy > 0 && get(fields, "10") === undefined) set(fields, "10", "0a1a1a0a0");
    if (copy === 0) set(fields, "17", 0);
  }
  if (c.copy_hsv !== undefined) set(fields, "10", String(c.copy_hsv));
  if (c.copy_opacity !== undefined) set(fields, "17", c.copy_opacity ? 1 : 0);
  for (const [k, v] of Object.entries(c.props ?? {})) set(fields, k, v);

  set(fields, "6", id);
  return fields;
}

// Apply {channels:[...]} to a level header. Nothing is changed if any channel is invalid.
export function setColorsInHeader(header, channels) {
  if (!Array.isArray(channels) || !channels.length) throw new Error('Send {"channels": [{"id": 1000, "hex": "#102040"}, ...]}');
  const entries = readEntries(header);
  const previous = {};
  const updated = [];

  for (const c of channels) {
    if (!c || c.id === undefined) throw new Error('Each channel needs an "id"');
    const id = intIn(c.id, 1, MAX_CHANNEL, "id");
    const existing = entries.find((e) => e.id === id);
    const base = existing ? parseEntry(existing.raw) : parseEntry(defaultEntry(id));
    const merged = mergeChannel(id, base, c);
    if (!(id in previous)) previous[id] = existing ? existing.raw : null;
    const raw = joinEntry(merged);
    if (existing) existing.raw = raw;
    else entries.push({ id, raw });
    if (!updated.includes(id)) updated.push(id);
  }

  return {
    header: writeEntries(header, entries),
    updated,
    // Send these back as {"id": ..., "raw": "..."} to undo; null means the channel didn't exist before.
    previous: Object.entries(previous).map(([id, raw]) => ({ id: Number(id), raw })),
  };
}
