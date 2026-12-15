// HLE: sys_io (cellPad, cellKb, cellMouse).
// Pad port 0 combines every controller in use (gamepads.h get_merged: XInput and PlayStation
// controllers) with the keyboard and mouse; ports 1-3 stay empty, except on the title's
// MULTIPLAYER screen (SPLIT-SCREEN: two players on one PC), where each controller in use has a
// port of its own in the order of first use (gamepads.h get_player). Keyboard/mouse libraries
// report no device (the game is played with the pad; host keyboard input feeds the pad emulation
// instead).
#define WIN32_LEAN_AND_MEAN
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <sstream>
#include <thread>

#include <windows.h>
#include <xinput.h>

#include "common/file.h"
#include "ppu/ppu_recomp.h"
#include "common/settings_file.h"
#include "runtime/config.h"
#include "runtime/gamepads.h"
#include "runtime/hle.h"
#include "runtime/lv2/lv2.h"
#include "runtime/bindings.h"
#include "runtime/gpu/input_hooks.h"
#include "runtime/gpu/window.h"
#include "runtime/input.h"
#include "runtime/memory.h"
#include "runtime/rsx/rsx.h"
#include "runtime/spurs_jq_diag.h"
#include "runtime/sysdialog.h"
#include "runtime/ui/overlay.h"

namespace rt {
namespace {

constexpr s32 PAD_ERR_INVALID_PARAMETER = s32(0x80121102), PAD_ERR_ALREADY_INITIALIZED = s32(0x80121103),
              PAD_ERR_UNINITIALIZED = s32(0x80121104), PAD_ERR_NO_DEVICE = s32(0x80121107);
// PS3 pad ports: Sony SDK defines CELL_PAD_MAX_PORT_NUM = 7.
// kMaxPads (127) is only the upper bound accepted by cellPadInit(max).
constexpr u32 kPadMaxPortNum = 7, kMaxPads = 127, kPorts = 4;

// Digital1
constexpr u16 SELECT = 0x1, L3 = 0x2, R3 = 0x4, START = 0x8, UP = 0x10, RIGHT = 0x20, DOWN = 0x40, LEFT = 0x80;
// Digital2
constexpr u16 L2 = 0x1, R2 = 0x2, L1 = 0x4, R1 = 0x8, TRIANGLE = 0x10, CIRCLE = 0x20, CROSS = 0x40, SQUARE = 0x80;

struct PadState {
  u16 d1 = 0, d2 = 0;
  u8 rx = 128, ry = 128, lx = 128, ly = 128;
  u8 press[12] = {};  // right left up down tri circle cross square l1 r1 l2 r2
  bool connected = false;
};

std::mutex g_mu;
bool g_init = false;
u32 g_max = 0;
u32 g_press_mode[kPorts] = {}, g_sensor_mode[kPorts] = {};
u16 g_last[kPorts][24];
bool g_have_last[kPorts] = {};
bool g_was_held[kPorts] = {};       // the previous read found the controller held (system dialog, PC SETTINGS)
u32 g_seen_release[kPorts] = {};    // sysdlg::released_count() at the previous read
// Scripted pad buttons on port 0 (--control "pad ..."): held until the given system time.
std::atomic<u32> g_inject_bits{0};  // d1 << 16 | d2
std::atomic<u64> g_inject_until_us{0};
std::atomic<int> g_inject_axes[4] = {-1, -1, -1, -1};  // control "stick": lx ly rx ry, -1 = not injected
std::atomic<u64> g_inject_axes_until_us{0};

u8 axis(SHORT v) { return u8(std::clamp((int(v) + 32768) >> 8, 0, 255)); }

// DIAG control file (env ACVD_CTRL=<path>): a test driver writes commands there, the runtime
// takes the file (deletes it) every 100 ms. Lines:
//   press <button>[+<button>...] [ms]   queue a press (default 150 ms; 150 ms released after)
//   shot <path>                         save the last frame as PNG (main loop)
//   quit                                stop the run
// Buttons: cross circle square triangle start select up down left right l1 r1 l2 r2.
namespace ctl {
struct Step { u16 d1, d2; double dur; };
std::mutex mu;
std::vector<Step> queue;
size_t head = 0;
double step_end = 0, gap_end = 0, next_poll = 0;
bool active = false;
Step cur{};
std::string shot_req;
std::atomic<bool> quit{false};

bool button(const std::string& n, u16* d1, u16* d2) {
  static const struct { const char* n; u16 d1, d2; } k[] = {
      {"cross", 0, CROSS}, {"circle", 0, CIRCLE}, {"square", 0, SQUARE}, {"triangle", 0, TRIANGLE},
      {"start", START, 0}, {"select", SELECT, 0}, {"up", UP, 0},          {"down", DOWN, 0},
      {"left", LEFT, 0},   {"right", RIGHT, 0},   {"l1", 0, L1},          {"r1", 0, R1},
      {"l2", 0, L2},       {"r2", 0, R2}};
  for (auto& e : k)
    if (n == e.n) { *d1 |= e.d1; *d2 |= e.d2; return true; }
  return false;
}

void poll(double now) {
  static const char* path = std::getenv("ACVD_CTRL");
  if (!path || now < next_poll) return;
  next_poll = now + 0.1;
  FILE* f = std::fopen(path, "rb");
  if (!f) return;
  std::string all;
  char buf[512];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) all.append(buf, n);
  std::fclose(f);
  std::remove(path);
  std::istringstream in(all);
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string cmd, arg;
    ls >> cmd;
    if (cmd == "press") {
      std::string names;
      double ms = 150;
      ls >> names >> ms;
      Step s{0, 0, ms / 1000.0};
      size_t p = 0;
      bool ok = true;
      while (p <= names.size()) {
        size_t q = names.find('+', p);
        if (q == std::string::npos) q = names.size();
        ok &= button(names.substr(p, q - p), &s.d1, &s.d2);
        p = q + 1;
      }
      if (ok) queue.push_back(s);
      LOG_I("ctl", "press %s %.0f ms%s", names.c_str(), ms, ok ? "" : " (unknown button, ignored)");
    } else if (cmd == "shot") {
      std::getline(ls >> std::ws, arg);
      shot_req = arg;
    } else if (cmd == "quit") {
      quit = true;
    }
  }
}

// Applied to port 0 on every read.
void apply(double now, u16* d1, u16* d2) {
  std::lock_guard lk(mu);
  poll(now);
  if (active && now >= step_end) { active = false; gap_end = now + 0.15; }
  if (!active && now >= gap_end && head < queue.size()) {
    cur = queue[head++];
    active = true;
    step_end = now + cur.dur;
    LOG_I("ctl", "pressing d1=0x%02x d2=0x%02x for %.0f ms", cur.d1, cur.d2, cur.dur * 1000);
  }
  if (active) { *d1 |= cur.d1; *d2 |= cur.d2; }
}
}  // namespace ctl

PadState read_port(u32 port, bool deliver = false) {
  PadState s;
  XINPUT_STATE xs{};  // the controllers for this port, in XInput's layout (gamepads.h)
  bool xin = !input_isolated() && (port == 0 && pads::get_merged(&xs));
  if (xin) {
    s.connected = true;
    const auto& g = xs.Gamepad;
    WORD b = ui::pad_suppressed(port, g.wButtons);  // buttons still held from closing PC SETTINGS stay there
    if (b & XINPUT_GAMEPAD_BACK) s.d1 |= SELECT;
    if (b & XINPUT_GAMEPAD_LEFT_THUMB) s.d1 |= L3;
    if (b & XINPUT_GAMEPAD_RIGHT_THUMB) s.d1 |= R3;
    if (b & XINPUT_GAMEPAD_START) s.d1 |= START;
    if (b & XINPUT_GAMEPAD_DPAD_UP) s.d1 |= UP;
    if (b & XINPUT_GAMEPAD_DPAD_RIGHT) s.d1 |= RIGHT;
    if (b & XINPUT_GAMEPAD_DPAD_DOWN) s.d1 |= DOWN;
    if (b & XINPUT_GAMEPAD_DPAD_LEFT) s.d1 |= LEFT;
    if (g.bLeftTrigger > 30) s.d2 |= L2;
    if (g.bRightTrigger > 30) s.d2 |= R2;
    if (b & XINPUT_GAMEPAD_LEFT_SHOULDER) s.d2 |= L1;
    if (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) s.d2 |= R1;
    if (b & XINPUT_GAMEPAD_Y) s.d2 |= TRIANGLE;
    if (b & XINPUT_GAMEPAD_B) s.d2 |= CIRCLE;
    if (b & XINPUT_GAMEPAD_A) s.d2 |= CROSS;
    if (b & XINPUT_GAMEPAD_X) s.d2 |= SQUARE;
    s.lx = axis(g.sThumbLX);
    s.ly = u8(255 - axis(g.sThumbLY));  // PS3 Y axis points down
    s.rx = axis(g.sThumbRX);
    s.ry = u8(255 - axis(g.sThumbRY));
    s.press[10] = g.bLeftTrigger;
    s.press[11] = g.bRightTrigger;
  }
  if (port == 0) {
    // Keyboard and mouse bindings (bindings.h; always available on port 0).
    s.connected = true;
    bindings::PadOut k = bindings::sample(deliver);
    s.d1 |= k.d1;
    s.d2 |= k.d2;
    if (k.lx >= 0) s.lx = u8(k.lx);
    if (k.ly >= 0) s.ly = u8(k.ly);
    if (k.rx >= 0) s.rx = u8(k.rx);
    if (k.ry >= 0) s.ry = u8(k.ry);
    if (lv2::system_time_us() < g_inject_until_us.load()) {
      u32 bits = g_inject_bits.load();
      s.d1 |= u16(bits >> 16);
      s.d2 |= u16(bits);
    }
    if (lv2::system_time_us() < g_inject_axes_until_us.load()) {
      u8* axes[4] = {&s.lx, &s.ly, &s.rx, &s.ry};
      for (int a = 0; a < 4; ++a)
        if (int v = g_inject_axes[a].load(); v >= 0) *axes[a] = u8(v);
    }
    double cur_t = double(lv2::system_time_us()) / 1e6;
    if (cfg().auto_confirm) {
      if (cur_t >= 14.0 && cur_t <= 15.5 && !g_draw_dropped_to_one.load()) {
        s.d2 |= CROSS; // dismiss Dialog 1 (Notice OK)
      } else if (cur_t >= 16.0 && cur_t <= 17.5) {
        s.d2 |= CIRCLE; // decline network sign-in (choose No / Cancel)
      } else if (cur_t >= 18.0 && cur_t <= 19.5) {
        s.d2 |= CIRCLE; // decline secondary network prompt
      } else if (cur_t >= 26.5 && cur_t <= 26.8) {
        s.d1 |= RIGHT; // on Convert screen: move focus to Make New Data
      } else if (cur_t >= 27.5 && cur_t <= 28.0) {
        s.d2 |= CROSS; // select Make New Data
      } else if (cur_t >= 28.8 && cur_t <= 29.3) {
        s.d2 |= CROSS; // confirm modal dialog "Create new data?"
      } else if (cur_t >= 30.0 && cur_t <= 30.5) {
        s.d2 |= CROSS; // confirm secondary dialog if any
      } else if (cur_t >= 33.0 && cur_t <= 33.5) {
        s.d2 |= CROSS; // dismiss Welcome dialog OK
      } else if (cur_t >= 42.0 && cur_t <= 42.3) {
        s.d1 |= DOWN;  // on Setup screen: move focus from Emblem to Pilot Name
      } else if (cur_t >= 44.0 && cur_t <= 44.5) {
        s.d2 |= CROSS; // activate Pilot Name
      } else if (cur_t >= 46.5 && cur_t <= 47.0) {
        s.d1 |= START; // submit name if virtual keyboard
      } else if (cur_t >= 49.0 && cur_t <= 49.3) {
        s.d1 |= DOWN;  // move downwards towards Finish
      } else if (cur_t >= 51.0 && cur_t <= 51.3) {
        s.d1 |= RIGHT; // move to Finish button
      } else if (cur_t >= 53.0 && cur_t <= 53.5) {
        s.d2 |= CROSS; // press Finish!
      } else if (cur_t >= 55.0 && cur_t <= 55.5) {
        s.d2 |= CROSS; // confirm Finish prompt
      } else if (cur_t >= 57.0 && cur_t <= 57.5) {
        s.d2 |= CROSS; // confirm secondary prompt
      }
    }
    ctl::apply(cur_t, &s.d1, &s.d2);
  }
  auto pr = [](bool on, u8 cur) { return on ? std::max<u8>(cur, 255) : cur; };
  s.press[0] = pr(s.d1 & RIGHT, s.press[0]);
  s.press[1] = pr(s.d1 & LEFT, s.press[1]);
  s.press[2] = pr(s.d1 & UP, s.press[2]);
  s.press[3] = pr(s.d1 & DOWN, s.press[3]);
  s.press[4] = pr(s.d2 & TRIANGLE, s.press[4]);
  s.press[5] = pr(s.d2 & CIRCLE, s.press[5]);
  s.press[6] = pr(s.d2 & CROSS, s.press[6]);
  s.press[7] = pr(s.d2 & SQUARE, s.press[7]);
  s.press[8] = pr(s.d2 & L1, s.press[8]);
  s.press[9] = pr(s.d2 & R1, s.press[9]);
  if (!(s.d2 & L2)) s.press[10] = std::min<u8>(s.press[10], 30);
  if ((s.d2 & L2) && !s.press[10]) s.press[10] = 255;
  if ((s.d2 & R2) && !s.press[11]) s.press[11] = 255;
  return s;
}

s32 cellPadInit(u32 max) {
  std::lock_guard lk(g_mu);
  if (g_init) return PAD_ERR_ALREADY_INITIALIZED;
  if (max == 0 || max > kMaxPads) return PAD_ERR_INVALID_PARAMETER;
  g_init = true;
  g_max = std::min(max, kPorts);
  std::fill(std::begin(g_have_last), std::end(g_have_last), false);
  LOG_I("pad", "cellPadInit(%u)", max);
  return CELL_OK;
}
s32 cellPadEnd() {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  g_init = false;
  return CELL_OK;
}
s32 cellPadClearBuf(u32 port) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max) return PAD_ERR_INVALID_PARAMETER;
  g_have_last[port] = false;
  return CELL_OK;
}
struct PadData {
  bes32 len;
  be16 button[64];
};
s32 cellPadGetData(u32 port, Ptr<PadData> data) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max || !data) return PAD_ERR_INVALID_PARAMETER;
  PadState s = read_port(port, true);
  if (!s.connected) return PAD_ERR_NO_DEVICE;
  ui::PadMode ui_mode = ui::pad_mode();
  const bool held = sysdlg::active() || ui_mode != ui::PadMode::Normal;
  if (held) {  // a system dialog or PC SETTINGS holds the controller: the game sees it at rest
    PadState idle;
    idle.connected = true;
    s = idle;
  }
  // When the controller comes back, the next data is reported in full, changed or not: while the
  // system holds it the game clears its own copy (sticks at 0: fully up and left), and "no change"
  // would leave that copy in place until something was pressed (the hub's cursor ran on after the
  // load list until a click; on a PS3 the analog sticks' noise refreshes it).
  u32 released = sysdlg::released_count();
  if ((g_was_held[port] && !held) || g_seen_release[port] != released) g_have_last[port] = false;
  g_was_held[port] = held;
  g_seen_release[port] = released;
  static u16 s_prev_pad_digital[kPadMaxPortNum] = {0xffff, 0xffff, 0xffff, 0xffff};
  static int s_prev_pad_focus = -1;
  u8 btn1 = u8(s.d1);
  u8 btn2 = u8(s.d2);
  u16 digital = (u16(btn1) << 8) | btn2;
  int focus = input_has_focus() ? 1 : 0;
  if (digital != s_prev_pad_digital[port] || focus != s_prev_pad_focus) {
    s_prev_pad_digital[port] = digital;
    s_prev_pad_focus = focus;
    LOG_I("pad", "pad: digital 0x%04x (btn1=0x%02x btn2=0x%02x) focus=%d", digital, btn1, btn2, focus);
  }
  static u16 s_last_log_d1[kPadMaxPortNum] = {};
  static u16 s_last_log_d2[kPadMaxPortNum] = {};
  if (cfg().trace_hle && (s.d1 != s_last_log_d1[port] || s.d2 != s_last_log_d2[port])) {
    s_last_log_d1[port] = s.d1;
    s_last_log_d2[port] = s.d2;
    double t_sec = double(lv2::system_time_us()) / 1e6;
    LOG_I("pad-trace", "[%.4fs] cellPadGetData(port=%u): d1=0x%04x d2=0x%04x [CROSS=%d CIRCLE=%d SQUARE=%d TRIANGLE=%d START=%d SELECT=%d UP=%d DOWN=%d LEFT=%d RIGHT=%d]",
          t_sec, port, s.d1, s.d2,
          !!(s.d2 & CROSS), !!(s.d2 & CIRCLE), !!(s.d2 & SQUARE), !!(s.d2 & TRIANGLE),
          !!(s.d1 & START), !!(s.d1 & SELECT), !!(s.d1 & UP), !!(s.d1 & DOWN), !!(s.d1 & LEFT), !!(s.d1 & RIGHT));
  }
  u16 b[24] = {};
  b[2] = s.d1;
  b[3] = s.d2;
  b[4] = s.rx;
  b[5] = s.ry;
  b[6] = s.lx;
  b[7] = s.ly;
  for (int i = 0; i < 12; ++i) b[8 + i] = s.press[i];
  b[20] = b[21] = b[22] = 512;  // sensors at rest (X/Y/Z centred, 1 g)
  b[23] = 512;
  s32 len = g_sensor_mode[port] ? 24 : (g_press_mode[port] ? 20 : 8);
  if (g_have_last[port] && std::memcmp(g_last[port], b, sizeof b) == 0) {
    data->len = 0;  // CELL_PAD_LEN_NO_CHANGE
    return CELL_OK;
  }
  std::memcpy(g_last[port], b, sizeof b);
  g_have_last[port] = true;
  data->len = len;
  b[0] = 0;
  b[1] = u16((0x7 << 4) | std::min(len / 2, 15));
  for (int i = 0; i < 64; ++i) data->button[i] = i < len ? b[i] : 0;
  return CELL_OK;
}
struct PadInfo {
  be32 max_connect, now_connect, system_info;
  be16 vendor_id[kPadMaxPortNum], product_id[kPadMaxPortNum];
  u8 status[kPadMaxPortNum];
  u8 reserved[9];
};
s32 cellPadGetInfo(Ptr<PadInfo> info) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  std::memset(info.get(), 0, sizeof(PadInfo));
  info->max_connect = g_max;
  u32 now = 0;
  for (u32 p = 0; p < g_max; ++p) {
    bool c = read_port(p).connected;
    if (c) ++now;
    info->vendor_id[p] = 0x054c;   // Sony
    info->product_id[p] = 0x0268;  // DUALSHOCK 3 (reported to the game)
    info->status[p] = c ? 1 : 0;
  }
  info->now_connect = now;
  info->system_info = sysdlg::active() ? 1 : 0;  // CELL_PAD_INFO_INTERCEPTED
  return CELL_OK;
}
struct PadInfo2 {
  be32 max_connect, now_connect, system_info;
  be32 port_status[kPadMaxPortNum];
  be32 port_setting[kPadMaxPortNum];
  be32 device_capability[kPadMaxPortNum];
  be32 device_type[kPadMaxPortNum];
};
s32 cellPadGetInfo2(Ptr<PadInfo2> info) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  std::memset(info.get(), 0, sizeof(PadInfo2));
  info->max_connect = g_max;
  u32 now = 0;
  for (u32 p = 0; p < g_max; ++p) {
    bool c = read_port(p).connected;
    if (c) ++now;
    info->port_status[p] = c ? 1 : 0;
    info->device_capability[p] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10;
    info->device_type[p] = 0;
  }
  info->now_connect = now;
  info->system_info = sysdlg::active() ? 1 : 0;
  return CELL_OK;
}
// CELL_PAD_SETTING_PRESS_ON (2) / SENSOR_ON (4): the game asks for the pressure / motion data this
// way as well as with cellPadSetPressMode; without it the triggers read as not pressed.
s32 cellPadSetPortSetting(u32 port, u32 setting) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max) return PAD_ERR_INVALID_PARAMETER;
  g_press_mode[port] = (setting >> 1) & 1;
  g_sensor_mode[port] = (setting >> 2) & 1;
  g_have_last[port] = false;
  LOG_I("pad", "cellPadSetPortSetting(%u, 0x%x)", port, setting);
  return CELL_OK;
}
s32 cellPadGetCapabilityInfo(u32 port, Ptr<be32> info) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max) return PAD_ERR_INVALID_PARAMETER;
  if (!read_port(port).connected) return PAD_ERR_NO_DEVICE;
  info[0] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10;  // PS3 conformity, press, sensor, analog stick, actuator
  for (int i = 1; i < 32; ++i) info[i] = 0;
  return CELL_OK;
}
s32 cellPadSetPressMode(u32 port, u32 mode) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max || mode > 1) return PAD_ERR_INVALID_PARAMETER;
  g_press_mode[port] = mode;
  return CELL_OK;
}
s32 cellPadSetSensorMode(u32 port, u32 mode) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max || mode > 1) return PAD_ERR_INVALID_PARAMETER;
  g_sensor_mode[port] = mode;
  return CELL_OK;
}
// Whether the pad on a port supports pressure-sensitive buttons / motion sensors: 1 or 0, or an
// error (every connected pad here reports both, as a DUALSHOCK 3 does).
s32 cellPadInfoPressMode(u32 port) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= kMaxPads) return PAD_ERR_INVALID_PARAMETER;
  if (port >= g_max || !read_port(port).connected) return PAD_ERR_NO_DEVICE;
  return 1;
}
s32 cellPadInfoSensorMode(u32 port) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= kMaxPads) return PAD_ERR_INVALID_PARAMETER;
  if (port >= g_max || !read_port(port).connected) return PAD_ERR_NO_DEVICE;
  return 1;
}
struct ActParam {
  u8 motor[2], reserved[6];
};
s32 cellPadSetActDirect(u32 port, Ptr<ActParam> p) {
  std::lock_guard lk(g_mu);
  if (!g_init) return PAD_ERR_UNINITIALIZED;
  if (port >= g_max || !p) return PAD_ERR_INVALID_PARAMETER;
  if (!input_isolated())  // large motor 0-255, small motor on/off
    pads::vibrate(int(port), WORD(WORD(p->motor[1]) * 257), WORD(p->motor[0] ? 0xC000 : 0));
  return CELL_OK;
}

// ---- keyboard / mouse: no devices ----
constexpr s32 KB_ERR_NO_DEVICE = s32(0x80121007), MOUSE_ERR_NO_DEVICE = s32(0x80121207);

// PS3 SDK / PSL1GHT / RPCS3 definitions:
// RPCS3: rpcs3/Emu/Cell/Modules/cellKb.h:44, rpcs3/Emu/Io/Keyboard.h:20 (CELL_KB_MAX_KEYBOARDS = 127)
// PSL1GHT: ppu/include/io/kb.h:17 (MAX_KEYBOARDS = 127)
#pragma pack(push, 1)
struct CellKbInfo {
  u32 max_connect;
  u32 now_connect;
  u32 info;
  u8 status[127];
};
static_assert(sizeof(CellKbInfo) == 139, "CellKbInfo must be 139 bytes (12 + 127)");

// RPCS3: rpcs3/Emu/Cell/Modules/cellMouse.h:24, rpcs3/Emu/Cell/Modules/cellMouse.h:21 (CELL_MAX_MICE = 127)
// PSL1GHT: ppu/include/io/mouse.h:17 (MAX_MICE = 127)
struct CellMouseInfo {
  u32 max_connect;
  u32 now_connect;
  u32 info;
  u16 vendor_id[127];
  u16 product_id[127];
  u8 status[127];
};
static_assert(sizeof(CellMouseInfo) == 647, "CellMouseInfo must be 647 bytes (12 + 127*5)");
#pragma pack(pop)

s32 cellKbInit(u32 max) { return CELL_OK; }
s32 cellKbEnd() { return CELL_OK; }
s32 cellKbClearBuf(u32 port) { return KB_ERR_NO_DEVICE; }
s32 cellKbGetInfo(u32 info) {
  std::memset(ppu::mem() + info, 0, sizeof(CellKbInfo));
  ppu::w32(info, 1);
  return CELL_OK;
}
s32 cellKbRead(u32 port, u32 data) { return KB_ERR_NO_DEVICE; }
s32 cellKbSetCodeType(u32 port, u32 type) { return CELL_OK; }
s32 cellKbSetReadMode(u32 port, u32 mode) { return CELL_OK; }
s32 cellMouseInit(u32 max) { return CELL_OK; }
s32 cellMouseEnd() { return CELL_OK; }
s32 cellMouseGetInfo(u32 info) {
  std::memset(ppu::mem() + info, 0, sizeof(CellMouseInfo));
  ppu::w32(info, 1);
  return CELL_OK;
}
s32 cellMouseGetData(u32 port, u32 data) { return MOUSE_ERR_NO_DEVICE; }
s32 cellMouseGetDataList(u32 port, u32 list) { return MOUSE_ERR_NO_DEVICE; }
s32 cellMouseClearBuf(u32 port) { return MOUSE_ERR_NO_DEVICE; }

}  // namespace

bool input_quit_requested() { return ctl::quit.load(); }
bool input_take_shot_request(std::string* path) {
  std::lock_guard lk(ctl::mu);
  if (ctl::shot_req.empty()) return false;
  *path = std::move(ctl::shot_req);
  ctl::shot_req.clear();
  return true;
}
void pad_inject(u16 d1, u16 d2, u32 ms) {
  g_inject_bits = (u32(d1) << 16) | d2;
  g_inject_until_us = lv2::system_time_us() + u64(ms) * 1000;
}
void stick_inject(int lx, int ly, int rx, int ry, u32 ms) {
  const int v[4] = {lx, ly, rx, ry};
  for (int a = 0; a < 4; ++a) g_inject_axes[a] = std::clamp(v[a], -1, 255);
  g_inject_axes_until_us = lv2::system_time_us() + u64(ms) * 1000;
}
void input_thread_started(const std::string&) {}

static hle::Module s_module("sys_io", {
    HLE_FN(cellKbClearBuf),
    HLE_FN(cellKbEnd),
    HLE_FN(cellKbGetInfo),
    HLE_FN(cellKbInit),
    HLE_FN(cellKbRead),
    HLE_FN(cellKbSetCodeType),
    HLE_FN(cellKbSetReadMode),
    HLE_FN(cellMouseClearBuf),
    HLE_FN(cellMouseEnd),
    HLE_FN(cellMouseGetData),
    HLE_FN(cellMouseGetDataList),
    HLE_FN(cellMouseGetInfo),
    HLE_FN(cellMouseInit),
    HLE_FN(cellPadClearBuf),
    HLE_FN(cellPadEnd),
    HLE_FN(cellPadGetCapabilityInfo),
    HLE_FN(cellPadGetData),
    HLE_FN(cellPadGetInfo),
    HLE_FN(cellPadGetInfo2),
    HLE_FN(cellPadInfoPressMode),
    HLE_FN(cellPadInfoSensorMode),
    HLE_FN(cellPadInit),
    HLE_FN(cellPadSetActDirect),
    HLE_FN(cellPadSetPortSetting),
    HLE_FN(cellPadSetPressMode),
    HLE_FN(cellPadSetSensorMode),
});

}  // namespace rt
