// The game's icon from the player's ICON0.PNG (icon.h). ICON0.PNG is 320x176: the logo, a red V
// behind the title. 32 px and up show the whole logo on black; 16 px (too small for the title)
// only the middle square, the V (as tools/make_icon.ps1 does for development builds).
#include "launcher/icon.h"

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <vector>

namespace {

template <class T>
struct Com {
  T* p = nullptr;
  ~Com() {
    if (p) p->Release();
  }
  T** operator&() { return &p; }
  T* operator->() { return p; }
};

struct Image {
  unsigned w = 0, h = 0;
  std::vector<uint8_t> bgra;  // premultiplied, top-down
};

bool decode_png(const fs::path& png, Image& out, std::string* err) {
  Com<IWICImagingFactory> f;
  Com<IWICBitmapDecoder> dec;
  Com<IWICBitmapFrameDecode> frame;
  Com<IWICFormatConverter> conv;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) ||
      FAILED(f->CreateDecoderFromFilename(png.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
      FAILED(dec->GetFrame(0, &frame)) || FAILED(f->CreateFormatConverter(&conv)) ||
      FAILED(conv->Initialize(frame.p, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
      FAILED(conv->GetSize(&out.w, &out.h)) || out.w == 0 || out.h == 0 || out.w > 4096 || out.h > 4096) {
    *err = "ICON0.PNG could not be read";
    return false;
  }
  out.bgra.resize(size_t(out.w) * out.h * 4);
  if (FAILED(conv->CopyPixels(nullptr, out.w * 4, UINT(out.bgra.size()), out.bgra.data()))) {
    *err = "ICON0.PNG could not be read";
    return false;
  }
  return true;
}

// One square entry: the source rectangle (sx, sy, sw, sh) averaged into (dx, dy, dw, dh) of a
// size x size black canvas. Returns bottom-up BGRA, opaque (what an icon's DIB holds).
std::vector<uint8_t> render(const Image& img, unsigned size) {
  unsigned sx = 0, sy = 0, sw = img.w, sh = img.h, dx = 0, dy = 0, dw = size, dh = size;
  if (size >= 32) {
    dh = std::max(1u, size * img.h / img.w);
    dy = (size - std::min(dh, size)) / 2;
    dh = std::min(dh, size);
  } else {
    sw = sh = std::min(img.w, img.h);
    sx = (img.w - sw) / 2;
    sy = (img.h - sh) / 2;
  }
  std::vector<uint8_t> top(size_t(size) * size * 4, 0);
  for (unsigned y = 0; y < dh; ++y) {
    unsigned y0 = sy + y * sh / dh, y1 = std::max(y0 + 1, sy + (y + 1) * sh / dh);
    for (unsigned x = 0; x < dw; ++x) {
      unsigned x0 = sx + x * sw / dw, x1 = std::max(x0 + 1, sx + (x + 1) * sw / dw);
      uint32_t acc[3] = {0, 0, 0}, n = 0;
      for (unsigned yy = y0; yy < y1 && yy < img.h; ++yy)
        for (unsigned xx = x0; xx < x1 && xx < img.w; ++xx, ++n)
          for (int k = 0; k < 3; ++k) acc[k] += img.bgra[(size_t(yy) * img.w + xx) * 4 + k];  // premultiplied: over black
      uint8_t* p = &top[(size_t(dy + y) * size + dx + x) * 4];
      for (int k = 0; k < 3; ++k) p[k] = uint8_t(n ? acc[k] / n : 0);
    }
  }
  std::vector<uint8_t> out;
  out.reserve(top.size());
  for (unsigned y = size; y-- > 0;)
    for (unsigned x = 0; x < size; ++x) {
      const uint8_t* p = &top[(size_t(y) * size + x) * 4];
      out.insert(out.end(), {p[0], p[1], p[2], 255});
    }
  return out;
}

void put16(std::vector<uint8_t>& o, uint32_t v) { o.insert(o.end(), {uint8_t(v), uint8_t(v >> 8)}); }
void put32(std::vector<uint8_t>& o, uint32_t v) { o.insert(o.end(), {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}); }

}  // namespace

fs::path game_icon_file(const fs::path& data) { return data / "icon" / "game.ico"; }
fs::path game_icon_source(const fs::path& disc) { return disc / "PS3_GAME" / "ICON0.PNG"; }

bool make_game_icon(const fs::path& disc, const fs::path& data, std::string* err) {
  std::error_code ec;
  const fs::path png = game_icon_source(disc), ico = game_icon_file(data);
  if (disc.empty() || !fs::is_regular_file(png, ec)) {
    fs::remove(ico, ec);  // no picture: the neutral icon
    return true;
  }
  const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  Image img;
  const bool ok = decode_png(png, img, err);
  if (SUCCEEDED(co)) CoUninitialize();
  if (!ok) return false;
  // ICO: header, one 16-byte directory entry per size, then each entry as a 32-bit DIB (BITMAPINFOHEADER
  // with doubled height, bottom-up BGRA, then the 1-bit AND mask, all opaque).
  const unsigned sizes[] = {16, 32, 48, 256};
  std::vector<std::vector<uint8_t>> entries;
  for (unsigned s : sizes) {
    std::vector<uint8_t> e;
    const uint32_t mask = ((s + 31) / 32) * 4 * s;
    put32(e, 40);
    put32(e, s);
    put32(e, s * 2);
    put16(e, 1);
    put16(e, 32);
    put32(e, 0);
    put32(e, s * s * 4 + mask);
    for (int i = 0; i < 4; ++i) put32(e, 0);
    std::vector<uint8_t> px = render(img, s);
    e.insert(e.end(), px.begin(), px.end());
    e.insert(e.end(), mask, 0);
    entries.push_back(std::move(e));
  }
  std::vector<uint8_t> out;
  put16(out, 0);
  put16(out, 1);
  put16(out, uint32_t(entries.size()));
  uint32_t offset = uint32_t(6 + 16 * entries.size());
  for (size_t i = 0; i < entries.size(); ++i) {
    const uint8_t b = sizes[i] >= 256 ? 0 : uint8_t(sizes[i]);
    out.insert(out.end(), {b, b, 0, 0});
    put16(out, 1);
    put16(out, 32);
    put32(out, uint32_t(entries[i].size()));
    put32(out, offset);
    offset += uint32_t(entries[i].size());
  }
  for (const auto& e : entries) out.insert(out.end(), e.begin(), e.end());
  {  // the same icon: left as it is (a new file would relink the game)
    std::ifstream f(ico, std::ios::binary);
    std::vector<uint8_t> have((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (have == out) return true;
  }
  fs::create_directories(ico.parent_path(), ec);
  const fs::path tmp = ico.wstring() + L".tmp";
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
    if (!f) {
      *err = "The icon could not be written to the icon folder";
      return false;
    }
  }
  fs::rename(tmp, ico, ec);
  if (ec) {
    *err = "The icon could not be written to the icon folder";
    return false;
  }
  return true;
}
