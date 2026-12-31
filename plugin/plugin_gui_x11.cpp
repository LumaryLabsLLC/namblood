// The plugin's window on Linux: an X11 window inside the DAW's, drawn in memory. It talks to the X
// server through XCB, where the DAW closing the window first is an answer to ignore: Xlib would end
// the whole process.
#include "plugin_gui.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <png.h>
#include <xcb/xcb.h>

namespace
{
// ---------------------------------------------------------------------------
// Fonts: the desktop's own, found through fontconfig. A character the first does not have is
// looked for in another.

class Fonts
{
public:
  Fonts() { FT_Init_FreeType(&ft_); }
  ~Fonts()
  {
    for (FT_Face f : faces_)
      FT_Done_Face(f);
    FT_Done_FreeType(ft_);
  }
  Fonts(const Fonts&) = delete;

  FT_Face face(bool bold, uint32_t ch)
  {
    std::vector<FT_Face>& list = by_weight_[bold ? 1 : 0];
    if (list.empty())
      if (FT_Face f = open(bold, 0))
        list.push_back(f);
    for (FT_Face f : list)
      if (FT_Get_Char_Index(f, ch) != 0)
        return f;
    if (!list.empty() && ch > 0x7F && !asked_[{bold, ch}])
    {
      asked_[{bold, ch}] = true;
      if (FT_Face f = open(bold, ch))
      {
        list.push_back(f);
        if (FT_Get_Char_Index(f, ch) != 0)
          return f;
      }
    }
    return list.empty() ? nullptr : list.front();
  }

private:
  FT_Face open(bool bold, uint32_t ch)
  {
    FcPattern* want = FcNameParse(reinterpret_cast<const FcChar8*>("sans"));
    if (want == nullptr)
      return nullptr;
    FcPatternAddInteger(want, FC_WEIGHT, bold ? FC_WEIGHT_SEMIBOLD : FC_WEIGHT_REGULAR);
    if (ch != 0)
    {
      FcCharSet* set = FcCharSetCreate();
      FcCharSetAddChar(set, ch);
      FcPatternAddCharSet(want, FC_CHARSET, set);
      FcCharSetDestroy(set);
    }
    FcConfigSubstitute(nullptr, want, FcMatchPattern);
    FcDefaultSubstitute(want);
    FcResult result = FcResultNoMatch;
    FcPattern* found = FcFontMatch(nullptr, want, &result);
    FT_Face f = nullptr;
    if (found != nullptr)
    {
      FcChar8* file = nullptr;
      int index = 0;
      if (FcPatternGetString(found, FC_FILE, 0, &file) == FcResultMatch)
      {
        FcPatternGetInteger(found, FC_INDEX, 0, &index);
        if (FT_New_Face(ft_, reinterpret_cast<const char*>(file), index, &f) == 0)
          faces_.push_back(f);
        else
          f = nullptr;
      }
      FcPatternDestroy(found);
    }
    FcPatternDestroy(want);
    return f;
  }

  FT_Library ft_ = nullptr;
  std::vector<FT_Face> faces_;
  std::vector<FT_Face> by_weight_[2];
  std::map<std::pair<bool, uint32_t>, bool> asked_;
};

std::vector<uint32_t> characters(const std::string& s)
{
  std::vector<uint32_t> out;
  for (size_t i = 0; i < s.size();)
  {
    const auto c = static_cast<unsigned char>(s[i]);
    const int more = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
    uint32_t ch = more == 0 ? c : c & (0x3Fu >> more);
    for (int k = 1; k <= more; ++k)
      ch = (ch << 6) | (i + size_t(k) < s.size() ? static_cast<unsigned char>(s[i + size_t(k)]) & 0x3Fu : 0);
    out.push_back(ch);
    i += size_t(more) + 1;
  }
  return out;
}

struct Picture
{
  int w = 0, h = 0;
  std::vector<uint8_t> rgba; // premultiplied
};

Picture read_png(const std::string& path)
{
  Picture pic;
  png_image img{};
  img.version = PNG_IMAGE_VERSION;
  if (path.empty() || !png_image_begin_read_from_file(&img, path.c_str()))
    return pic;
  img.format = PNG_FORMAT_RGBA;
  pic.rgba.resize(PNG_IMAGE_SIZE(img));
  if (png_image_finish_read(&img, nullptr, pic.rgba.data(), 0, nullptr))
  {
    pic.w = int(img.width);
    pic.h = int(img.height);
    for (size_t i = 0; i < pic.rgba.size(); i += 4)
      for (size_t c = 0; c < 3; ++c)
        pic.rgba[i + c] = uint8_t(pic.rgba[i + c] * pic.rgba[i + 3] / 255);
  }
  png_image_free(&img);
  return pic;
}

// ---------------------------------------------------------------------------
// Drawing into memory, 0xRRGGBB pixels

struct Canvas : namb_gui::Painter
{
  int w, h;
  double scale;
  Fonts& fonts;
  const Picture& picture;
  std::vector<uint32_t> px;

  Canvas(int width, int height, double s, Fonts& f, const Picture& pic)
  : w(width)
  , h(height)
  , scale(s)
  , fonts(f)
  , picture(pic)
  , px(size_t(width) * size_t(height))
  {
  }

  void blend(int x, int y, int color, double a)
  {
    if (x < 0 || y < 0 || x >= w || y >= h || a <= 0)
      return;
    uint32_t& d = px[size_t(y) * size_t(w) + size_t(x)];
    uint32_t out = 0;
    for (int shift = 0; shift < 24; shift += 8)
    {
      const double was = (d >> shift) & 255, is = (color >> shift) & 255;
      out |= uint32_t(std::lround(was + (is - was) * std::min(a, 1.0))) << shift;
    }
    d = out;
  }

  void fill(int color) override { std::fill(px.begin(), px.end(), uint32_t(color)); }

  void round(double x, double y, double rw, double rh, double r, int color) override
  {
    x *= scale, y *= scale, rw *= scale, rh *= scale, r *= scale;
    const double cx = x + rw / 2, cy = y + rh / 2;
    for (int py = int(y) - 1; py <= int(y + rh) + 1; ++py)
      for (int pxx = int(x) - 1; pxx <= int(x + rw) + 1; ++pxx)
      {
        // How far the pixel is outside the shape's edge.
        const double qx = std::fabs(pxx + 0.5 - cx) - rw / 2 + r, qy = std::fabs(py + 0.5 - cy) - rh / 2 + r;
        const double out = std::hypot(std::max(qx, 0.0), std::max(qy, 0.0)) + std::min(std::max(qx, qy), 0.0) - r;
        blend(pxx, py, color, std::clamp(0.5 - out, 0.0, 1.0));
      }
  }

  void icon(double x, double y, double iw, double ih) override
  {
    if (picture.w == 0)
      return;
    const int x0 = int(std::lround(x * scale)), y0 = int(std::lround(y * scale));
    const int dw = int(std::lround(iw * scale)), dh = int(std::lround(ih * scale));
    for (int j = 0; j < dh; ++j)
      for (int i = 0; i < dw; ++i)
      {
        // The mean of the picture's pixels under this one.
        const int u0 = i * picture.w / dw, u1 = std::max(u0 + 1, (i + 1) * picture.w / dw);
        const int v0 = j * picture.h / dh, v1 = std::max(v0 + 1, (j + 1) * picture.h / dh);
        double sum[4] = {};
        for (int v = v0; v < v1; ++v)
          for (int u = u0; u < u1; ++u)
            for (int c = 0; c < 4; ++c)
              sum[c] += picture.rgba[(size_t(v) * size_t(picture.w) + size_t(u)) * 4 + size_t(c)];
        const int X = x0 + i, Y = y0 + j;
        if (X < 0 || Y < 0 || X >= w || Y >= h)
          continue;
        const double n = (u1 - u0) * (v1 - v0), a = sum[3] / n / 255.0;
        uint32_t& d = px[size_t(Y) * size_t(w) + size_t(X)];
        uint32_t out = 0;
        for (int c = 0; c < 3; ++c)
        {
          const int shift = 16 - 8 * c;
          out |= uint32_t(std::clamp(std::lround(sum[c] / n + ((d >> shift) & 255) * (1.0 - a)), 0L, 255L)) << shift;
        }
        d = out;
      }
  }

  double width_of(uint32_t ch, bool bold, double size)
  {
    FT_Face f = fonts.face(bold, ch);
    if (f == nullptr)
      return 0;
    FT_Set_Char_Size(f, 0, FT_F26Dot6(size * scale * 64), 72, 72);
    return FT_Load_Char(f, ch, FT_LOAD_TARGET_LIGHT) == 0 ? f->glyph->advance.x / 64.0 : 0;
  }

  void text(double x, double y, double tw, double th, double size, bool bold, bool centered, int color, const std::string& s) override
  {
    std::vector<uint32_t> line = characters(s);
    double total = 0;
    for (const uint32_t ch : line)
      total += width_of(ch, bold, size);
    if (total > tw * scale)
    {
      const double dots = width_of(0x2026, bold, size);
      while (!line.empty() && total + dots > tw * scale)
      {
        total -= width_of(line.back(), bold, size);
        line.pop_back();
      }
      line.push_back(0x2026);
      total += dots;
    }
    double at = x * scale + (centered ? (tw * scale - total) / 2 : 0);
    // Capitals sit in the middle of the line.
    const int base = int(std::lround((y + th / 2 + size * 0.36) * scale));
    for (const uint32_t ch : line)
    {
      FT_Face f = fonts.face(bold, ch);
      if (f == nullptr)
        return;
      FT_Set_Char_Size(f, 0, FT_F26Dot6(size * scale * 64), 72, 72);
      if (FT_Load_Char(f, ch, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT) != 0)
        continue;
      const FT_GlyphSlot g = f->glyph;
      if (g->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY)
        for (int j = 0; j < int(g->bitmap.rows); ++j)
          for (int i = 0; i < int(g->bitmap.width); ++i)
            blend(int(std::lround(at)) + g->bitmap_left + i, base - g->bitmap_top + j, color, g->bitmap.buffer[j * g->bitmap.pitch + i] / 255.0);
      at += g->advance.x / 64.0;
    }
  }
};

// ---------------------------------------------------------------------------
// The window

struct Free
{
  void operator()(void* p) const { std::free(p); }
};
template <class T> using Reply = std::unique_ptr<T, Free>;

struct Gui
{
  void* plugin;
  namb_gui::Panel panel;
  Fonts fonts;
  Picture picture;
  xcb_connection_t* x = nullptr;
  xcb_screen_t* screen = nullptr;
  xcb_window_t wnd = 0;
  xcb_gcontext_t gc = 0;
  int shift[3] = {16, 8, 0}; // where red, green and blue go in a pixel
  double scale = 1.0;
  bool dirty = true;
  std::chrono::steady_clock::time_point next{};

  explicit Gui(void* p)
  : plugin(p)
  , panel(p)
  {
  }
  int w() const { return int(std::lround(NAMB_PLUGIN_GUI_W * scale)); }
  int h() const { return int(std::lround(NAMB_PLUGIN_GUI_H * scale)); }

  // How much larger the desktop asks for things to be (Xft.dpi).
  double desktop_scale()
  {
    const auto cookie = xcb_get_property(x, 0, screen->root, XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 0, 65536);
    const Reply<xcb_get_property_reply_t> r(xcb_get_property_reply(x, cookie, nullptr));
    if (!r)
      return 1.0;
    const std::string all(static_cast<const char*>(xcb_get_property_value(r.get())), size_t(xcb_get_property_value_length(r.get())));
    const size_t at = all.find("Xft.dpi:");
    const double dpi = at == std::string::npos ? 96.0 : std::atof(all.c_str() + at + 8);
    return dpi > 48.0 ? std::clamp(dpi / 96.0, 1.0, 4.0) : 1.0;
  }

  bool open()
  {
    int number = 0;
    x = xcb_connect(nullptr, &number);
    if (xcb_connection_has_error(x))
      return false;
    auto it = xcb_setup_roots_iterator(xcb_get_setup(x));
    for (; number > 0 && it.rem > 1; --number)
      xcb_screen_next(&it);
    screen = it.data;
    for (auto d = xcb_screen_allowed_depths_iterator(screen); d.rem; xcb_depth_next(&d))
      for (auto v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v))
        if (v.data->visual_id == screen->root_visual)
        {
          const uint32_t masks[3] = {v.data->red_mask, v.data->green_mask, v.data->blue_mask};
          for (int c = 0; c < 3; ++c)
            for (shift[c] = 0; shift[c] < 24 && !((masks[c] >> shift[c]) & 1u);)
              ++shift[c];
        }
    scale = desktop_scale();
    wnd = xcb_generate_id(x);
    const uint32_t values[] = {0x121216, 0,
                               XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION |
                                   XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(x, XCB_COPY_FROM_PARENT, wnd, screen->root, 0, 0, uint16_t(w()), uint16_t(h()), 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                      XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK, values);
    gc = xcb_generate_id(x);
    xcb_create_gc(x, gc, wnd, 0, nullptr);
    // DAWs that follow the XEmbed rules look for this: version 0, shown.
    const auto atom_cookie = xcb_intern_atom(x, 0, 12, "_XEMBED_INFO");
    if (const Reply<xcb_intern_atom_reply_t> atom(xcb_intern_atom_reply(x, atom_cookie, nullptr)); atom)
    {
      const uint32_t info[2] = {0, 1};
      xcb_change_property(x, XCB_PROP_MODE_REPLACE, wnd, atom->atom, atom->atom, 32, 2, info);
    }
    xcb_flush(x);
    return true;
  }

  void draw()
  {
    if (wnd == 0)
      return;
    Canvas c(w(), h(), scale, fonts, picture);
    panel.paint(c);
    for (uint32_t& p : c.px)
      p = (((p >> 16) & 255) << shift[0]) | (((p >> 8) & 255) << shift[1]) | ((p & 255) << shift[2]);
    // In strips, as a request to the server may only be so large.
    const int rows = std::max(1, 200000 / (c.w * 4));
    for (int y = 0; y < c.h; y += rows)
    {
      const int n = std::min(rows, c.h - y);
      xcb_put_image(x, XCB_IMAGE_FORMAT_Z_PIXMAP, wnd, gc, uint16_t(c.w), uint16_t(n), 0, int16_t(y), 0, screen->root_depth, uint32_t(c.w * n * 4),
                    reinterpret_cast<const uint8_t*>(c.px.data() + size_t(y) * size_t(c.w)));
    }
    dirty = false;
  }

  void events()
  {
    while (xcb_generic_event_t* got = xcb_poll_for_event(x))
    {
      const Reply<xcb_generic_event_t> e(got);
      switch (e->response_type & 0x7F)
      {
        case XCB_EXPOSE: dirty = true; break;
        case XCB_MOTION_NOTIFY:
        {
          const auto* m = reinterpret_cast<const xcb_motion_notify_event_t*>(got);
          dirty = panel.move(m->event_x / scale, m->event_y / scale) || dirty;
          break;
        }
        case XCB_LEAVE_NOTIFY: dirty = panel.move(-1, -1) || dirty; break;
        case XCB_BUTTON_PRESS:
        case XCB_BUTTON_RELEASE:
        {
          const auto* b = reinterpret_cast<const xcb_button_press_event_t*>(got);
          if (b->detail != 1)
            break;
          const double bx = b->event_x / scale, by = b->event_y / scale;
          const bool changed = (e->response_type & 0x7F) == XCB_BUTTON_PRESS ? panel.press(bx, by) : panel.release(bx, by);
          dirty = changed || dirty;
          break;
        }
        case XCB_DESTROY_NOTIFY: wnd = 0; break; // the DAW's window went, and this one with it
        default: break;
      }
    }
    if (dirty)
      draw();
    xcb_flush(x);
  }
};
} // namespace

void* namb_plugin_gui_create(void* plugin)
{
  auto* gui = new Gui(plugin);
  if (!gui->open())
  {
    namb_plugin_gui_destroy(gui);
    return nullptr;
  }
  gui->picture = read_png(namb_gui::resource("NAMBlood-icon.png"));
  return gui;
}

bool namb_plugin_gui_attach(void* g, void* parent)
{
  auto* gui = static_cast<Gui*>(g);
  if (gui->wnd == 0)
    return false;
  xcb_reparent_window(gui->x, gui->wnd, xcb_window_t(reinterpret_cast<uintptr_t>(parent)), 0, 0);
  xcb_map_window(gui->x, gui->wnd);
  gui->dirty = true;
  xcb_flush(gui->x);
  return true;
}

void namb_plugin_gui_refresh(void* g)
{
  auto* gui = static_cast<Gui*>(g);
  gui->dirty = gui->panel.refresh() || gui->dirty;
  gui->events();
}

int namb_plugin_gui_fd(void* g) { return xcb_get_file_descriptor(static_cast<Gui*>(g)->x); }

void namb_plugin_gui_tick(void* g)
{
  auto* gui = static_cast<Gui*>(g);
  gui->events();
  const auto now = std::chrono::steady_clock::now();
  if (now < gui->next)
    return;
  gui->next = now + std::chrono::milliseconds(250);
  namb_plugin_work(gui->plugin);
  namb_plugin_gui_refresh(gui);
}

bool namb_plugin_gui_scale(void* g, double scale)
{
  auto* gui = static_cast<Gui*>(g);
  gui->scale = std::clamp(scale, 0.5, 8.0);
  if (gui->wnd)
  {
    const uint32_t size[] = {uint32_t(gui->w()), uint32_t(gui->h())};
    xcb_configure_window(gui->x, gui->wnd, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
    gui->dirty = true;
    xcb_flush(gui->x);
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
  if (gui->x)
  {
    if (gui->wnd)
      xcb_destroy_window(gui->x, gui->wnd);
    xcb_disconnect(gui->x);
  }
  delete gui;
}
