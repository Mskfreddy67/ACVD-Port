// The launcher's look, after the game's own menus: a deep navy field with a grid of small crosses,
// a header band, light text, cyan for what is selected and orange for hints. Plain GDI, no game
// assets (colours and shapes only).
#pragma once

#include <windows.h>

namespace theme {

constexpr COLORREF kBg = RGB(7, 13, 28);          // the field
constexpr COLORREF kBand = RGB(14, 24, 46);       // the header band
constexpr COLORREF kBandLine = RGB(36, 64, 106);  // the band's lower edge
constexpr COLORREF kCross = RGB(36, 54, 86);      // the grid's crosses
constexpr COLORREF kField = RGB(11, 20, 38);      // edit boxes, lists, buttons
constexpr COLORREF kFieldHot = RGB(17, 36, 56);   // a button under the mouse
constexpr COLORREF kFieldDown = RGB(22, 66, 76);  // a pressed button
constexpr COLORREF kEdge = RGB(44, 68, 102);      // a frame
constexpr COLORREF kEdgeOff = RGB(26, 38, 60);    // a disabled frame
constexpr COLORREF kText = RGB(216, 228, 236);
constexpr COLORREF kLabel = RGB(170, 188, 206);
constexpr COLORREF kMuted = RGB(112, 130, 154);
constexpr COLORREF kTextOff = RGB(62, 78, 102);
constexpr COLORREF kCyan = RGB(110, 230, 220);    // selection, the PLAY button
constexpr COLORREF kOrange = RGB(232, 163, 58);   // hints, warnings
constexpr COLORREF kGood = RGB(108, 214, 160);
constexpr COLORREF kBad = RGB(255, 98, 76);

struct Fonts {
  HFONT body = nullptr, title = nullptr, small = nullptr, play = nullptr;
};

// (Re)creates the fonts for a DPI (Bahnschrift: Windows 10 and later; GDI substitutes elsewhere).
void make_fonts(Fonts& f, UINT dpi);
HBRUSH bg_brush();
HBRUSH field_brush();
// Dark title bar (Windows 10 2004+) and, on Windows 11, the band's colour for the caption.
void dark_caption(HWND wnd);
// Dark scroll bars, combo boxes and lists (the system's own dark theme parts) on a control.
void dark_control(HWND ctl);
// A progress bar drawn flat in the theme's colours.
void flat_progress(HWND bar);
// The background: field, crosses, header band with the title and a right-hand note.
void paint_background(HDC dc, const RECT& client, int band_h, int dpi, const Fonts& f, const wchar_t* title, const wchar_t* note);
// A framed box (edit boxes are drawn borderless inside one).
void frame_box(HDC dc, RECT r, bool focused);
// An owner-drawn button; big: the PLAY button (cyan, corner brackets).
void draw_button(const DRAWITEMSTRUCT& di, bool hot, bool big, const Fonts& f, int dpi);
// An owner-drawn check box: a framed box (cyan with a tick when checked) and its text.
void draw_check(const DRAWITEMSTRUCT& di, bool checked, bool hot, const Fonts& f, int dpi);
// Hover tracking for owner-drawn buttons (comctl32 subclass); the button repaints on enter/leave.
void track_hover(HWND button);
HWND hot_button();

}  // namespace theme
