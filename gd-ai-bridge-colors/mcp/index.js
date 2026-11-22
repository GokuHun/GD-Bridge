#!/usr/bin/env node
// MCP adapter for the GD AI Bridge mod: exposes the mod's local HTTP API as MCP tools.
import { McpServer } from "@modelcontextprotocol/sdk/server/mcp.js";
import { StdioServerTransport } from "@modelcontextprotocol/sdk/server/stdio.js";
import { z } from "zod";
import * as offline from "./offline.js";

const BASE = process.env.GD_BRIDGE_URL ?? "http://127.0.0.1:7312";

// Live: talk to the mod. If the game is closed, edit the save file instead (offline mode).
async function call(method, path, body) {
  let res;
  try {
    res = await fetch(BASE + path, {
      method,
      headers: body ? { "Content-Type": "application/json" } : {},
      body: body ? JSON.stringify(body) : undefined,
    });
  } catch {
    if (offline.isGameRunning()) {
      throw new Error(`Geometry Dash is running but the mod doesn't answer at ${BASE}. Is GD AI Bridge installed and enabled?`);
    }
    return offline.request(method, path, body ?? {});
  }
  const text = await res.text();
  let data;
  try {
    data = JSON.parse(text);
  } catch {
    if (res.status === 404) {
      throw new Error(`The installed GD AI Bridge mod doesn't have ${path.split("?")[0]}. It is an older build: install the updated mod (with color support) and restart the game.`);
    }
    throw new Error(`Unexpected answer from the mod (HTTP ${res.status})`);
  }
  if (!res.ok) throw new Error(data.error ?? `HTTP ${res.status}`);
  return data;
}

// Level management only makes sense offline; live, the open level is whatever the editor shows.
async function callOffline(method, path, body) {
  const live = await fetch(BASE + "/status").then(() => true, () => false);
  if (live) throw new Error("The game is running. Open the level in the editor yourself, or close the game to manage levels offline.");
  if (offline.isGameRunning()) throw new Error("Geometry Dash is running. Close it completely to manage levels offline.");
  return offline.request(method, path, body ?? {});
}

function query(params) {
  const entries = Object.entries(params).filter(([, v]) => v !== undefined);
  return entries.length ? "?" + new URLSearchParams(entries.map(([k, v]) => [k, String(v)])) : "";
}

const result = (data) => ({ content: [{ type: "text", text: JSON.stringify(data) }] });

const server = new McpServer({ name: "gd-ai-bridge", version: "0.3.0" });

function tool(name, description, inputSchema, run) {
  server.registerTool(name, { description, inputSchema }, async (args) => {
    try {
      return result(await run(args));
    } catch (e) {
      return { content: [{ type: "text", text: e.message }], isError: true };
    }
  });
}

const objectSchema = z.object({
  id: z.number().int().describe("GD object ID, e.g. 1 = default block, 8 = spike. See gd_reference for more"),
  x: z.number().describe("X position. 1 block = 30 units; grid cell centers are 15, 45, 75..."),
  y: z.number().describe("Y position, same units as x; 15 = first row above the ground"),
  rotation: z.number().optional().describe("Degrees, clockwise"),
  scale: z.number().optional(),
  scale_x: z.number().optional(),
  scale_y: z.number().optional(),
  flip_x: z.boolean().optional(),
  flip_y: z.boolean().optional(),
  groups: z.array(z.number().int()).optional().describe("Group IDs (for triggers)"),
  props: z
    .record(z.string(), z.union([z.string(), z.number()]))
    .optional()
    .describe("Any other raw GD object property by key, e.g. {\"21\": 3} = main color channel 3"),
});

// Same fields minus the position, for tools that place many copies of one object.
const templateFields = objectSchema.omit({ x: true, y: true }).shape;

// Which objects a tool acts on: explicit uids, or everything inside an area.
const targetFields = {
  uids: z.array(z.number().int()).optional(),
  region: z
    .object({
      x_min: z.number().optional(),
      x_max: z.number().optional(),
      y_min: z.number().optional(),
      y_max: z.number().optional(),
    })
    .optional()
    .describe("Alternative to uids: all objects inside this area"),
};

tool(
  "gd_status",
  "Check the connection: live (editor open: level name, object count, playtest state) or offline (game closed: " +
    "editing the save file directly; playtests and selection need the game).",
  {},
  () => call("GET", "/status"),
);

tool(
  "gd_reference",
  "Coordinate system, common object IDs (blocks, spikes, pads, orbs, portals, triggers) and measured jump physics " +
    "(heights and lengths per speed, pads, orbs, ship). Call once before building.",
  {},
  async () => {
    const info = await call("GET", "/");
    // Offline there is no mod to ask, so fall back to the copy shipped with the adapter.
    const { units, common_object_ids, physics } = info.offline ? offline.REFERENCE : info;
    return { units, common_object_ids, physics };
  },
);

tool(
  "gd_list_levels",
  "List your local (created) levels and which one offline mode is working on. Offline only (game closed).",
  {},
  () => callOffline("GET", "/levels"),
);

tool(
  "gd_open_level",
  "Choose which local level to edit while the game is closed (by name). Offline only; live, the level open in " +
    "the editor is used. Without this, offline mode uses your most recently created level.",
  { name: z.string() },
  (a) => callOffline("POST", "/levels/open", a),
);

tool(
  "gd_export_level",
  "Save the level open in offline mode as a .gdlvl file (default: on the Desktop), which the user can import " +
    "in Geometry Dash 2.209+ even while the game is running. Offline only (game closed).",
  { path: z.string().optional().describe("Full file path; default Desktop\\<level name>.gdlvl") },
  (a) => callOffline("POST", "/levels/export", a),
);

tool(
  "gd_create_level",
  "Create a new empty local level and open it for editing. Offline only (game closed); it shows up at the top " +
    "of your Created levels next time you start the game.",
  { name: z.string() },
  (a) => callOffline("POST", "/levels/create", a),
);

tool(
  "gd_get_objects",
  "List objects in the open level, optionally only within an x range. Compact by default: " +
    "'uid,id,x,y[,rotation,scale_x,scale_y];...' (rotation/scale only when not default).",
  {
    x_min: z.number().optional(),
    x_max: z.number().optional(),
    offset: z.number().int().optional(),
    limit: z.number().int().optional().describe("Default 1000"),
    json: z.boolean().optional().describe("Full JSON per object instead of the compact format"),
    raw: z.boolean().optional().describe("JSON only: also return each object's raw GD save string"),
  },
  ({ json, raw, ...a }) =>
    call("GET", "/objects" + query({ ...a, raw: raw ? 1 : undefined, format: json || raw ? undefined : "compact" })),
);

tool(
  "gd_map",
  "ASCII map of a level area, one character per block (# block, ^ hazard, o orb, _ pad, P portal...). " +
    "The cheapest way to see the layout. Defaults to 60 x 12 blocks from x_min.",
  {
    x_min: z.number().optional(),
    x_max: z.number().optional(),
    y_min: z.number().optional(),
    y_max: z.number().optional(),
  },
  (a) => call("GET", "/map" + query(a)),
);

tool(
  "gd_get_selection",
  "List the objects the user currently has selected in the editor.",
  { raw: z.boolean().optional() },
  (a) => call("GET", "/selection" + query({ raw: a.raw ? 1 : undefined })),
);

tool(
  "gd_get_level_string",
  "Get the full raw level string (all objects and level settings) of the open level.",
  {},
  () => call("GET", "/level-string"),
);

// Returns a real image to the AI instead of JSON text.
server.registerTool(
  "gd_screenshot",
  {
    description:
      "Take a screenshot of the editor exactly as the user sees it (current view, colors, objects) so you can look at " +
      "the level. Needs the game open with the level in the editor. Pass x/y/zoom to look at a specific spot " +
      "(the response text says which area is visible); the user's own view is restored afterwards.",
    inputSchema: {
      x: z.number().optional().describe("Look at this level x (center of the picture). Omit to use the current view"),
      y: z.number().optional().describe("Level y at the center of the picture"),
      zoom: z.number().optional().describe("0.1-4, 1 = normal; lower shows more of the level"),
      restore: z.boolean().optional().describe("Put the user's view back after the shot (default true)"),
      format: z.enum(["png", "jpg"]).optional().describe("jpg is smaller; default png"),
    },
  },
  async (a) => {
    try {
      const shot = await call("GET", "/screenshot" + query({ ...a, restore: a.restore === undefined ? undefined : a.restore ? 1 : 0 }));
      return {
        content: [
          { type: "image", data: shot.image_base64, mimeType: shot.mime },
          { type: "text", text: JSON.stringify({ view: shot.view }) },
        ],
      };
    } catch (e) {
      return { content: [{ type: "text", text: e.message }], isError: true };
    }
  },
);

tool(
  "gd_camera",
  "Move the editor camera: x / y = the level point to put at the screen center (1 block = 30), zoom 0.1-4 (1 = normal, " +
    "lower shows more). Send nothing to just read the current view. Returns the real view and the visible area " +
    "(the editor may clamp the position). Use it to scroll the user's editor, or use gd_screenshot with x/y/zoom to look without moving it.",
  { x: z.number().optional(), y: z.number().optional(), zoom: z.number().optional() },
  (a) => call("POST", "/camera", a),
);

const colorChannelSchema = z.object({
  id: z
    .number()
    .int()
    .describe("Channel id: 1-999 numbered channels, 1000 BG, 1001 G1, 1002 Line, 1003 3DL, 1004 Obj, 1005 P1, 1006 P2, 1007 LBG, 1009 G2, 1010 Black, 1011 White, 1012 Lighter"),
  hex: z.string().optional().describe('Color as "#rrggbb" (alternative to r/g/b)'),
  r: z.number().int().optional().describe("Red 0-255"),
  g: z.number().int().optional().describe("Green 0-255"),
  b: z.number().int().optional().describe("Blue 0-255"),
  opacity: z.number().optional().describe("0-1"),
  blending: z.boolean().optional().describe("Additive blending"),
  player_color: z.number().int().optional().describe("1 = follow Player 1 color, 2 = Player 2 color, -1 = use the fixed color"),
  copy_id: z.number().int().optional().describe("Copy the color of another channel (0 = stop copying)"),
  copy_hsv: z.string().optional().describe('HSV change for a copied channel: "hue a sat a bright a satAbs a brightAbs", default "0a1a1a0a0"'),
  copy_opacity: z.boolean().optional().describe("Also copy the other channel's opacity"),
  raw: z.string().optional().describe("A full raw channel entry, as returned in a previous result's raw/previous (restores it)"),
  props: z.record(z.string(), z.union([z.string(), z.number()])).optional().describe("Any other raw channel property by key"),
});

tool(
  "gd_get_colors",
  "Read the level's color palette: every color channel that exists (id, name, r/g/b, #hex, opacity, blending, " +
    "player color, copy settings). Call this before changing colors.",
  {},
  () => call("GET", "/colors"),
);

tool(
  "gd_set_colors",
  "Create or change color channels (the level's palette) in one call: set a color by hex or r/g/b, plus opacity, " +
    "blending, player color or copy-from-channel. Only the fields you send change. Returns the new values and the " +
    "previous raw entries (send one back as {id, raw} to restore it). Not part of the editor's undo history. " +
    "Objects pick up a channel through their color-channel property (props 21 = main, 22 = detail).",
  { channels: z.array(colorChannelSchema) },
  (a) => call("POST", "/colors", a),
);

tool(
  "gd_add_objects",
  "Add objects to the open level. All objects are added as a single undo step. Returns the new objects' uids.",
  {
    objects: z.array(objectSchema).optional(),
    raw: z.string().optional().describe("Alternative: raw GD object string, objects separated by ';'"),
  },
  (a) => call("POST", "/objects", a),
);

tool(
  "gd_fill",
  "Fill a rectangle with one object type (e.g. a wall or floor of blocks) in a single call. " +
    "Corners are object positions, e.g. x1=15,y1=15,x2=285,y2=75 fills 10x3 blocks. Single undo step.",
  {
    ...templateFields,
    x1: z.number(),
    y1: z.number(),
    x2: z.number(),
    y2: z.number(),
    step: z.number().optional().describe("Spacing, default 30 (one block)"),
    step_x: z.number().optional(),
    step_y: z.number().optional(),
  },
  (a) => call("POST", "/objects/fill", a),
);

tool(
  "gd_line",
  "Place one object type along a line, e.g. a row of spikes or a diagonal of orbs. Single undo step.",
  {
    ...templateFields,
    x1: z.number(),
    y1: z.number(),
    x2: z.number(),
    y2: z.number().optional().describe("Defaults to y1 (horizontal line)"),
    step: z.number().optional().describe("Spacing, default 30"),
    count: z.number().int().optional().describe("Alternative to step: exactly this many objects, evenly spaced"),
  },
  (a) => call("POST", "/objects/line", a),
);

tool(
  "gd_copy",
  "Duplicate objects (by uids or region) with an offset; 'times' repeats it, each copy shifted by dx,dy more. " +
    "Great for repeating a pattern. Single undo step.",
  { ...targetFields, dx: z.number(), dy: z.number().optional(), times: z.number().int().optional() },
  (a) => call("POST", "/objects/copy", a),
);

tool(
  "gd_move",
  "Move objects (by uids or region) by dx,dy. Keeps their uids. Single undo step.",
  { ...targetFields, dx: z.number(), dy: z.number().optional() },
  (a) => call("POST", "/objects/move", a),
);

tool(
  "gd_update",
  "Change properties of existing objects (by uids or region): id, position, rotation, scale, flip, groups, props. " +
    "The objects are replaced, so they get new uids (returned); undoing takes 2 steps.",
  { ...targetFields, set: objectSchema.partial() },
  (a) => call("POST", "/objects/update", a),
);

tool(
  "gd_delete_objects",
  "Delete objects by uids or inside a region. Single undo step.",
  targetFields,
  (a) => call("POST", "/objects/delete", a),
);

tool(
  "gd_select",
  "Select objects in the editor by uid so the user can see them. Empty list deselects all.",
  { uids: z.array(z.number().int()) },
  (a) => call("POST", "/select", a),
);

tool("gd_undo", "Undo the last editor action.", {}, () => call("POST", "/undo"));

tool(
  "gd_test",
  "Play the level automatically with a planned list of inputs and get the result: passed/died, where the player " +
    "died, which objects were next to it, progress % and the player's path ('x,y;...'). The game plays the inputs " +
    "itself at exact positions. Use it to check that a section is beatable, then fix the level or the inputs and retry. " +
    "A cube tap while airborne does nothing: read the path to see where the player lands, and press after landing " +
    "(or from the edge of a block).",
  {
    inputs: z
      .array(
        z.object({
          x: z.number().describe("Player x where the button is pressed"),
          release: z.number().optional().describe("Player x where it is released; omit for a short tap (one jump)"),
        }),
      )
      .optional()
      .describe("Button presses in order. Holding works for ship/wave/ufo and repeated cube jumps"),
    until_x: z.number().optional().describe("Counts as passed at this x. Default: just past the last object"),
    speed: z.number().optional().describe("Game speed while testing, 0.25-4 (default 1)"),
    timeout: z.number().optional().describe("Seconds before giving up (default 120)"),
    path_step: z.number().optional().describe("Record the path every N units of x (5-300, default 30)"),
  },
  (a) => call("POST", "/test", a),
);

tool(
  "gd_playtest",
  "Start or stop the editor playtest.",
  { action: z.enum(["start", "stop"]) },
  (a) => call("POST", "/playtest", a),
);

await server.connect(new StdioServerTransport());
