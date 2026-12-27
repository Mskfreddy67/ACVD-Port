#include "runtime/bindings.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>

#include "common/ini.h"
#include "common/settings_file.h"
#include "runtime/input.h"
#include "runtime/log.h"
#include "runtime/memory.h"

namespace rt::bindings {
namespace {

enum KeySlot : u32 {
  kSlotMoveForward = 0, kSlotMoveBack, kSlotStrafeRight, kSlotStrafeLeft, kSlotTurnRight, kSlotTurnLeft, kSlotLookUp, kSlotLookDown,
  kSlotResetView, kSlotLock, kSlotBoost, kSlotOverBoost, kSlotQuickBoost, kSlotRightWeapon, kSlotLeftWeapon, kSlotShoulder,
  kSlotSwitchRight, kSlotSwitchLeft, kSlotPause, kSlotCount
};

// cellPad digital words.
constexpr u16 SELECT = 0x1, L3 = 0x2, R3 = 0x4, START = 0x8, UP = 0x10, RIGHT = 0x20, DOWN = 0x40, LEFT = 0x80;
constexpr u16 L2 = 0x1, R2 = 0x2, L1 = 0x4, R1 = 0x8, TRIANGLE = 0x10, CIRCLE = 0x20, CROSS = 0x40, SQUARE = 0x80;

enum class Kind { D1, D2, Axis, Macro };
// The key-only controls (macros): the controller's button combinations, the purges ([switch right
// weapon] + [switch left weapon] + the weapon's use button; the game's KEY CONFIGURATION).
enum Macro { kPurgeRight, kPurgeLeft, kPurgeShoulder, kMacroCount };
struct Control {
  const char* name;
  Kind kind;
  u16 bit;
  int axis;       // 0 lx, 1 ly, 2 rx, 3 ry
  bool positive;
  int slot;       // the action it stands for in missions
};
const Control kControls[] = {
    {"lstick_up", Kind::Axis, 0, 1, false, kSlotMoveForward},     {"lstick_down", Kind::Axis, 0, 1, true, kSlotMoveBack},
    {"lstick_left", Kind::Axis, 0, 0, false, kSlotStrafeLeft},    {"lstick_right", Kind::Axis, 0, 0, true, kSlotStrafeRight},
    {"rstick_up", Kind::Axis, 0, 3, false, kSlotLookUp},          {"rstick_down", Kind::Axis, 0, 3, true, kSlotLookDown},
    {"rstick_left", Kind::Axis, 0, 2, false, kSlotTurnLeft},      {"rstick_right", Kind::Axis, 0, 2, true, kSlotTurnRight},
    {"cross", Kind::D2, CROSS, 0, false, kSlotRightWeapon},       {"square", Kind::D2, SQUARE, 0, false, kSlotLeftWeapon},
    {"r1", Kind::D2, R1, 0, false, kSlotSwitchRight},             {"circle", Kind::D2, CIRCLE, 0, false, kSlotShoulder},
    {"triangle", Kind::D2, TRIANGLE, 0, false, kSlotOverBoost},   {"l2", Kind::D2, L2, 0, false, kSlotBoost},
    {"r2", Kind::D2, R2, 0, false, kSlotQuickBoost},              {"l1", Kind::D2, L1, 0, false, kSlotSwitchLeft},
    {"r3", Kind::D1, R3, 0, false, kSlotResetView},               {"l3", Kind::D1, L3, 0, false, kSlotLock},
    {"start", Kind::D1, START, 0, false, kSlotPause},             {"select", Kind::D1, SELECT, 0, false, -1},
    {"up", Kind::D1, UP, 0, false, -1},             {"down", Kind::D1, DOWN, 0, false, -1},
    {"left", Kind::D1, LEFT, 0, false, -1},         {"right", Kind::D1, RIGHT, 0, false, -1},
    {"purge_right_weapon", Kind::Macro, 0, 0, false, kPurgeRight},
    {"purge_left_weapon", Kind::Macro, 0, 0, false, kPurgeLeft},
    {"purge_shoulder_weapon", Kind::Macro, 0, 0, false, kPurgeShoulder},
};
constexpr size_t kControlCount = sizeof(kControls) / sizeof(kControls[0]);

// What an input code of the game's assignment (key_assign.h) presses on the pad.
struct PadElem {
  bool valid = false;
  Kind kind = Kind::D1;
  u16 bit = 0;
  int axis = 0;
  bool positive = false;
};

struct KeyName {
  const char* name;
  u32 code;
};
const KeyName kKeys[] = {
    {"Space", VK_SPACE},        {"Enter", VK_RETURN},       {"Escape", VK_ESCAPE},      {"Tab", VK_TAB},
    {"Backspace", VK_BACK},     {"Shift", VK_SHIFT},        {"Ctrl", VK_CONTROL},       {"Alt", VK_MENU},
    {"Up", VK_UP},              {"Down", VK_DOWN},          {"Left", VK_LEFT},          {"Right", VK_RIGHT},
    {"Home", VK_HOME},          {"End", VK_END},            {"PageUp", VK_PRIOR},       {"PageDown", VK_NEXT},
    {"Insert", VK_INSERT},      {"Delete", VK_DELETE},      {"CapsLock", VK_CAPITAL},   {"Semicolon", VK_OEM_1},
    {"Equals", VK_OEM_PLUS},    {"Comma", VK_OEM_COMMA},    {"Minus", VK_OEM_MINUS},    {"Period", VK_OEM_PERIOD},
    {"Slash", VK_OEM_2},        {"Backquote", VK_OEM_3},    {"LBracket", VK_OEM_4},     {"Backslash", VK_OEM_5},
    {"RBracket", VK_OEM_6},     {"Quote", VK_OEM_7},        {"NumAdd", VK_ADD},         {"NumSubtract", VK_SUBTRACT},
    {"NumMultiply", VK_MULTIPLY}, {"NumDivide", VK_DIVIDE}, {"NumDecimal", VK_DECIMAL}, {"Mouse1", kMouse + 0},
    {"Mouse2", kMouse + 1},     {"Mouse3", kMouse + 2},     {"Mouse4", kMouse + 3},     {"Mouse5", kMouse + 4},
    {"WheelUp", kWheelUp},      {"WheelDown", kWheelDown},
};

std::mutex g_mu;  // bindings change on the window thread (PC SETTINGS) while pads are read
std::vector<u32> g_bind[kControlCount];
std::vector<u32> g_menu[kControlCount];  // [menu]: in the game's menus first
std::atomic<double> g_sensitivity_x{1.0}, g_sensitivity_y{1.0};
std::atomic<bool> g_invert_x{false}, g_invert_y{false};
std::atomic<MouseMode> g_mouse_mode{MouseMode::Stick};
std::atomic<double> g_mouse_deadzone{0.2}, g_mouse_curve{0.65};
std::atomic<bool> g_menu_move{false};  // [mouse] menu_move
std::atomic<bool> g_map_move{true};    // [mouse] map_move
// The mission select map: the game keeps the id of the help line at the bottom of the screen in a
// static word of its data (EBOOT.elf), 0x3b1b ("Select the mission you will go on") while the map
// or a mission's box over it is shown; the menu lists have their own ids (area list 0x3b09, Sortie
// 0x3b03, Workshop items 0x384...). Found by comparing guest memory on the area list and the map
// (local/diag/map_mouse).
constexpr u32 kHelpLineId = 0x1de024c, kHelpMissionMap = 0x3b1b;
bool on_mission_map() {
  if (!rt::vm::committed(kHelpLineId, 4)) return false;
  const u8* q = rt::vm::base() + kHelpLineId;
  return (u32(q[0]) << 24 | u32(q[1]) << 16 | u32(q[2]) << 8 | q[3]) == kHelpMissionMap;
}
std::chrono::steady_clock::time_point g_wheel_up_until, g_wheel_down_until;
// The mouse as the right stick: the deflection the game's last read got (-1..1 per axis), and when.
double g_mouse_rx = 0, g_mouse_ry = 0;
std::chrono::steady_clock::time_point g_mouse_read;
// In the game's menus (scene_started) the wheel steps up and down. The movement drives the cursor on
// the mission select map ([mouse] map_move, on by default) and in the menu lists only with
// [mouse] menu_move = true: every kMenuStep counts of movement are one step, a short push of the left
// stick (the menus and the map both take it); off, it changes nothing, the left button is CROSS and the right one CIRCLE. With the middle
// button held the mouse is the right stick, as in missions (turns the AC in the Workshop). So it is
// with the right button held and moved (a drag): a right click without movement is still CIRCLE,
// sent when the button is let go.
// ACVD_MENU_MOUSE=0: the mouse as in missions, as before.
std::atomic<bool> g_menu_scene{true};
constexpr double kMenuStep = 120.0;
constexpr auto kMenuPush = std::chrono::milliseconds(50), kMenuGap = std::chrono::milliseconds(50);
struct MenuMouse {
  double x = 0, y = 0;   // movement not yet turned into steps
  int sx = 0, sy = 0;    // the push in progress
  std::chrono::steady_clock::time_point moved, push_end, gap_end;
} g_menu_mouse;
// The right button in the menus: held since, moved how far while held (counts), dragging (the mouse
// turns the view), and until when a CIRCLE from a click is held.
constexpr double kRightDrag = 30.0;
struct RightButton {
  bool held = false, drag = false;
  double moved = 0;
  std::chrono::steady_clock::time_point circle_until;
} g_right;

void menu_mouse(double dx, double dy, std::chrono::steady_clock::time_point now) {
  MenuMouse& m = g_menu_mouse;
  if (dx != 0 || dy != 0) m.moved = now;
  else if (now - m.moved > std::chrono::milliseconds(200)) m.x = m.y = 0;  // a stray nudge is forgotten
  m.x = std::clamp(m.x + dx, -3 * kMenuStep, 3 * kMenuStep);
  m.y = std::clamp(m.y + dy, -3 * kMenuStep, 3 * kMenuStep);
  if (now >= m.push_end) m.sx = m.sy = 0;
  if (now < m.gap_end) return;
  const bool horizontal = std::abs(m.x) > std::abs(m.y);
  double& a = horizontal ? m.x : m.y;
  if (std::abs(a) < kMenuStep) return;
  (horizontal ? m.sx : m.sy) = a < 0 ? -1 : 1;
  a -= a < 0 ? -kMenuStep : kMenuStep;
  (horizontal ? m.y : m.x) = 0;
  m.push_end = now + kMenuPush;
  m.gap_end = m.push_end + kMenuGap;
}

// Counts per second (times the sensitivity) that deflect the stick fully.
constexpr double kMouseFullSpeed = 1500.0;

// The mouse's velocity (counts/s, sensitivities applied) as a right-stick deflection. Taken as one
// vector, so a diagonal keeps its direction instead of each axis saturating on its own; its length
// goes through the curve and starts at the dead-zone floor. An axis that carries a real part of the
// movement (a quarter or more) gets at least the floor, so it is not lost in the game's per-axis
// dead zone; a stray small component stays small, so a sideways sweep does not drift up or down.
// After OveredV's map_vector_to_stick (port/acv_input.cpp, MIT), simplified.
void mouse_stick(double vx, double vy, double* rx, double* ry) {
  const double len = std::hypot(vx, vy) / kMouseFullSpeed;
  *rx = *ry = 0;
  if (len < 1e-3) return;
  const double dz = g_mouse_deadzone.load(std::memory_order_relaxed), curve = g_mouse_curve.load(std::memory_order_relaxed);
  const double d = dz + (1.0 - dz) * std::pow(std::min(1.0, len), curve);
  const double ux = vx / (len * kMouseFullSpeed), uy = vy / (len * kMouseFullSpeed);
  auto axis = [&](double u) {
    double a = u * d;
    if (std::abs(u) >= 0.25 && std::abs(a) < dz) a = u < 0 ? -dz : dz;
    return a;
  };
  *rx = axis(ux);
  *ry = axis(uy);
  const double out = std::hypot(*rx, *ry);
  if (out > 1.0) *rx /= out, *ry /= out;
}

std::string trim(std::string s) {
  while (!s.empty() && std::isspace(u8(s.back()))) s.pop_back();
  size_t b = 0;
  while (b < s.size() && std::isspace(u8(s[b]))) ++b;
  return s.substr(b);
}

bool equal_ci(const std::string& a, const char* b) {
  size_t n = std::strlen(b);
  if (a.size() != n) return false;
  for (size_t i = 0; i < n; ++i)
    if (std::tolower(u8(a[i])) != std::tolower(u8(b[i]))) return false;
  return true;
}

std::vector<u32> parse_list(const std::string& value, const char* control) {
  std::vector<u32> out;
  std::istringstream items(value);
  for (std::string item; std::getline(items, item, ',');) {
    item = trim(item);
    if (item.empty()) continue;
    u32 code = key_code(item);
    if (!code) LOG_W("input", "settings [keyboard] %s: unknown input '%s'", control, item.c_str());
    else if (!bindable(code)) LOG_W("input", "settings [keyboard] %s: '%s' is reserved by the window", control, item.c_str());
    else if (std::find(out.begin(), out.end(), code) == out.end()) out.push_back(code);
  }
  return out;
}

void parse_section(const ac4::Ini& ini, const char* section, std::vector<u32>* bind) {
  std::lock_guard lk(g_mu);
  for (size_t c = 0; c < kControlCount; ++c) bind[c].clear();
  for (const auto& [name, value] : ini.entries(section)) {
    size_t c = 0;
    while (c < kControlCount && !equal_ci(name, kControls[c].name)) ++c;
    if (c == kControlCount) {
      LOG_W("input", "settings [%s]: unknown pad control '%s'", section, name.c_str());
      continue;
    }
    bind[c] = parse_list(value, kControls[c].name);
  }
}
void parse_keyboard(const ac4::Ini& ini) {
  parse_section(ini, "keyboard", g_bind);
  parse_section(ini, "menu", g_menu);
}

}  // namespace

size_t control_count() { return kControlCount; }
const char* control_name(size_t c) { return c < kControlCount ? kControls[c].name : ""; }

u32 key_code(const std::string& n) {
  for (const KeyName& k : kKeys)
    if (equal_ci(n, k.name)) return k.code;
  if (n.size() == 1 && std::isalnum(u8(n[0]))) return u32(std::toupper(u8(n[0])));  // 'A'-'Z', '0'-'9'
  if (n.size() >= 2 && (n[0] == 'F' || n[0] == 'f') && std::isdigit(u8(n[1]))) {
    int f = std::atoi(n.c_str() + 1);
    if (f >= 1 && f <= 24) return u32(VK_F1 + f - 1);
  }
  if (n.size() == 4 && equal_ci(n.substr(0, 3), "Num") && std::isdigit(u8(n[3]))) return u32(VK_NUMPAD0 + (n[3] - '0'));
  return 0;
}

std::string input_name(u32 code) {
  for (const KeyName& k : kKeys)
    if (k.code == code) return k.name;
  if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9')) return std::string(1, char(code));
  if (code >= VK_F1 && code <= VK_F24) return "F" + std::to_string(code - VK_F1 + 1);
  if (code >= VK_NUMPAD0 && code <= VK_NUMPAD9) return "Num" + std::to_string(code - VK_NUMPAD0);
  return "";
}

bool bindable(u32 code) { return code != VK_F1 && code != VK_F11 && !input_name(code).empty(); }

void load(const ac4::Ini& ini) {
  parse_keyboard(ini);
  MouseSettings m;
  auto sens = [&](const char* key, double* out) {
    if (auto v = ini.get("mouse", key)) {
      double s = std::atof(v->c_str());
      if (s > 0 && s <= 100) *out = s;
      else LOG_W("input", "settings [mouse] %s '%s' ignored (use a number above 0)", key, v->c_str());
    }
  };
  sens("sensitivity", &m.sensitivity_x);  // the earlier single setting: both axes
  m.sensitivity_y = m.sensitivity_x;
  sens("sensitivity_x", &m.sensitivity_x);
  sens("sensitivity_y", &m.sensitivity_y);
  if (auto v = ini.get("mouse", "invert_x")) m.invert_x = equal_ci(*v, "true") || *v == "1";
  if (auto v = ini.get("mouse", "invert_y")) m.invert_y = equal_ci(*v, "true") || *v == "1";
  if (auto v = ini.get("mouse", "mode")) {
    if (equal_ci(trim(*v), "camera")) m.mode = MouseMode::Camera;
    else if (!equal_ci(trim(*v), "stick")) LOG_W("input", "settings [mouse] mode '%s' ignored (use stick or camera)", v->c_str());
  }
  auto unit = [&](const char* key, double lo, double hi, double* out) {
    if (auto v = ini.get("mouse", key)) {
      double x = std::atof(v->c_str());
      if (x >= lo && x <= hi) *out = x;
      else LOG_W("input", "settings [mouse] %s '%s' ignored (use %.2f to %.2f)", key, v->c_str(), lo, hi);
    }
  };
  unit("deadzone", 0.0, 0.6, &m.deadzone);
  unit("curve", 0.3, 1.5, &m.curve);
  auto flag = [&](const char* key, bool* out) {
    if (auto v = ini.get("mouse", key)) *out = equal_ci(trim(*v), "true") || trim(*v) == "1";
  };
  flag("menu_move", &m.menu_move);
  flag("map_move", &m.map_move);
  set_mouse(m);
  size_t bound = 0;
  std::string bound_list, unbound_list;
  {
    std::lock_guard lk(g_mu);
    for (size_t c = 0; c < kControlCount; ++c) {
      if (!g_bind[c].empty()) {
        ++bound;
        std::string keys;
        for (u32 code : g_bind[c]) keys += (keys.empty() ? "" : "/") + input_name(code);
        bound_list += ac4::strprintf(" %s=[%s]", kControls[c].name, keys.c_str());
      } else {
        unbound_list += ac4::strprintf(" %s", kControls[c].name);
      }
    }
  }
  LOG_I("input", "keyboard/mouse: %zu of %zu controls bound; mouse as the %s, sensitivity %.3f x, %.3f y, dead zone %.2f, curve %.2f%s%s",
        bound, kControlCount, m.mode == MouseMode::Camera ? "camera" : "right stick", m.sensitivity_x, m.sensitivity_y, m.deadzone, m.curve,
        m.invert_x ? ", X inverted" : "", m.invert_y ? ", Y inverted" : "");
  LOG_I("input", "menus: the mouse movement %s the selection in the lists (menu_move), %s the mission map's cursor (map_move)",
        m.menu_move ? "steps" : "does not step", m.map_move ? "moves" : "does not move");
  LOG_I("input", "key map: %zu bound controls:%s", bound, bound_list.c_str());
  LOG_I("input", "key map: %zu unbound controls:%s", kControlCount - bound, unbound_list.c_str());
}

const char* mouse_mode_name(MouseMode m) { return m == MouseMode::Camera ? "camera" : "stick"; }

void store(ac4::Ini& ini) {
  std::lock_guard lk(g_mu);
  for (size_t c = 0; c < kControlCount; ++c) {
    std::string v;
    for (u32 code : g_bind[c]) v += (v.empty() ? "" : ", ") + input_name(code);
    ini.set("keyboard", kControls[c].name, v);
    std::string m;
    for (u32 code : g_menu[c]) m += (m.empty() ? "" : ", ") + input_name(code);
    if (!m.empty() || ini.get("menu", kControls[c].name)) ini.set("menu", kControls[c].name, m);
  }
  ini.remove("mouse", "sensitivity");  // the earlier single setting
  ini.set("mouse", "sensitivity_x", ac4::strprintf("%.2f", g_sensitivity_x.load()));
  ini.set("mouse", "sensitivity_y", ac4::strprintf("%.2f", g_sensitivity_y.load()));
  ini.set("mouse", "invert_x", g_invert_x.load() ? "true" : "false");
  ini.set("mouse", "invert_y", g_invert_y.load() ? "true" : "false");
  ini.set("mouse", "mode", mouse_mode_name(g_mouse_mode.load()));
  ini.set("mouse", "deadzone", ac4::strprintf("%.2f", g_mouse_deadzone.load()));
  ini.set("mouse", "curve", ac4::strprintf("%.2f", g_mouse_curve.load()));
  ini.set("mouse", "menu_move", g_menu_move.load() ? "true" : "false");
  ini.set("mouse", "map_move", g_map_move.load() ? "true" : "false");
}

std::vector<u32> get(size_t c, Layer l) {
  std::lock_guard lk(g_mu);
  return c < kControlCount ? (l == Layer::Menu ? g_menu : g_bind)[c] : std::vector<u32>{};
}

void set(size_t c, const std::vector<u32>& codes, Layer l) {
  if (c >= kControlCount) return;
  std::lock_guard lk(g_mu);
  (l == Layer::Menu ? g_menu : g_bind)[c] = codes;
}

void reset_defaults(Layer l) {
  if (l == Layer::Menu)
    parse_section(ac4::Ini::parse(std::string("[menu]\n") + ac4::settings::default_menu_text()), "menu", g_menu);
  else
    parse_section(ac4::Ini::parse(std::string("[keyboard]\n") + ac4::settings::default_keyboard_text()), "keyboard", g_bind);
}

PadOut sample(bool deliver) {
  PadOut o;
  if (!input_has_focus()) return o;
  auto now = std::chrono::steady_clock::now();
  if (s32 w = input_mouse_wheel_take()) {  // one notch: a press of 0.1 s
    (w > 0 ? g_wheel_up_until : g_wheel_down_until) = now + std::chrono::milliseconds(100);
  }
  // Presses since the game's last data count as down once, however short (a tap between two reads).
  // The game reads port 0 once per frame (the player's pad object, 0x951f94: 300 reads in 5 s at
  // 60 fps) and acts on a press of one frame (run 20261029-144921: instant clicks 5 of 5).
  std::array<bool, 256> tap{};
  u32 mouse_tap = 0;
  if (deliver) input_taps_take(&tap, &mouse_tap);
  auto down = [&](u32 code) {
    if (code < kMouse) return input_key_down(code) || tap[code];
    if (code < kWheelUp) return input_mouse_button(int(code - kMouse)) || ((mouse_tap >> (code - kMouse)) & 1) != 0;
    return now < (code == kWheelUp ? g_wheel_up_until : g_wheel_down_until);
  };
  static const bool menu_mouse_on = [] {
    const char* e = std::getenv("ACVD_MENU_MOUSE");
    return !(e && *e == '0');
  }();
  const bool in_menu = menu_mouse_on && g_menu_scene.load(std::memory_order_relaxed);
  bool neg[4] = {}, pos[4] = {};
  std::lock_guard lk(g_mu);
  auto apply = [&](const PadElem& e) {
    if (!e.valid) return;
    if (e.kind == Kind::D1) o.d1 |= e.bit;
    else if (e.kind == Kind::D2) o.d2 |= e.bit;
    else (e.positive ? pos : neg)[e.axis] = true;
  };

  for (size_t c = 0; c < kControlCount; ++c) {
    const Control& k = kControls[c];
    if (k.kind == Kind::Macro) continue;
    bool on = false;
    // Menu shortcuts take precedence globally. Otherwise a key such as Enter, bound to menu
    // CROSS and keyboard SELECT, emits both pad bits in menus (and the game can reject the chord).
    // Stick directions are the exception: a key bound to a stick direction (W: MOVE forward, also
    // menu UP) moves the stick, and only the stick. The Sortie mission map's cursor and movement
    // in missions read only the left stick; the menus take the stick as well, and the stick and
    // the d-pad together move a menu two steps per press. The arrow keys stay the d-pad.
    auto stick_key = [&](u32 code) {
      for (size_t a = 0; a < kControlCount; ++a)
        if (kControls[a].kind == Kind::Axis && std::find(g_bind[a].begin(), g_bind[a].end(), code) != g_bind[a].end())
          return true;
      return false;
    };
    auto menu_key = [&](u32 code) {
      if (k.kind == Kind::Axis) return false;
      for (const auto& menu_control : g_menu)
        if (std::find(menu_control.begin(), menu_control.end(), code) != menu_control.end()) return true;
      return false;
    };
    for (u32 code : g_bind[c]) {
      if (in_menu && code >= kMouse) continue;  // the mouse has its own meaning there (below)
      if (!menu_key(code) && down(code)) { on = true; break; }
    }
    if (!on) {
      for (u32 code : g_menu[c]) {
        if (k.kind == Kind::D1 && (k.bit & (UP | DOWN | LEFT | RIGHT)) && stick_key(code)) continue;
        if (down(code)) { on = true; break; }
      }
    }
    if (!on) continue;
    apply(PadElem{true, k.kind, k.bit, k.axis, k.positive});
  }

  if (!in_menu) g_right = {};
  bool menu_look = in_menu && (down(kMouse + 2) || g_right.drag);
  if (in_menu) {
    if (down(kMouse)) o.d2 |= CROSS;
    if (now < g_right.circle_until) o.d2 |= CIRCLE;
    if (down(kWheelUp)) o.d1 |= UP;
    if (down(kWheelDown)) o.d1 |= DOWN;
  }

  int* axes[4] = {&o.lx, &o.ly, &o.rx, &o.ry};
  for (int a = 0; a < 4; ++a)
    if (neg[a] || pos[a]) *axes[a] = neg[a] && pos[a] ? 128 : neg[a] ? 0 : 255;

  // The mouse turns and looks as the right stick, deflected by its speed since the game's previous
  // read (the game reads once per frame). Only the delivering read takes the movement; other reads
  // see the same deflection. Bound keys on the right stick win.
  if (deliver) {
    s64 dx = 0, dy = 0;
    input_mouse_take(&dx, &dy);
    const double dt = std::clamp(std::chrono::duration<double>(now - g_mouse_read).count(), 0.004, 0.25);
    g_mouse_read = now;
    if (in_menu) {
      // Right button: a drag turns the view; a click (let go before kRightDrag counts of movement,
      // or pressed and let go between two reads) is CIRCLE.
      const bool held = input_mouse_button(1), tapped = ((mouse_tap >> 1) & 1) != 0;
      RightButton& rb = g_right;
      if (held) {
        if (!rb.held) rb = {true, false, 0, rb.circle_until};
        rb.moved += std::abs(double(dx)) + std::abs(double(dy));
        if (rb.moved >= kRightDrag) rb.drag = true;
      } else {
        if ((rb.held || tapped) && !rb.drag) rb.circle_until = now + std::chrono::milliseconds(120);
        rb.held = rb.drag = false;
      }
      menu_look = down(kMouse + 2) || rb.drag;
      if (rb.held && !rb.drag) dx = dy = 0;  // not a step of the cursor while it may still become a drag
    }
    if (in_menu && !menu_look) {
      g_mouse_rx = g_mouse_ry = 0;
      const bool c = input_mouse_captured() &&
                     (on_mission_map() ? g_map_move : g_menu_move).load(std::memory_order_relaxed);
      menu_mouse(c ? double(dx) * g_sensitivity_x.load(std::memory_order_relaxed) : 0,
                 c ? double(dy) * g_sensitivity_y.load(std::memory_order_relaxed) : 0, now);
    } else if (input_mouse_captured()) {
      mouse_stick(double(dx) / dt * g_sensitivity_x.load(std::memory_order_relaxed),
                  double(dy) / dt * g_sensitivity_y.load(std::memory_order_relaxed), &g_mouse_rx, &g_mouse_ry);
      if (g_invert_x.load(std::memory_order_relaxed)) g_mouse_rx = -g_mouse_rx;
      if (g_invert_y.load(std::memory_order_relaxed)) g_mouse_ry = -g_mouse_ry;
    } else {
      g_mouse_rx = g_mouse_ry = 0;
    }
  }
  auto stick = [](double d) { return std::clamp(int(128.0 + d * 127.5), 0, 255); };
  if (in_menu && !menu_look) {
    if (o.lx < 0 && g_menu_mouse.sx) o.lx = stick(g_menu_mouse.sx);
    if (o.ly < 0 && g_menu_mouse.sy) o.ly = stick(g_menu_mouse.sy);
  }
  if (o.rx < 0 && g_mouse_rx != 0) o.rx = stick(g_mouse_rx);
  if (o.ry < 0 && g_mouse_ry != 0) o.ry = stick(g_mouse_ry);
  return o;
}

void scene_started(const std::string& thread_name) {
  const size_t n = thread_name.size();
  if (n < 5 || thread_name.compare(n - 5, 5, "Scene") != 0) return;
  const bool menu = thread_name != "Ac4SortieScene";
  if (g_menu_scene.exchange(menu) != menu) LOG_I("input", "mouse: %s (%s)", menu ? "menu cursor" : "mission controls", thread_name.c_str());
}

std::string mission_button(size_t c) {
  if (c >= kControlCount || kControls[c].slot < 0) return "";
  const Control& k = kControls[c];
  if (k.kind == Kind::D1) {
    if (k.bit == START) return "START";
    if (k.bit == SELECT) return "SELECT";
    if (k.bit == L3) return "L3";
    if (k.bit == R3) return "R3";
    if (k.bit == UP) return "D-PAD UP";
    if (k.bit == DOWN) return "D-PAD DOWN";
    if (k.bit == LEFT) return "D-PAD LEFT";
    if (k.bit == RIGHT) return "D-PAD RIGHT";
  } else if (k.kind == Kind::D2) {
    if (k.bit == CROSS) return "CROSS";
    if (k.bit == CIRCLE) return "CIRCLE";
    if (k.bit == SQUARE) return "SQUARE";
    if (k.bit == TRIANGLE) return "TRIANGLE";
    if (k.bit == L1) return "L1";
    if (k.bit == R1) return "R1";
    if (k.bit == L2) return "L2";
    if (k.bit == R2) return "R2";
  }
  return "";
}

MouseSettings mouse() {
  return {g_sensitivity_x.load(std::memory_order_relaxed), g_sensitivity_y.load(std::memory_order_relaxed),
          g_invert_x.load(std::memory_order_relaxed), g_invert_y.load(std::memory_order_relaxed),
          g_mouse_mode.load(std::memory_order_relaxed), g_mouse_deadzone.load(std::memory_order_relaxed),
          g_mouse_curve.load(std::memory_order_relaxed), g_menu_move.load(std::memory_order_relaxed),
          g_map_move.load(std::memory_order_relaxed)};
}

void set_mouse(const MouseSettings& m) {
  g_sensitivity_x = m.sensitivity_x;
  g_sensitivity_y = m.sensitivity_y;
  g_invert_x = m.invert_x;
  g_invert_y = m.invert_y;
  g_mouse_mode = m.mode;
  g_mouse_deadzone = m.deadzone;
  g_mouse_curve = m.curve;
  g_menu_move = m.menu_move;
  g_map_move = m.map_move;
}

}  // namespace rt::bindings
