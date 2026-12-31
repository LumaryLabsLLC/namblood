// The plugin's window on Windows: a child of the DAW's, drawn with GDI+.
#include "plugin_gui.h"

#include <algorithm>
#include <cmath>
#include <memory>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <objidl.h>
// GDI+'s headers call min and max as if they were their own.
namespace Gdiplus
{
using std::max;
using std::min;
}
#include <gdiplus.h>

#include "../native/namb_paths.h"

namespace
{
using namb_gui::Panel;

std::wstring wide(const std::string& s) { return namb_paths::widen(s); }

Gdiplus::Color argb(int rgb) { return Gdiplus::Color(BYTE(rgb >> 16), BYTE(rgb >> 8), BYTE(rgb)); }

struct GdiPainter : namb_gui::Painter
{
  Gdiplus::Graphics& g;
  Gdiplus::Image* image;

  GdiPainter(Gdiplus::Graphics& graphics, Gdiplus::Image* icon_image, double scale)
  : g(graphics)
  , image(icon_image)
  {
    g.ScaleTransform(float(scale), float(scale));
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
  }

  void fill(int color) override { g.Clear(argb(color)); }

  void round(double x, double y, double w, double h, double r, int color) override
  {
    const float d = float(2 * r), l = float(x), t = float(y), rr = float(x + w), b = float(y + h);
    Gdiplus::GraphicsPath path;
    path.AddArc(l, t, d, d, 180, 90);
    path.AddArc(rr - d, t, d, d, 270, 90);
    path.AddArc(rr - d, b - d, d, d, 0, 90);
    path.AddArc(l, b - d, d, d, 90, 90);
    path.CloseFigure();
    Gdiplus::SolidBrush brush(argb(color));
    g.FillPath(&brush, &path);
  }

  void icon(double x, double y, double w, double h) override
  {
    if (image)
      g.DrawImage(image, Gdiplus::RectF(float(x), float(y), float(w), float(h)));
  }

  void text(double x, double y, double w, double h, double size, bool bold, bool centered, int color, const std::string& s) override
  {
    const Gdiplus::FontFamily semibold(L"Segoe UI Semibold"), regular(L"Segoe UI");
    const bool own = bold && semibold.IsAvailable();
    const Gdiplus::Font font(own ? &semibold : &regular, float(size), bold && !own ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular,
                             Gdiplus::UnitPixel);
    Gdiplus::StringFormat format(Gdiplus::StringFormat::GenericTypographic());
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    format.SetAlignment(centered ? Gdiplus::StringAlignmentCenter : Gdiplus::StringAlignmentNear);
    Gdiplus::SolidBrush brush(argb(color));
    const std::wstring t = wide(s);
    g.DrawString(t.c_str(), int(t.size()), &font, Gdiplus::RectF(float(x), float(y), float(w), float(h)), &format, &brush);
  }
};

struct Gui
{
  void* plugin = nullptr;
  Panel panel;
  HWND wnd = nullptr;
  double scale = 1.0;
  std::unique_ptr<Gdiplus::Image> icon;
  bool tracking = false; // told when the mouse leaves

  explicit Gui(void* p)
  : plugin(p)
  , panel(p)
  {
  }
  int w() const { return int(std::lround(NAMB_PLUGIN_GUI_W * scale)); }
  int h() const { return int(std::lround(NAMB_PLUGIN_GUI_H * scale)); }
  void redraw()
  {
    if (wnd)
      ::InvalidateRect(wnd, nullptr, FALSE);
  }
};

// Shared by the open windows: gone with the last, as the DAW may unload the plugin then.
int open_count = 0;
ULONG_PTR gdiplus = 0;
ATOM window_class = 0;
wchar_t class_name[64] = {};
int anchor = 0;

HINSTANCE instance()
{
  HMODULE mod = nullptr;
  ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&anchor), &mod);
  return mod;
}

void paint(Gui& gui)
{
  PAINTSTRUCT ps;
  HDC dc = ::BeginPaint(gui.wnd, &ps);
  {
    Gdiplus::Bitmap page(gui.w(), gui.h(), PixelFormat32bppPARGB);
    {
      Gdiplus::Graphics g(&page);
      GdiPainter p(g, gui.icon.get(), gui.scale);
      gui.panel.paint(p);
    }
    Gdiplus::Graphics screen(dc);
    screen.DrawImage(&page, 0, 0, gui.w(), gui.h());
  }
  ::EndPaint(gui.wnd, &ps);
}

LRESULT CALLBACK window_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
  auto* gui = reinterpret_cast<Gui*>(::GetWindowLongPtrW(wnd, GWLP_USERDATA));
  if (gui == nullptr)
    return ::DefWindowProcW(wnd, msg, wp, lp);
  const double x = GET_X_LPARAM(lp) / gui->scale, y = GET_Y_LPARAM(lp) / gui->scale;
  switch (msg)
  {
    case WM_PAINT: paint(*gui); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_TIMER:
      namb_plugin_work(gui->plugin);
      if (gui->panel.refresh())
        gui->redraw();
      return 0;
    case WM_MOUSEMOVE:
      if (!gui->tracking)
      {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, wnd, 0};
        gui->tracking = ::TrackMouseEvent(&t) != 0;
      }
      if (gui->panel.move(x, y))
        gui->redraw();
      return 0;
    case WM_MOUSELEAVE:
      gui->tracking = false;
      if (gui->panel.move(-1, -1))
        gui->redraw();
      return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
      ::SetCapture(wnd);
      if (gui->panel.press(x, y))
        gui->redraw();
      return 0;
    case WM_LBUTTONUP:
      ::ReleaseCapture();
      if (gui->panel.release(x, y))
        gui->redraw();
      return 0;
    case WM_SETCURSOR:
      // IDC_HAND or IDC_ARROW (those names are narrow or wide with UNICODE).
      ::SetCursor(::LoadCursorW(nullptr, MAKEINTRESOURCEW(gui->panel.over() ? 32649 : 32512)));
      return TRUE;
    case WM_NCDESTROY: // the DAW's window went, and this one with it
      ::SetWindowLongPtrW(wnd, GWLP_USERDATA, 0);
      gui->wnd = nullptr;
      break;
  }
  return ::DefWindowProcW(wnd, msg, wp, lp);
}
} // namespace

void* namb_plugin_gui_create(void* plugin)
{
  if (open_count++ == 0)
  {
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&gdiplus, &input, nullptr);
    ::swprintf_s(class_name, L"NAMBloodPlugin%p", static_cast<void*>(&anchor)); // the CLAP and the VST3 can share a process
    WNDCLASSEXW c{};
    c.cbSize = sizeof(c);
    c.style = CS_DBLCLKS;
    c.lpfnWndProc = window_proc;
    c.hInstance = instance();
    c.lpszClassName = class_name;
    window_class = ::RegisterClassExW(&c);
  }
  auto* gui = new Gui(plugin);
  gui->scale = std::clamp(::GetDpiForSystem() / 96.0, 1.0, 4.0); // until the DAW says
  if (const std::string path = namb_gui::resource("NAMBlood-icon.png"); !path.empty())
    gui->icon.reset(Gdiplus::Image::FromFile(wide(path).c_str()));
  return gui;
}

bool namb_plugin_gui_attach(void* g, void* parent)
{
  auto* gui = static_cast<Gui*>(g);
  HWND to = static_cast<HWND>(parent);
  if (gui->wnd)
    return ::SetParent(gui->wnd, to) != nullptr;
  gui->wnd = ::CreateWindowExW(0, class_name, L"NAM Blood", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, gui->w(), gui->h(), to, nullptr, instance(), nullptr);
  if (!gui->wnd)
    return false;
  ::SetWindowLongPtrW(gui->wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(gui));
  ::SetTimer(gui->wnd, 1, 250, nullptr);
  ::ShowWindow(gui->wnd, SW_SHOWNA);
  return true;
}

void namb_plugin_gui_refresh(void* g)
{
  auto* gui = static_cast<Gui*>(g);
  if (gui->panel.refresh())
    gui->redraw();
}

bool namb_plugin_gui_scale(void* g, double scale)
{
  auto* gui = static_cast<Gui*>(g);
  gui->scale = std::clamp(scale, 0.5, 8.0);
  if (gui->wnd)
  {
    ::SetWindowPos(gui->wnd, nullptr, 0, 0, gui->w(), gui->h(), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    gui->redraw();
  }
  return true;
}

void namb_plugin_gui_size(void* g, uint32_t* w, uint32_t* h)
{
  auto* gui = static_cast<Gui*>(g);
  *w = uint32_t(gui->w());
  *h = uint32_t(gui->h());
}

void namb_plugin_gui_destroy(void* g)
{
  auto* gui = static_cast<Gui*>(g);
  if (gui->wnd)
    ::DestroyWindow(gui->wnd);
  delete gui;
  if (--open_count == 0)
  {
    ::UnregisterClassW(class_name, instance());
    Gdiplus::GdiplusShutdown(gdiplus);
  }
}
