#include "launcher/theme.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>

#include <algorithm>
#include <string>

namespace theme {
namespace {

HWND g_hot = nullptr;

int px(int v, int dpi) { return MulDiv(v, dpi, 96); }

void fill(HDC dc, const RECT& r, COLORREF c) {
  SetDCBrushColor(dc, c);
  FillRect(dc, &r, HBRUSH(GetStockObject(DC_BRUSH)));
}

void frame(HDC dc, RECT r, COLORREF c, int t) {
  for (int i = 0; i < t; ++i) {
    SetDCBrushColor(dc, c);
    FrameRect(dc, &r, HBRUSH(GetStockObject(DC_BRUSH)));
    InflateRect(&r, -1, -1);
  }
}

HFONT font(const wchar_t* face, int pt, int weight, UINT dpi) {
  LOGFONTW lf{};
  lf.lfHeight = -MulDiv(pt, int(dpi), 72);
  lf.lfWeight = weight;
  lf.lfQuality = CLEARTYPE_QUALITY;
  lstrcpynW(lf.lfFaceName, face, LF_FACESIZE);
  return CreateFontIndirectW(&lf);
}

// The selection marker of the game's menus: an L-shaped bracket in each corner.
void corner_brackets(HDC dc, const RECT& r, int len, int t, COLORREF c) {
  auto bar = [&](int x0, int y0, int x1, int y1) { fill(dc, RECT{x0, y0, x1, y1}, c); };
  bar(r.left, r.top, r.left + len, r.top + t), bar(r.left, r.top, r.left + t, r.top + len);
  bar(r.right - len, r.top, r.right, r.top + t), bar(r.right - t, r.top, r.right, r.top + len);
  bar(r.left, r.bottom - t, r.left + len, r.bottom), bar(r.left, r.bottom - len, r.left + t, r.bottom);
  bar(r.right - len, r.bottom - t, r.right, r.bottom), bar(r.right - t, r.bottom - len, r.right, r.bottom);
}

LRESULT CALLBACK hover_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
  switch (msg) {
    case WM_MOUSEMOVE:
      if (g_hot != h) {
        HWND old = g_hot;
        g_hot = h;
        TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        if (old) InvalidateRect(old, nullptr, FALSE);
        InvalidateRect(h, nullptr, FALSE);
      }
      break;
    case WM_MOUSELEAVE:
      if (g_hot == h) g_hot = nullptr;
      InvalidateRect(h, nullptr, FALSE);
      break;
    case WM_NCDESTROY:
      if (g_hot == h) g_hot = nullptr;
      RemoveWindowSubclass(h, hover_proc, 1);
      break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

}  // namespace

void make_fonts(Fonts& f, UINT dpi) {
  for (HFONT* p : {&f.body, &f.title, &f.small, &f.play})
    if (*p) DeleteObject(*p), *p = nullptr;
  f.body = font(L"Bahnschrift", 10, FW_NORMAL, dpi);
  f.title = font(L"Bahnschrift", 13, FW_SEMIBOLD, dpi);
  f.small = font(L"Bahnschrift", 9, FW_NORMAL, dpi);
  f.play = font(L"Bahnschrift", 17, FW_SEMIBOLD, dpi);
}

HBRUSH bg_brush() {
  static HBRUSH b = CreateSolidBrush(kBg);
  return b;
}
HBRUSH field_brush() {
  static HBRUSH b = CreateSolidBrush(kField);
  return b;
}

void dark_caption(HWND wnd) {
  BOOL on = TRUE;
  if (FAILED(DwmSetWindowAttribute(wnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &on, sizeof on)))
    DwmSetWindowAttribute(wnd, 19 /* the same before Windows 10 20H1 */, &on, sizeof on);
  COLORREF cap = kBand, text = kText;
  DwmSetWindowAttribute(wnd, 35 /* DWMWA_CAPTION_COLOR, Windows 11 */, &cap, sizeof cap);
  DwmSetWindowAttribute(wnd, 36 /* DWMWA_TEXT_COLOR */, &text, sizeof text);
}

void dark_control(HWND ctl) {
  wchar_t cls[32] = {};
  GetClassNameW(ctl, cls, 32);
  SetWindowTheme(ctl, lstrcmpiW(cls, WC_COMBOBOXW) == 0 ? L"DarkMode_CFD" : L"DarkMode_Explorer", nullptr);
}

void flat_progress(HWND bar) {
  SetWindowTheme(bar, L"", L"");
  SendMessageW(bar, PBM_SETBARCOLOR, 0, LPARAM(kCyan));
  SendMessageW(bar, PBM_SETBKCOLOR, 0, LPARAM(kField));
}

void paint_background(HDC dc, const RECT& client, int band_h, int dpi, const Fonts& f, const wchar_t* title, const wchar_t* note) {
  fill(dc, client, kBg);
  // The crosses, staggered like the game's map grid.
  const int step = px(70, dpi), arm = px(4, dpi), t = std::max(1, px(1, dpi));
  for (int row = 0, y = band_h + step / 2; y < client.bottom; ++row, y += step)
    for (int x = (row & 1) ? step : step / 2; x < client.right; x += step) {
      fill(dc, RECT{x - arm, y, x + arm + t, y + t}, kCross);
      fill(dc, RECT{x, y - arm, x + t, y + arm + t}, kCross);
    }
  RECT band{client.left, client.top, client.right, client.top + band_h};
  fill(dc, band, kBand);
  fill(dc, RECT{band.left, band.bottom - t, band.right, band.bottom}, kBandLine);
  SetBkMode(dc, TRANSPARENT);
  HGDIOBJ old = SelectObject(dc, f.title);
  SetTextColor(dc, kText);
  RECT tr{band.left + px(16, dpi), band.top, band.right / 2 + px(80, dpi), band.bottom - t};
  DrawTextW(dc, title, -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);
  // The note at the right, behind a small marker as in the game's header.
  SelectObject(dc, f.small);
  SetTextColor(dc, kMuted);
  SIZE sz{};
  GetTextExtentPoint32W(dc, note, lstrlenW(note), &sz);
  const int nx = band.right - px(16, dpi) - sz.cx, cy = (band.top + band.bottom) / 2;
  RECT nr{nx, band.top, band.right - px(16, dpi), band.bottom - t};
  DrawTextW(dc, note, -1, &nr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);
  const int m = px(5, dpi), mx = nx - px(10, dpi);
  for (int i = 0; i < m; ++i) fill(dc, RECT{mx - m + i, cy - (m - i), mx - m + i + 1, cy + (m - i)}, kCyan);
  SelectObject(dc, old);
}

void frame_box(HDC dc, RECT r, bool focused) {
  fill(dc, r, kField);
  frame(dc, r, focused ? kCyan : kEdge, 1);
}

void draw_button(const DRAWITEMSTRUCT& di, bool hot, bool big, const Fonts& f, int dpi) {
  HDC dc = di.hDC;
  RECT r = di.rcItem;
  const bool off = di.itemState & ODS_DISABLED, down = di.itemState & ODS_SELECTED, focus = di.itemState & ODS_FOCUS;
  fill(dc, r, kBg);
  RECT face = r;
  if (big) InflateRect(&face, -px(3, dpi), -px(3, dpi));
  fill(dc, face, off ? kBg : down ? kFieldDown : hot ? kFieldHot : kField);
  const COLORREF edge = off ? kEdgeOff : (big || hot || focus) ? kCyan : kEdge;
  frame(dc, face, edge, 1);
  if (big) corner_brackets(dc, r, px(12, dpi), std::max(2, px(2, dpi)), off ? kEdge : kCyan);
  wchar_t text[64] = {};
  GetWindowTextW(di.hwndItem, text, 64);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, off ? kTextOff : big ? kCyan : kText);
  HGDIOBJ old = SelectObject(dc, big ? f.play : f.body);
  if (big) SetTextCharacterExtra(dc, px(6, dpi));
  DrawTextW(dc, text, -1, &face, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
  if (big) SetTextCharacterExtra(dc, 0);
  SelectObject(dc, old);
}

void draw_check(const DRAWITEMSTRUCT& di, bool checked, bool hot, const Fonts& f, int dpi) {
  HDC dc = di.hDC;
  RECT r = di.rcItem;
  const bool off = di.itemState & ODS_DISABLED, focus = di.itemState & ODS_FOCUS;
  fill(dc, r, kBg);
  const int b = px(16, dpi);
  RECT box{r.left, (r.top + r.bottom - b) / 2, r.left + b, (r.top + r.bottom - b) / 2 + b};
  fill(dc, box, off ? kBg : checked ? kCyan : hot ? kFieldHot : kField);
  frame(dc, box, off ? kEdgeOff : (checked || hot || focus) ? kCyan : kEdge, 1);
  if (checked) {
    HPEN tick = CreatePen(PS_SOLID, std::max(2, px(2, dpi)), off ? kEdge : kBg);
    HGDIOBJ op = SelectObject(dc, tick);
    POINT pts[3] = {{box.left + px(4, dpi), box.top + px(8, dpi)}, {box.left + px(7, dpi), box.top + px(11, dpi)}, {box.left + px(12, dpi), box.top + px(4, dpi)}};
    Polyline(dc, pts, 3);
    SelectObject(dc, op);
    DeleteObject(tick);
  }
  wchar_t text[64] = {};
  GetWindowTextW(di.hwndItem, text, 64);
  RECT tr{box.right + px(8, dpi), r.top, r.right, r.bottom};
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, off ? kTextOff : hot ? kText : kLabel);
  HGDIOBJ old = SelectObject(dc, f.body);
  DrawTextW(dc, text, -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);
  SelectObject(dc, old);
}

void track_hover(HWND button) { SetWindowSubclass(button, hover_proc, 1, 0); }
HWND hot_button() { return g_hot; }

}  // namespace theme
