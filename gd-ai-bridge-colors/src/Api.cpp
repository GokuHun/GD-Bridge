// Editor API endpoints. Every handler runs on the main thread (see Server.cpp).
#include "Api.hpp"

#include <Geode/Geode.hpp>
#include <Geode/utils/base64.hpp>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <map>
#include <unordered_set>

using namespace geode::prelude;

namespace {
    // GET params arrive as strings, POST bodies as numbers; accept both.
    double num(matjson::Value const& input, std::string_view key, double fallback) {
        if (!input.contains(key)) return fallback;
        auto const& v = input[key];
        if (v.isNumber()) return v.asDouble().unwrapOr(fallback);
        if (v.isString()) return numFromString<double>(v.asString().unwrap()).unwrapOr(fallback);
        return fallback;
    }

    bool flag(matjson::Value const& input, std::string_view key) {
        if (!input.contains(key)) return false;
        auto const& v = input[key];
        if (v.isString()) return v.asString().unwrap() == "1" || v.asString().unwrap() == "true";
        return v.asBool().unwrapOr(false);
    }

    LevelEditorLayer* editor() {
        auto lel = LevelEditorLayer::get();
        return lel && lel->m_editorUI ? lel : nullptr;
    }

    ApiResult notInEditor() {
        return ApiResult::error(409, "Not in the level editor. Open a level in the editor first.");
    }

    // The editor layer puts the ground at y = 90, level data at y = 0.
    // The API always uses level data coordinates, both for reading and writing.
    constexpr float GROUND_OFFSET = 90.f;

    matjson::Value objectToJson(GameObject* obj, bool withRaw, LevelEditorLayer* lel) {
        auto pos = obj->getPosition();
        auto json = matjson::makeObject({
            {"uid", obj->m_uniqueID},
            {"id", obj->m_objectID},
            {"x", pos.x},
            {"y", pos.y - GROUND_OFFSET},
            {"rotation", obj->getRotation()},
            {"scale_x", obj->getScaleX()},
            {"scale_y", obj->getScaleY()},
        });
        if (withRaw) json["raw"] = std::string(obj->getSaveString(lel));
        return json;
    }

    std::vector<GameObject*> findByUids(LevelEditorLayer* lel, matjson::Value const& uids) {
        std::unordered_set<int> wanted;
        for (auto const& v : uids) {
            if (auto id = v.asInt()) wanted.insert(static_cast<int>(*id));
        }
        std::vector<GameObject*> found;
        for (auto obj : CCArrayExt<GameObject*>(lel->m_objects)) {
            if (wanted.contains(obj->m_uniqueID)) found.push_back(obj);
        }
        return found;
    }

    // Turn {"id":1,"x":15,"y":15,...} into GD's object save string "1,1,2,15,3,15".
    Result<std::string> objectString(matjson::Value const& o) {
        if (!o.isObject() || !o.contains("id")) return Err("Each object needs at least an \"id\"");
        std::string s = fmt::format("1,{},2,{},3,{}", num(o, "id", 1), num(o, "x", 0), num(o, "y", 0));
        if (o.contains("rotation")) s += fmt::format(",6,{}", num(o, "rotation", 0));
        if (o.contains("scale")) s += fmt::format(",32,{}", num(o, "scale", 1));
        if (o.contains("scale_x")) s += fmt::format(",128,{}", num(o, "scale_x", 1));
        if (o.contains("scale_y")) s += fmt::format(",129,{}", num(o, "scale_y", 1));
        if (flag(o, "flip_x")) s += ",4,1";
        if (flag(o, "flip_y")) s += ",5,1";
        if (o.contains("groups") && o["groups"].isArray()) {
            std::vector<std::string> groups;
            for (auto const& g : o["groups"]) groups.push_back(fmt::format("{}", g.asInt().unwrapOr(0)));
            s += ",57," + fmt::format("{}", fmt::join(groups, "."));
        }
        // Any other raw GD property, e.g. {"props": {"21": 3}} sets color channel 1.
        if (o.contains("props") && o["props"].isObject()) {
            for (auto const& p : o["props"]) {
                auto value = p.isString() ? p.asString().unwrap() : p.dump(matjson::NO_INDENTATION);
                s += fmt::format(",{},{}", *p.getKey(), value);
            }
        }
        return Ok(s);
    }

    void refreshEditorUI(LevelEditorLayer* lel) {
        lel->m_editorUI->updateButtons();
        lel->m_editorUI->updateObjectInfoLabel();
    }

    // Upper bound for objects created by one request, so a typo can't freeze the game.
    constexpr size_t MAX_BATCH = 10000;

    // Create objects from a GD object string as a single undo step, and report their uids.
    ApiResult createBatch(LevelEditorLayer* lel, std::string const& str) {
        auto created = lel->createObjectsFromString(str, true, true);
        if (!created || created->count() == 0) return ApiResult::error(400, "No objects were created");
        lel->addToUndoList(UndoObject::createWithArray(created, UndoCommand::Paste), false);
        refreshEditorUI(lel);

        auto uids = matjson::Value::array();
        for (auto obj : CCArrayExt<GameObject*>(created)) uids.push(obj->m_uniqueID);
        return ApiResult::ok(matjson::makeObject({{"created", created->count()}, {"uids", uids}}));
    }

    ApiResult checkEditable(LevelEditorLayer* lel) {
        if (!lel) return notInEditor();
        if (lel->m_playbackMode == PlaybackMode::Playing) return ApiResult::error(409, "Stop the playtest first");
        return ApiResult::ok(nullptr);
    }

    // A GD save string is "key,value,key,value,..."; edit it as ordered pairs.
    using SaveFields = std::vector<std::pair<std::string, std::string>>;

    SaveFields parseSaveString(std::string const& str) {
        SaveFields fields;
        auto parts = string::split(str, ",");
        for (size_t i = 0; i + 1 < parts.size(); i += 2) fields.emplace_back(parts[i], parts[i + 1]);
        return fields;
    }

    void setField(SaveFields& fields, std::string const& key, std::string const& value) {
        for (auto& [k, v] : fields) {
            if (k == key) { v = value; return; }
        }
        fields.emplace_back(key, value);
    }

    double fieldNum(SaveFields const& fields, std::string const& key) {
        for (auto const& [k, v] : fields) {
            if (k == key) return numFromString<double>(v).unwrapOr(0);
        }
        return 0;
    }

    std::string joinSaveString(SaveFields const& fields) {
        std::string s;
        for (auto const& [k, v] : fields) {
            if (!s.empty()) s += ",";
            s += k + "," + v;
        }
        return s;
    }

    std::string levelSaveString(GameObject* obj, LevelEditorLayer* lel) {
        return std::string(obj->getSaveString(lel));
    }

    // --- color channels (the palette) ---
    // The palette lives in the level header as "kS38,<entry>|<entry>|..." with one entry per channel.
    // An entry is "key_value_key_value": 1/2/3 = R/G/B, 4 = player color (-1 none, 1 = P1, 2 = P2),
    // 5 = blending, 6 = channel id, 7 = opacity, 9 = copied channel, 10 = copy HSV, 17 = copy opacity.
    // Same rules as mcp/colors.js (offline mode). Keep both in sync.
    constexpr int MAX_COLOR_CHANNEL = 1012;

    SaveFields parseColorEntry(std::string const& entry) {
        SaveFields fields;
        auto parts = string::split(entry, "_");
        for (size_t i = 0; i + 1 < parts.size(); i += 2) fields.emplace_back(parts[i], parts[i + 1]);
        return fields;
    }

    std::string joinColorEntry(SaveFields const& fields) {
        std::string s;
        for (auto const& [k, v] : fields) {
            if (!s.empty()) s += "_";
            s += k + "_" + v;
        }
        return s;
    }

    std::optional<std::string> fieldStr(SaveFields const& fields, std::string const& key) {
        for (auto const& [k, v] : fields) {
            if (k == key) return v;
        }
        return std::nullopt;
    }

    double fieldOr(SaveFields const& fields, std::string const& key, double fallback) {
        auto v = fieldStr(fields, key);
        return v ? numFromString<double>(*v).unwrapOr(fallback) : fallback;
    }

    // What GD writes for a channel nobody has touched: white, fully opaque, no blending.
    std::string defaultColorEntry(int id) {
        return fmt::format("1_255_2_255_3_255_11_255_12_255_13_255_4_-1_6_{}_7_1_15_1_18_0_8_1", id);
    }

    char const* channelName(int id) {
        switch (id) {
            case 1000: return "BG";
            case 1001: return "G1";
            case 1002: return "Line";
            case 1003: return "3DL";
            case 1004: return "Obj";
            case 1005: return "P1";
            case 1006: return "P2";
            case 1007: return "LBG";
            case 1009: return "G2";
            case 1010: return "Black";
            case 1011: return "White";
            case 1012: return "Lighter";
            default: return nullptr;
        }
    }

    struct PaletteEntry {
        int id;
        std::string raw;
    };

    // Channels in the level header, in file order. Reading the header (not the effect manager) means
    // we always see exactly what will be saved.
    std::vector<PaletteEntry> readPalette(std::string const& levelString) {
        auto header = levelString.substr(0, levelString.find(';'));
        auto parts = string::split(header, ",");
        std::vector<PaletteEntry> entries;
        for (size_t i = 0; i + 1 < parts.size(); i += 2) {
            if (parts[i] != "kS38") continue;
            for (auto const& raw : string::split(parts[i + 1], "|")) {
                if (raw.empty()) continue;
                int id = static_cast<int>(fieldOr(parseColorEntry(raw), "6", 0));
                if (id > 0) entries.push_back({id, raw});
            }
        }
        return entries;
    }

    matjson::Value colorToJson(int id, SaveFields const& f) {
        auto channel = [&](char const* key) { return std::clamp(static_cast<int>(std::lround(fieldOr(f, key, 255))), 0, 255); };
        int r = channel("1"), g = channel("2"), b = channel("3");
        auto json = matjson::makeObject({
            {"id", id},
            {"r", r}, {"g", g}, {"b", b},
            {"hex", fmt::format("#{:02x}{:02x}{:02x}", r, g, b)},
            {"opacity", fieldOr(f, "7", 1.0)},
            {"blending", fieldOr(f, "5", 0) != 0},
            {"player_color", static_cast<int>(fieldOr(f, "4", -1))},
        });
        if (auto name = channelName(id)) json["name"] = std::string(name);
        if (fieldOr(f, "9", 0) > 0) {
            json["copy_id"] = static_cast<int>(fieldOr(f, "9", 0));
            json["copy_hsv"] = fieldStr(f, "10").value_or("0a1a1a0a0");
            json["copy_opacity"] = fieldOr(f, "17", 0) != 0;
        }
        json["raw"] = joinColorEntry(f);
        return json;
    }

    // Reads an integer field limited to [lo, hi]; on failure fills `err`.
    bool readInt(matjson::Value const& c, std::string_view key, int lo, int hi, int& out, std::string& err) {
        double v = num(c, key, 0);
        if (v < lo || v > hi) {
            err = fmt::format("{} must be a whole number from {} to {}", key, lo, hi);
            return false;
        }
        out = static_cast<int>(std::lround(v));
        return true;
    }

    // Merge one requested change into a channel's current entry. Only the fields sent change.
    Result<std::string> mergeColor(int id, SaveFields fields, matjson::Value const& c) {
        std::string err;
        int v = 0;

        // A full entry, e.g. a "raw" returned earlier: this is how a previous state is restored.
        if (c.contains("raw") && c["raw"].isString()) fields = parseColorEntry(c["raw"].asString().unwrap());

        if (c.contains("hex")) {
            auto hex = c["hex"].asString().unwrapOr("");
            if (!hex.empty() && hex[0] == '#') hex.erase(0, 1);
            unsigned int rgb = 0;
            auto end = hex.data() + hex.size();
            auto [ptr, ec] = std::from_chars(hex.data(), end, rgb, 16);
            if (hex.size() != 6 || ec != std::errc() || ptr != end) {
                return Err(fmt::format("Bad hex color \"{}\". Use \"#rrggbb\".", hex));
            }
            setField(fields, "1", std::to_string((rgb >> 16) & 255));
            setField(fields, "2", std::to_string((rgb >> 8) & 255));
            setField(fields, "3", std::to_string(rgb & 255));
        } else {
            for (auto [name, key] : {std::pair{"r", "1"}, std::pair{"g", "2"}, std::pair{"b", "3"}}) {
                if (!c.contains(name)) continue;
                if (!readInt(c, name, 0, 255, v, err)) return Err(err);
                setField(fields, key, std::to_string(v));
            }
        }
        if (c.contains("opacity")) {
            double o = num(c, "opacity", 1);
            if (o < 0 || o > 1) return Err("opacity must be between 0 and 1");
            setField(fields, "7", fmt::format("{}", o));
        }
        // Switched-off options are written as an explicit 0, so a loaded entry can't keep an old value.
        if (c.contains("blending")) setField(fields, "5", flag(c, "blending") ? "1" : "0");
        if (c.contains("player_color")) {
            double pc = num(c, "player_color", -1);
            int p = pc == 0 ? -1 : static_cast<int>(std::lround(pc));
            if (p < -1 || p > 2) return Err("player_color must be -1 (none), 1 (Player 1) or 2 (Player 2)");
            setField(fields, "4", std::to_string(p));
        }
        if (c.contains("copy_id")) {
            if (!readInt(c, "copy_id", 0, MAX_COLOR_CHANNEL, v, err)) return Err(err);
            if (v == id) return Err("A channel can't copy itself");
            setField(fields, "9", std::to_string(v));
            if (v > 0 && !fieldStr(fields, "10")) setField(fields, "10", "0a1a1a0a0");
            if (v == 0) setField(fields, "17", "0");
        }
        if (c.contains("copy_hsv")) {
            auto hsv = c["copy_hsv"].asString().unwrapOr("");
            if (!hsv.empty()) setField(fields, "10", hsv);
        }
        if (c.contains("copy_opacity")) setField(fields, "17", flag(c, "copy_opacity") ? "1" : "0");
        if (c.contains("props") && c["props"].isObject()) {
            for (auto const& p : c["props"]) {
                setField(fields, *p.getKey(), p.isString() ? p.asString().unwrap() : p.dump(matjson::NO_INDENTATION));
            }
        }

        setField(fields, "6", std::to_string(id));
        return Ok(joinColorEntry(fields));
    }

    // Load one channel entry into a color manager, creating the channel if it doesn't exist yet.
    void applyColorEntry(GJEffectManager* fx, int id, std::string const& entry) {
        auto action = fx->getColorAction(id);
        if (!action) {
            action = ColorAction::create();
            fx->setColorAction(action, id);
        }
        action->setupFromString(entry);
        fx->colorActionChanged(action);
    }

    // Objects a request targets: {"uids": [...]} or {"region": {x_min, x_max, y_min, y_max}}.
    Result<std::vector<GameObject*>> findTargets(LevelEditorLayer* lel, matjson::Value const& input) {
        if (input.contains("uids") && input["uids"].isArray()) return Ok(findByUids(lel, input["uids"]));
        if (input.contains("region") && input["region"].isObject()) {
            auto const& r = input["region"];
            double xMin = num(r, "x_min", -1e9), xMax = num(r, "x_max", 1e9);
            double yMin = num(r, "y_min", -1e9), yMax = num(r, "y_max", 1e9);
            std::vector<GameObject*> found;
            for (auto obj : CCArrayExt<GameObject*>(lel->m_objects)) {
                auto p = obj->getPosition();
                auto y = p.y - GROUND_OFFSET;
                if (p.x >= xMin && p.x <= xMax && y >= yMin && y <= yMax) found.push_back(obj);
            }
            return Ok(found);
        }
        return Err("Send {\"uids\": [...]} or {\"region\": {\"x_min\", \"x_max\", \"y_min\", \"y_max\"}}");
    }

    // A template object ({"id", "rotation", "groups", "props", ...}) placed at x, y.
    Result<std::string> placedString(matjson::Value const& tmpl, double x, double y) {
        auto o = tmpl;
        o["x"] = x;
        o["y"] = y;
        return objectString(o);
    }

    // --- endpoints ---

    ApiResult status(matjson::Value const&) {
        auto lel = editor();
        auto version = Mod::get()->getVersion().toVString();
        if (!lel) return ApiResult::ok(matjson::makeObject({{"in_editor", false}, {"mod_version", version}}));
        return ApiResult::ok(matjson::makeObject({
            {"in_editor", true},
            {"mod_version", version},
            {"level_name", std::string(lel->m_level->m_levelName)},
            {"object_count", lel->m_objects->count()},
            {"playtesting", lel->m_playbackMode != PlaybackMode::Not},
        }));
    }

    ApiResult getObjects(matjson::Value const& input) {
        auto lel = editor();
        if (!lel) return notInEditor();
        double xMin = num(input, "x_min", -1e9), xMax = num(input, "x_max", 1e9);
        size_t offset = num(input, "offset", 0), limit = num(input, "limit", 1000);
        bool raw = flag(input, "raw");
        // "compact": one "uid,id,x,y[,rotation,scale_x,scale_y]" entry per object, ';'-separated.
        // Several times fewer tokens than JSON, which matters for AIs reading big levels.
        bool compact = input.contains("format") && input["format"].asString().unwrapOr("") == "compact";

        auto list = matjson::Value::array();
        std::string compactList;
        size_t matched = 0, listed = 0;
        for (auto obj : CCArrayExt<GameObject*>(lel->m_objects)) {
            auto x = obj->getPositionX();
            if (x < xMin || x > xMax) continue;
            if (matched++ < offset || listed >= limit) continue;
            listed++;
            if (!compact) {
                list.push(objectToJson(obj, raw, lel));
                continue;
            }
            auto y = obj->getPositionY() - GROUND_OFFSET;
            compactList += fmt::format("{},{},{},{}", obj->m_uniqueID, obj->m_objectID, x, y);
            auto rot = obj->getRotation(), sx = obj->getScaleX(), sy = obj->getScaleY();
            if (rot != 0 || sx != 1 || sy != 1) compactList += fmt::format(",{},{},{}", rot, sx, sy);
            compactList += ";";
        }
        if (compact) {
            return ApiResult::ok(matjson::makeObject({
                {"total", matched},
                {"format", "uid,id,x,y[,rotation,scale_x,scale_y];..."},
                {"objects", compactList},
            }));
        }
        return ApiResult::ok(matjson::makeObject({{"total", matched}, {"objects", list}}));
    }

    char mapChar(GameObject* obj) {
        if (obj->m_isTrigger || obj->m_isDecoration || obj->m_isNoTouch) return 0;
        switch (obj->m_objectType) {
            case GameObjectType::Solid: return '#';
            case GameObjectType::Slope: return '/';
            case GameObjectType::Breakable: return '%';
            case GameObjectType::Hazard:
            case GameObjectType::AnimatedHazard: return '^';
            case GameObjectType::YellowJumpPad:
            case GameObjectType::PinkJumpPad:
            case GameObjectType::GravityPad:
            case GameObjectType::RedJumpPad:
            case GameObjectType::SpiderPad: return '_';
            case GameObjectType::YellowJumpRing:
            case GameObjectType::PinkJumpRing:
            case GameObjectType::GravityRing:
            case GameObjectType::GreenRing:
            case GameObjectType::DropRing:
            case GameObjectType::RedJumpRing:
            case GameObjectType::CustomRing:
            case GameObjectType::DashRing:
            case GameObjectType::GravityDashRing:
            case GameObjectType::SpiderOrb:
            case GameObjectType::TeleportOrb: return 'o';
            case GameObjectType::Modifier: return '>';
            case GameObjectType::SecretCoin:
            case GameObjectType::UserCoin:
            case GameObjectType::Collectible: return '$';
            case GameObjectType::Decoration: return 0;
            default: return 'P'; // every remaining type is a portal
        }
    }

    // When several objects share a cell, show the one that matters most for gameplay.
    int mapPriority(char c) {
        switch (c) {
            case '^': return 6;
            case 'P': return 5;
            case 'o': return 4;
            case '_': return 3;
            case '>': return 2;
            case '$': return 1;
            default: return 0;
        }
    }

    // ASCII picture of a level section, one character per 30x30 block.
    ApiResult getMap(matjson::Value const& input) {
        auto lel = editor();
        if (!lel) return notInEditor();
        constexpr double CELL = 30;
        double xMin = num(input, "x_min", 0), xMax = num(input, "x_max", xMin + 60 * CELL);
        double yMin = num(input, "y_min", 0), yMax = num(input, "y_max", yMin + 12 * CELL);
        int cols = static_cast<int>(std::ceil((xMax - xMin) / CELL));
        int rows = static_cast<int>(std::ceil((yMax - yMin) / CELL));
        if (cols <= 0 || rows <= 0) return ApiResult::error(400, "Empty area");
        if (cols > 300 || rows > 80) return ApiResult::error(400, "Area too big (max 300 x 80 blocks)");

        std::vector<std::string> grid(rows, std::string(cols, '.'));
        for (auto obj : CCArrayExt<GameObject*>(lel->m_objects)) {
            auto c = mapChar(obj);
            if (!c) continue;
            auto p = obj->getPosition();
            int col = static_cast<int>(std::floor((p.x - xMin) / CELL));
            int row = static_cast<int>(std::floor((p.y - GROUND_OFFSET - yMin) / CELL));
            if (col < 0 || col >= cols || row < 0 || row >= rows) continue;
            auto& cell = grid[row][col];
            if (cell == '.' || mapPriority(c) > mapPriority(cell)) cell = c;
        }

        // Top row first, each prefixed with the y of its cell center.
        std::string map;
        for (int r = rows - 1; r >= 0; r--) {
            map += fmt::format("{:>5}|{}\n", yMin + r * CELL + CELL / 2, grid[r]);
        }
        if (yMin <= 0) map += fmt::format("{:>5}|{}\n", "", std::string(cols, '='));
        return ApiResult::ok(matjson::makeObject({
            {"x_min", xMin},
            {"cell", CELL},
            {"legend", "# block, / slope, % breakable, ^ hazard, _ pad, o orb, P portal, > speed, $ coin, = ground, . empty. "
                       "Column i covers x from x_min + 30*i to x_min + 30*(i+1); row labels are cell-center y."},
            {"map", map},
        }));
    }

    ApiResult getSelection(matjson::Value const& input) {
        auto lel = editor();
        if (!lel) return notInEditor();
        auto list = matjson::Value::array();
        for (auto obj : CCArrayExt<GameObject*>(lel->m_editorUI->getSelectedObjects())) {
            list.push(objectToJson(obj, flag(input, "raw"), lel));
        }
        return ApiResult::ok(matjson::makeObject({{"objects", list}}));
    }

    ApiResult getLevelString(matjson::Value const&) {
        auto lel = editor();
        if (!lel) return notInEditor();
        return ApiResult::ok(matjson::makeObject({{"level_string", std::string(lel->getLevelString())}}));
    }

    // --- camera ---
    // The editor view is the object layer: its scale is the zoom and its position moves the level.
    // We describe the view by the level point at the screen center (level coordinates, like the rest of the API).
    struct CameraView {
        float x, y, zoom;
    };

    CameraView readCamera(LevelEditorLayer* lel) {
        auto layer = lel->m_objectLayer;
        auto size = CCDirector::get()->getWinSize();
        float z = layer->getScale() > 0 ? layer->getScale() : 1.f;
        auto p = layer->getPosition();
        return {(size.width / 2 - p.x) / z, (size.height / 2 - p.y) / z - GROUND_OFFSET, z};
    }

    // Zoom first, then scroll so (x, y) is at the screen center. Missing values keep the current view.
    // The editor's own scroll function clamps to its limits, so read the result back with readCamera.
    void moveCamera(LevelEditorLayer* lel, std::optional<double> x, std::optional<double> y, std::optional<double> zoom) {
        auto ui = lel->m_editorUI;
        if (zoom) ui->updateZoom(static_cast<float>(*zoom));
        auto cur = readCamera(lel);
        float tx = x ? static_cast<float>(*x) : cur.x;
        float ty = y ? static_cast<float>(*y) : cur.y;
        auto layer = lel->m_objectLayer;
        auto size = CCDirector::get()->getWinSize();
        float z = cur.zoom;
        CCPoint want{size.width / 2 - tx * z, size.height / 2 - (ty + GROUND_OFFSET) * z};
        auto have = layer->getPosition();
        ui->moveGamelayer(CCPoint{want.x - have.x, want.y - have.y});
    }

    matjson::Value cameraToJson(LevelEditorLayer* lel) {
        auto c = readCamera(lel);
        auto size = CCDirector::get()->getWinSize();
        float halfW = size.width / 2 / c.zoom, halfH = size.height / 2 / c.zoom;
        return matjson::makeObject({
            {"x", c.x}, {"y", c.y}, {"zoom", c.zoom},
            {"visible", matjson::makeObject({
                {"x_min", c.x - halfW}, {"x_max", c.x + halfW},
                {"y_min", c.y - halfH}, {"y_max", c.y + halfH},
            })},
        });
    }

    std::optional<double> optNum(matjson::Value const& input, std::string_view key) {
        if (!input.contains(key)) return std::nullopt;
        return num(input, key, 0);
    }

    // Validates x/y/zoom from a request, then moves the view. Returns an error message or "".
    std::string applyCameraInput(LevelEditorLayer* lel, matjson::Value const& input) {
        auto x = optNum(input, "x"), y = optNum(input, "y"), zoom = optNum(input, "zoom");
        if (zoom && (*zoom < 0.1 || *zoom > 4)) return "zoom must be between 0.1 and 4 (1 = normal)";
        if (x || y || zoom) moveCamera(lel, x, y, zoom);
        return "";
    }

    ApiResult camera(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;
        if (auto err = applyCameraInput(lel, input); !err.empty()) return ApiResult::error(400, err);
        return ApiResult::ok(cameraToJson(lel));
    }

    // Renders what the editor shows right now (the running scene) into a PNG/JPG and returns it as base64.
    ApiResult screenshot(matjson::Value const& input) {
        auto lel = editor();
        if (!lel) return notInEditor();
        auto scene = CCDirector::get()->getRunningScene();
        if (!scene) return ApiResult::error(500, "No scene to capture");

        // Optional x / y / zoom: look somewhere else, then put the user's view back (restore=false keeps it).
        auto original = readCamera(lel);
        bool restore = !input.contains("restore") || flag(input, "restore");
        if (auto err = applyCameraInput(lel, input); !err.empty()) return ApiResult::error(400, err);
        auto view = cameraToJson(lel);

        // Small and JPG by default: a full-resolution PNG is millions of base64 characters, which AI clients
        // tend to cut off (and then reject as invalid).
        bool jpg = !input.contains("format") || input["format"].asString().unwrapOr("jpg") != "png";
        auto size = CCDirector::get()->getWinSize();
        int outW = 960;
        if (input.contains("width")) {
            outW = static_cast<int>(std::lround(num(input, "width", 960)));
            if (outW < 320 || outW > 2560) return ApiResult::error(400, "width must be from 320 to 2560 pixels");
        }
        int outH = std::max(1, static_cast<int>(std::lround(outW * size.height / size.width)));
        float scf = CCDirector::get()->getContentScaleFactor();
        if (scf <= 0) scf = 1.f;
        // The texture size is in points; the engine multiplies it by the content scale factor.
        auto rt = CCRenderTexture::create(
            std::max(1, static_cast<int>(std::lround(outW / scf))),
            std::max(1, static_cast<int>(std::lround(outH / scf)))
        );
        if (!rt) return ApiResult::error(500, "Could not create a render texture");
        rt->begin();
        scene->visit();
        rt->end();
        if (restore && (input.contains("x") || input.contains("y") || input.contains("zoom"))) {
            moveCamera(lel, original.x, original.y, original.zoom);
        }

        auto img = rt->newCCImage(true);
        if (!img) return ApiResult::error(500, "Could not read the rendered image");
        int imgW = img->getWidth(), imgH = img->getHeight();
        auto path = Mod::get()->getSaveDir() / (jpg ? "screenshot.jpg" : "screenshot.png");
        bool saved = img->saveToFile(path.string().c_str(), true);
        img->release();
        if (!saved) return ApiResult::error(500, "Could not save the screenshot");

        auto bytes = file::readBinary(path);
        if (!bytes || bytes.unwrap().empty()) return ApiResult::error(500, "The screenshot file is empty");
        auto data = bytes.unwrap();
        return ApiResult::ok(matjson::makeObject({
            {"mime", jpg ? "image/jpeg" : "image/png"},
            {"width", imgW},
            {"height", imgH},
            {"bytes", data.size()},
            {"view", view},
            {"image_base64", utils::base64::encode(data)},
        }));
    }

    // --- levels ---
    GJGameLevel* findLocalLevel(matjson::Value const& input, std::string& err) {
        auto manager = LocalLevelManager::get();
        if (!manager || !manager->m_localLevels) {
            err = "The level list isn't available";
            return nullptr;
        }
        std::vector<GJGameLevel*> levels;
        for (auto level : CCArrayExt<GJGameLevel*>(manager->m_localLevels)) levels.push_back(level);

        if (input.contains("index")) {
            auto i = static_cast<int>(num(input, "index", -1));
            if (i < 0 || i >= static_cast<int>(levels.size())) {
                err = "index must be from 0 to " + std::to_string(static_cast<int>(levels.size()) - 1) + " (see gd_list_levels)";
                return nullptr;
            }
            return levels[i];
        }
        auto name = input.contains("name") ? input["name"].asString().unwrapOr("") : std::string();
        if (name.empty()) {
            err = "Send {\"name\": \"My Level\"} (or {\"index\": 0}). See gd_list_levels.";
            return nullptr;
        }
        auto lower = [](std::string v) {
            std::transform(v.begin(), v.end(), v.begin(), [](unsigned char ch) { return std::tolower(ch); });
            return v;
        };
        std::vector<GJGameLevel*> exact, loose;
        for (auto level : levels) {
            std::string n = level->m_levelName;
            if (n == name) exact.push_back(level);
            else if (lower(n) == lower(name)) loose.push_back(level);
        }
        auto& matches = exact.empty() ? loose : exact;
        if (matches.empty()) {
            err = "No local level named \"" + name + "\". See gd_list_levels.";
            return nullptr;
        }
        if (matches.size() > 1) {
            err = "Several levels are named \"" + name + "\"; use \"index\" from gd_list_levels.";
            return nullptr;
        }
        return matches[0];
    }

    ApiResult listLevels(matjson::Value const&) {
        auto manager = LocalLevelManager::get();
        if (!manager || !manager->m_localLevels) return ApiResult::error(500, "The level list isn't available");
        auto lel = editor();
        auto levels = matjson::Value::array();
        int i = 0;
        for (auto level : CCArrayExt<GJGameLevel*>(manager->m_localLevels)) {
            levels.push(matjson::makeObject({
                {"index", i++},
                {"name", std::string(level->m_levelName)},
                {"open_in_editor", lel && lel->m_level == level},
            }));
        }
        return ApiResult::ok(matjson::makeObject({{"levels", levels}}));
    }

    // Saves the level that is open, then opens another one in the editor.
    ApiResult openLevel(matjson::Value const& input) {
        std::string err;
        auto level = findLocalLevel(input, err);
        if (!level) return ApiResult::error(400, err);

        auto lel = editor();
        if (lel) {
            if (auto check = checkEditable(lel); check.status != 200) return check;
            if (lel->m_level == level) {
                return ApiResult::ok(matjson::makeObject({{"opened", std::string(level->m_levelName)}, {"already_open", true}}));
            }
            // Same thing the editor's "Save" button does, so nothing is lost by switching.
            EditorPauseLayer::create(lel)->saveLevel();
        }
        std::string name = level->m_levelName;
        CCDirector::get()->replaceScene(CCTransitionFade::create(0.5f, LevelEditorLayer::scene(level, false)));
        return ApiResult::ok(matjson::makeObject({
            {"opened", name},
            {"note", "The editor is loading. Call gd_status until in_editor is true and level_name matches before editing."},
        }));
    }

    ApiResult getColors(matjson::Value const&) {
        auto lel = editor();
        if (!lel) return notInEditor();
        auto channels = matjson::Value::array();
        for (auto const& e : readPalette(std::string(lel->getLevelString()))) {
            channels.push(colorToJson(e.id, parseColorEntry(e.raw)));
        }
        return ApiResult::ok(matjson::makeObject({
            {"channels", channels},
            {"note", "Only channels that exist in the level are listed; any other id is white, opaque. "
                     "Channels: 1-999 numbered, 1000 BG, 1001 G1, 1002 Line, 1003 3DL, 1004 Obj, 1005 P1, "
                     "1006 P2, 1007 LBG, 1009 G2, 1010 Black, 1011 White, 1012 Lighter."},
        }));
    }

    ApiResult setColors(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;
        constexpr auto usage = "Send {\"channels\": [{\"id\": 1000, \"hex\": \"#102040\"}, ...]}";
        if (!input.contains("channels") || !input["channels"].isArray()) return ApiResult::error(400, usage);

        // Work out every new entry first, so one bad channel changes nothing.
        auto entries = readPalette(std::string(lel->getLevelString()));
        auto previous = matjson::Value::array();
        std::map<int, std::string> wanted;
        std::unordered_set<int> seen;
        for (auto const& c : input["channels"]) {
            if (!c.isObject() || !c.contains("id")) return ApiResult::error(400, "Each channel needs an \"id\"");
            double idNum = num(c, "id", 0);
            if (idNum < 1 || idNum > MAX_COLOR_CHANNEL) {
                return ApiResult::error(400, fmt::format("id must be a whole number from 1 to {}", MAX_COLOR_CHANNEL));
            }
            int id = static_cast<int>(std::lround(idNum));

            PaletteEntry* existing = nullptr;
            for (auto& e : entries) {
                if (e.id == id) existing = &e;
            }
            auto merged = mergeColor(id, parseColorEntry(existing ? existing->raw : defaultColorEntry(id)), c);
            if (!merged) return ApiResult::error(400, merged.unwrapErr());
            auto raw = std::move(merged).unwrap();

            if (seen.insert(id).second) {
                previous.push(matjson::makeObject({
                    {"id", id},
                    {"raw", existing ? matjson::Value(existing->raw) : matjson::Value(nullptr)},
                }));
            }
            if (existing) existing->raw = raw;
            else entries.push_back({id, raw});
            wanted[id] = raw;
        }
        if (wanted.empty()) return ApiResult::error(400, usage);

        // The editor keeps the palette in a color manager; the level settings may hold their own.
        std::vector<GJEffectManager*> managers;
        if (lel->m_effectManager) managers.push_back(lel->m_effectManager);
        if (lel->m_levelSettings && lel->m_levelSettings->m_effectManager &&
            lel->m_levelSettings->m_effectManager != lel->m_effectManager) {
            managers.push_back(lel->m_levelSettings->m_effectManager);
        }
        if (managers.empty()) return ApiResult::error(500, "The editor has no color manager");

        for (auto const& [id, raw] : wanted) {
            for (auto fx : managers) applyColorEntry(fx, id, raw);
        }
        for (auto fx : managers) fx->calculateBaseActiveColors();
        lel->updateLevelColors();

        // Read the header back, so the answer shows what will really be saved.
        auto after = readPalette(std::string(lel->getLevelString()));
        auto channels = matjson::Value::array();
        bool mismatch = false;
        for (auto const& [id, raw] : wanted) {
            PaletteEntry const* got = nullptr;
            for (auto const& e : after) {
                if (e.id == id) got = &e;
            }
            if (!got) { mismatch = true; continue; }
            auto want = parseColorEntry(raw), have = parseColorEntry(got->raw);
            for (auto key : {"1", "2", "3"}) {
                if (fieldOr(want, key, 255) != fieldOr(have, key, 255)) mismatch = true;
            }
            channels.push(colorToJson(id, have));
        }
        auto result = matjson::makeObject({
            {"updated", wanted.size()},
            {"channels", channels},
            {"previous", previous},
        });
        if (mismatch) {
            result["warning"] = "The game did not keep every color as requested; check \"channels\" for the actual values.";
        }
        return ApiResult::ok(result);
    }

    ApiResult addObjects(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;

        // Either structured objects, or a raw GD object string ("1,1,2,15,3,15;1,8,2,45,3,15").
        std::string str;
        if (input.contains("objects") && input["objects"].isArray()) {
            for (auto const& o : input["objects"]) {
                auto s = objectString(o);
                if (!s) return ApiResult::error(400, s.unwrapErr());
                str += *s + ";";
            }
        } else if (input.contains("raw") && input["raw"].isString()) {
            str = input["raw"].asString().unwrap();
        } else {
            return ApiResult::error(400, "Send {\"objects\": [...]} or {\"raw\": \"<GD object string>\"}");
        }
        return createBatch(lel, str);
    }

    // Fill a rectangle with copies of one object, on a grid (default: one per block).
    ApiResult fillObjects(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;
        if (!input.contains("id")) return ApiResult::error(400, "Send {\"id\", \"x1\", \"y1\", \"x2\", \"y2\", \"step\"?}");

        double x1 = num(input, "x1", 15), y1 = num(input, "y1", 15);
        double x2 = num(input, "x2", x1), y2 = num(input, "y2", y1);
        double stepX = num(input, "step_x", num(input, "step", 30));
        double stepY = num(input, "step_y", num(input, "step", 30));
        if (stepX <= 0 || stepY <= 0) return ApiResult::error(400, "step must be > 0");
        if (x2 < x1) std::swap(x1, x2);
        if (y2 < y1) std::swap(y1, y2);

        auto cols = static_cast<size_t>((x2 - x1) / stepX) + 1;
        auto rows = static_cast<size_t>((y2 - y1) / stepY) + 1;
        if (cols * rows > MAX_BATCH) {
            return ApiResult::error(400, fmt::format("That would create {} objects (max {})", cols * rows, MAX_BATCH));
        }

        std::string str;
        for (size_t r = 0; r < rows; r++) {
            for (size_t c = 0; c < cols; c++) {
                auto s = placedString(input, x1 + c * stepX, y1 + r * stepY);
                if (!s) return ApiResult::error(400, s.unwrapErr());
                str += *s + ";";
            }
        }
        return createBatch(lel, str);
    }

    // Place copies of one object along a straight line from (x1, y1) to (x2, y2).
    ApiResult lineObjects(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;
        if (!input.contains("id")) return ApiResult::error(400, "Send {\"id\", \"x1\", \"y1\", \"x2\", \"y2\"?, \"step\"? or \"count\"?}");

        double x1 = num(input, "x1", 15), y1 = num(input, "y1", 15);
        double x2 = num(input, "x2", x1), y2 = num(input, "y2", y1);
        double length = std::hypot(x2 - x1, y2 - y1);

        size_t count;
        if (input.contains("count")) {
            count = static_cast<size_t>(std::max(1.0, num(input, "count", 1)));
        } else {
            double step = num(input, "step", 30);
            if (step <= 0) return ApiResult::error(400, "step must be > 0");
            count = static_cast<size_t>(length / step) + 1;
        }
        if (count > MAX_BATCH) return ApiResult::error(400, fmt::format("That would create {} objects (max {})", count, MAX_BATCH));

        std::string str;
        for (size_t i = 0; i < count; i++) {
            double t = count == 1 ? 0 : static_cast<double>(i) / (count - 1);
            auto s = placedString(input, x1 + (x2 - x1) * t, y1 + (y2 - y1) * t);
            if (!s) return ApiResult::error(400, s.unwrapErr());
            str += *s + ";";
        }
        return createBatch(lel, str);
    }

    // Duplicate objects with an offset, optionally several times (dx, dy applied per copy).
    ApiResult copyObjects(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;
        auto targets = findTargets(lel, input);
        if (!targets) return ApiResult::error(400, targets.unwrapErr());
        auto objects = std::move(targets).unwrap();
        if (objects.empty()) return ApiResult::error(400, "No objects matched");

        double dx = num(input, "dx", 0), dy = num(input, "dy", 0);
        auto times = static_cast<size_t>(std::max(1.0, num(input, "times", 1)));
        if (objects.size() * times > MAX_BATCH) {
            return ApiResult::error(400, fmt::format("That would create {} objects (max {})", objects.size() * times, MAX_BATCH));
        }

        std::vector<SaveFields> sources;
        for (auto obj : objects) sources.push_back(parseSaveString(levelSaveString(obj, lel)));

        std::string str;
        for (size_t t = 1; t <= times; t++) {
            for (auto fields : sources) {
                setField(fields, "2", fmt::format("{}", fieldNum(fields, "2") + dx * t));
                setField(fields, "3", fmt::format("{}", fieldNum(fields, "3") + dy * t));
                str += joinSaveString(fields) + ";";
            }
        }
        return createBatch(lel, str);
    }

    // Move objects in place by (dx, dy). Keeps their uids; one undo step.
    ApiResult moveObjects(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;
        auto targets = findTargets(lel, input);
        if (!targets) return ApiResult::error(400, targets.unwrapErr());
        auto objects = std::move(targets).unwrap();
        if (objects.empty()) return ApiResult::ok(matjson::makeObject({{"moved", 0}}));

        auto arr = CCArray::create();
        for (auto obj : objects) arr->addObject(obj);
        // The undo object snapshots the objects' state, so it must exist before the move.
        lel->addToUndoList(UndoObject::createWithTransformObjects(arr, UndoCommand::Transform), false);

        CCPoint offset(num(input, "dx", 0), num(input, "dy", 0));
        for (auto obj : objects) lel->m_editorUI->moveObject(obj, offset);
        refreshEditorUI(lel);
        return ApiResult::ok(matjson::makeObject({{"moved", objects.size()}}));
    }

    // Change any properties of existing objects. GD can't edit most properties in place,
    // so objects are replaced: they get new uids, and undoing takes two steps.
    ApiResult updateObjects(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;
        if (!input.contains("set") || !input["set"].isObject()) {
            return ApiResult::error(400, "Send {\"uids\": [...], \"set\": {\"x\", \"y\", \"rotation\", \"scale\", \"groups\", \"props\", ...}}");
        }
        auto targets = findTargets(lel, input);
        if (!targets) return ApiResult::error(400, targets.unwrapErr());
        auto objects = std::move(targets).unwrap();
        if (objects.empty()) return ApiResult::error(400, "No objects matched");

        // Turn "set" into save-string fields once, reusing the normal object parser.
        auto set = input["set"];
        if (!set.contains("id")) set["id"] = 0;
        auto setString = objectString(set);
        if (!setString) return ApiResult::error(400, setString.unwrapErr());
        auto overrides = parseSaveString(*setString);

        std::string str;
        for (auto obj : objects) {
            auto fields = parseSaveString(levelSaveString(obj, lel));
            for (auto const& [k, v] : overrides) {
                // Only override what the caller actually set.
                bool given = (k == "1" && input["set"].contains("id")) || (k == "2" && set.contains("x")) ||
                             (k == "3" && set.contains("y")) || (k != "1" && k != "2" && k != "3");
                if (given) setField(fields, k, v);
            }
            str += joinSaveString(fields) + ";";
        }

        auto ui = lel->m_editorUI;
        auto arr = CCArray::create();
        for (auto obj : objects) arr->addObject(obj);
        ui->deselectAll();
        ui->selectObjects(arr, true);
        ui->onDeleteSelected(nullptr);
        return createBatch(lel, str);
    }

    ApiResult deleteObjects(matjson::Value const& input) {
        auto lel = editor();
        if (auto check = checkEditable(lel); check.status != 200) return check;
        auto targets = findTargets(lel, input);
        if (!targets) return ApiResult::error(400, targets.unwrapErr());
        auto objects = std::move(targets).unwrap();
        if (objects.empty()) return ApiResult::ok(matjson::makeObject({{"deleted", 0}}));

        // Go through the editor's own delete so it creates a normal undo step.
        auto ui = lel->m_editorUI;
        auto arr = CCArray::create();
        for (auto obj : objects) arr->addObject(obj);
        ui->deselectAll();
        ui->selectObjects(arr, true);
        ui->onDeleteSelected(nullptr);
        refreshEditorUI(lel);
        return ApiResult::ok(matjson::makeObject({{"deleted", objects.size()}}));
    }

    ApiResult select(matjson::Value const& input) {
        auto lel = editor();
        if (!lel) return notInEditor();
        auto ui = lel->m_editorUI;
        ui->deselectAll();
        if (input.contains("uids") && input["uids"].isArray()) {
            auto arr = CCArray::create();
            for (auto obj : findByUids(lel, input["uids"])) arr->addObject(obj);
            ui->selectObjects(arr, true);
        }
        refreshEditorUI(lel);
        return ApiResult::ok(matjson::makeObject({{"selected", ui->getSelectedObjects()->count()}}));
    }

    ApiResult undo(matjson::Value const&) {
        auto lel = editor();
        if (!lel) return notInEditor();
        lel->m_editorUI->undoLastAction(nullptr);
        return ApiResult::ok(matjson::makeObject({{"ok", true}}));
    }

    ApiResult playtest(matjson::Value const& input) {
        auto lel = editor();
        if (!lel) return notInEditor();
        auto action = input.contains("action") ? input["action"].asString().unwrapOr("") : "";
        if (action == "start") lel->m_editorUI->onPlaytest(nullptr);
        else if (action == "stop") lel->m_editorUI->onStopPlaytest(nullptr);
        else return ApiResult::error(400, "Send {\"action\": \"start\"} or {\"action\": \"stop\"}");
        return ApiResult::ok(matjson::makeObject({{"ok", true}}));
    }
}

std::vector<ApiRoute> const& apiRoutes() {
    static std::vector<ApiRoute> routes = {
        {"GET", "/status", "Whether the editor is open, level name, object count, playtest state", status},
        {"GET", "/objects", "List objects. Query: x_min, x_max, offset, limit (default 1000), raw=1, format=compact", getObjects},
        {"GET", "/map", "ASCII map of an area, one char per block. Query: x_min, x_max, y_min, y_max", getMap},
        {"GET", "/selection", "Currently selected objects. Query: raw=1", getSelection},
        {"GET", "/level-string", "Full level string of the open level", getLevelString},
        {"GET", "/screenshot", "Picture of the editor: {mime, width, height, view, image_base64}. Query: x, y, zoom (look there first; the view is put back unless restore=0), width (320-2560, default 960), format=jpg|png (default jpg)", screenshot},
        {"GET", "/levels", "Your local (created) levels: [{index, name, open_in_editor}]", listLevels},
        {"POST", "/levels/open", "Save the level in the editor, then open another local level: {\"name\": \"My Level\"} or {\"index\": 0}. The editor needs a moment to load: poll /status.", openLevel},
        {"POST", "/camera", "Move the editor view: {\"x\"?, \"y\"?, \"zoom\"? 0.1-4} - the level point at the screen center. Send {} to just read the current view. Returns the real view and the visible area.", camera},
        {"GET", "/colors", "The color palette: every color channel in the level (id, name, r/g/b, hex, opacity, blending, player color, copy settings)", getColors},
        {"POST", "/colors", "Create/change color channels: {\"channels\": [{\"id\": 1000, \"hex\"? \"#rrggbb\" or \"r\",\"g\",\"b\", \"opacity\"?, \"blending\"?, \"player_color\"? (1/2/-1), \"copy_id\"?, \"copy_hsv\"?, \"copy_opacity\"?, \"raw\"?}]}. Only the fields you send change. Returns new values + previous raw entries. Not in the editor's undo history.", setColors},
        {"POST", "/objects", "Add objects: {\"objects\": [{\"id\",\"x\",\"y\",\"rotation\",\"scale\",\"scale_x\",\"scale_y\",\"flip_x\",\"flip_y\",\"groups\",\"props\"}]} or {\"raw\": \"...\"}. One undo step.", addObjects},
        {"POST", "/objects/fill", "Fill a rectangle: {\"id\", \"x1\", \"y1\", \"x2\", \"y2\", \"step\"? (30), + any object field}. One undo step.", fillObjects},
        {"POST", "/objects/line", "Objects along a line: {\"id\", \"x1\", \"y1\", \"x2\", \"y2\"?, \"step\"? (30) or \"count\"?, + any object field}. One undo step.", lineObjects},
        {"POST", "/objects/copy", "Duplicate: {\"uids\" or \"region\", \"dx\", \"dy\", \"times\"? (1)}. Offset applies per copy. One undo step.", copyObjects},
        {"POST", "/objects/move", "Move in place: {\"uids\" or \"region\", \"dx\", \"dy\"}. Keeps uids. One undo step.", moveObjects},
        {"POST", "/objects/update", "Change properties: {\"uids\" or \"region\", \"set\": {any object field}}. Objects get new uids; undo takes 2 steps.", updateObjects},
        {"POST", "/objects/delete", "Delete objects: {\"uids\": [...]} or {\"region\": {...}}. One undo step.", deleteObjects},
        {"POST", "/select", "Select objects in the editor: {\"uids\": [...]} (empty = deselect all)", select},
        {"POST", "/undo", "Undo the last editor action", undo},
        {"POST", "/playtest", "{\"action\": \"start\" | \"stop\"}", playtest},
    };
    return routes;
}

matjson::Value apiInfo() {
    auto endpoints = matjson::Value::array();
    for (auto const& r : apiRoutes()) {
        endpoints.push(matjson::makeObject({
            {"method", r.method}, {"path", r.path}, {"description", r.description},
        }));
    }
    endpoints.push(matjson::makeObject({
        {"method", "POST"},
        {"path", "/test"},
        {"description", "Play the level with planned inputs and wait for the result: {\"inputs\": [{\"x\": press_x, \"release\"?: x}] "
                        "(no release = tap), \"until_x\"? (default: past the last object), \"speed\"? (0.25-4), \"timeout\"? (s)}. "
                        "Returns result passed/died/stopped/timeout, position, progress, objects near death and the player path."},
    }));
    // Most used object IDs, so an AI can build without guessing.
    static auto const commonIds = matjson::makeObject({
        {"blocks", "1 default block"},
        {"hazards", "8 spike, 39 small spike"},
        {"pads", "35 yellow, 140 pink, 67 blue (gravity)"},
        {"orbs", "36 yellow, 141 pink, 84 blue (gravity)"},
        {"gamemode_portals", "12 cube, 13 ship, 47 ball, 111 ufo, 660 wave, 745 robot, 1331 spider, 1933 swing"},
        {"other_portals", "10 gravity normal, 11 gravity flip, 45 mirror on, 46 mirror off, 99 normal size, 101 mini"},
        {"speed", "200 slow, 201 normal, 202 fast, 203 faster, 1334 fastest"},
        {"triggers", "899 color, 901 move, 1006 pulse, 1007 alpha, 1049 toggle, 1268 spawn, 1346 rotate"},
        {"misc", "31 start position"},
        {"color_channels", "1-999 numbered, 1000 BG, 1001 G1, 1002 Line, 1003 3DL, 1004 Obj, 1005 P1, 1006 P2, 1007 LBG, 1009 G2, 1010 Black, 1011 White, 1012 Lighter (see /colors)"},
    });
    // Measured in-game with /test (cube, normal gravity, units: 30 = 1 block).
    // Lengths are takeoff to landing on flat ground; height is above the ground.
    static auto const physics = matjson::makeObject({
        {"cube_jump", "height ~64 at every speed; length: slow 106, normal 136, fast 176, faster 206, fastest 252"},
        {"pads", "yellow pad: height 131, length 189; pink pad: height 55, length 124 (normal speed, triggered ~25 before its center)"},
        {"orbs", "yellow orb: same arc as a normal jump (64 / 130); pink orb: height 33, length 91 (normal speed)"},
        {"ship", "holding from the ground at normal speed: +2 after 15 units, +24 after 60, +90 after 120, +131 after 150; "
                 "after releasing it keeps rising ~70 more over ~120 units before falling"},
        {"timing_tip", "to clear one spike at normal speed, tap ~60 units before its x; the player hitbox is about one block"},
    });
    return matjson::makeObject({
        {"name", "GD AI Bridge"},
        {"version", Mod::get()->getVersion().toVString()},
        {"units", "1 block = 30 units. Grid cell centers sit at 15, 45, 75... y = 15 is the first row above the ground."},
        {"common_object_ids", commonIds},
        {"physics", physics},
        {"endpoints", endpoints},
    });
}
