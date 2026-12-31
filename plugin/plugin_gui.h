// What the plugin's window shows and does on Windows and Linux, apart from how each one draws and
// opens windows (plugin_gui_win.cpp, plugin_gui_x11.cpp). On macOS plugin_gui_mac.mm does it all.
#pragma once

#include "nam_blood_clap.h"

#include <cstdint>
#include <string>

namespace namb_gui
{
// Draws at a scale of 1: the painter scales. Colors are 0xRRGGBB.
struct Painter
{
  virtual ~Painter() = default;
  virtual void fill(int color) = 0;
  virtual void round(double x, double y, double w, double h, double radius, int color) = 0;
  virtual void icon(double x, double y, double w, double h) = 0;
  // One line, in the middle of the height given, cut short where it does not fit.
  virtual void text(double x, double y, double w, double h, double size, bool bold, bool centered, int color, const std::string& s) = 0;
};

class Panel
{
public:
  explicit Panel(void* plugin);
  // Reads what there is to show. True when that changed.
  bool refresh();
  void paint(Painter& p) const;
  // The mouse, at a scale of 1. True when the window needs drawing again.
  bool move(double x, double y);
  bool press(double x, double y);
  bool release(double x, double y);
  bool over() const { return over_; }

private:
  void open_editor();

  void* plugin_;
  std::string title_, rig_, status_;
  bool open_ = false, over_ = false, down_ = false;
};

// A file the plugin ships with, beside it or in its bundle's Resources. Empty when it is not there.
std::string resource(const char* name);

// The plugin instance is gone: forget the editor started for it.
void forget(void* plugin);
} // namespace namb_gui
