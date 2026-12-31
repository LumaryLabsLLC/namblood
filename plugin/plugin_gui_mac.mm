// The plugin's window inside the DAW: what the rig is, and a button that opens the NAM Blood
// editor linked to this plugin instance.
#import <Cocoa/Cocoa.h>

#include "nam_blood_clap.h"

#include <string>

namespace
{
NSColor* rgb(int hex, CGFloat a = 1.0)
{
  return [NSColor colorWithSRGBRed:((hex >> 16) & 0xff) / 255.0 green:((hex >> 8) & 0xff) / 255.0 blue:(hex & 0xff) / 255.0 alpha:a];
}

std::string read(uint64_t (*fill)(void*, uint8_t*, size_t), void* plugin)
{
  std::string s(1024, '\0');
  const uint64_t n = fill(plugin, reinterpret_cast<uint8_t*>(s.data()), s.size());
  s.resize(size_t(std::min<uint64_t>(n, s.size())));
  return s;
}

NSTextField* label(NSString* text, CGFloat size, NSFontWeight weight, NSColor* color)
{
  NSTextField* t = [NSTextField labelWithString:text];
  t.font = [NSFont systemFontOfSize:size weight:weight];
  t.textColor = color;
  t.lineBreakMode = NSLineBreakByTruncatingTail;
  return t;
}
} // namespace

@interface NambPluginView : NSView
@property(nonatomic, assign) void* plugin;
@property(nonatomic, strong) NSTextField* rig;
@property(nonatomic, strong) NSTextField* status;
@property(nonatomic, strong) NSView* dot;
@property(nonatomic, strong) NSButton* open;
@property(nonatomic, strong) NSTimer* timer;
@property(nonatomic, assign) BOOL launching;
@end

@implementation NambPluginView

- (BOOL)isFlipped
{
  return YES;
}

- (instancetype)initWithPlugin:(void*)plugin
{
  self = [super initWithFrame:NSMakeRect(0, 0, NAMB_PLUGIN_GUI_W, NAMB_PLUGIN_GUI_H)];
  if (!self)
    return nil;
  _plugin = plugin;
  self.wantsLayer = YES;
  self.layer.backgroundColor = rgb(0x121216).CGColor;

  NSImageView* icon = [[NSImageView alloc] initWithFrame:NSMakeRect(28, 40, 88, 88)];
  NSString* path = [[NSBundle bundleForClass:[NambPluginView class]] pathForResource:@"NAMBlood-icon" ofType:@"png"];
  if (path)
    icon.image = [[NSImage alloc] initWithContentsOfFile:path];
  icon.imageScaling = NSImageScaleProportionallyUpOrDown;
  [self addSubview:icon];

  NSTextField* title = label(namb_plugin_is_synth(plugin) ? @"NAM Blood Synth" : @"NAM Blood", 20, NSFontWeightSemibold, rgb(0xF2F2F5));
  title.frame = NSMakeRect(136, 30, 280, 26);
  [self addSubview:title];

  _rig = label(@"", 12, NSFontWeightRegular, rgb(0xA0A0AA));
  _rig.frame = NSMakeRect(136, 58, 280, 18);
  [self addSubview:_rig];

  _dot = [[NSView alloc] initWithFrame:NSMakeRect(136, 86, 7, 7)];
  _dot.wantsLayer = YES;
  _dot.layer.cornerRadius = 3.5;
  [self addSubview:_dot];

  _status = label(@"", 11, NSFontWeightMedium, rgb(0x8A8A94));
  _status.frame = NSMakeRect(149, 81, 260, 16);
  [self addSubview:_status];

  _open = [NSButton buttonWithTitle:@"Open editor" target:self action:@selector(openEditor:)];
  _open.frame = NSMakeRect(132, 108, 150, 32);
  _open.bezelStyle = NSBezelStyleRounded;
  _open.bezelColor = rgb(0xD92B3A);
  _open.keyEquivalent = @"\r";
  [self addSubview:_open];

  __weak NambPluginView* weak = self;
  _timer = [NSTimer timerWithTimeInterval:0.5 repeats:YES block:^(NSTimer*) { [weak tick]; }];
  [[NSRunLoop mainRunLoop] addTimer:_timer forMode:NSRunLoopCommonModes];
  [self refresh];
  return self;
}

- (void)tick
{
  if (_plugin)
    namb_plugin_work(_plugin);
  [self refresh];
}

- (void)refresh
{
  if (!_plugin)
    return;
  const bool open = namb_plugin_editor_open(_plugin) != 0;
  const std::string name = read(namb_plugin_rig_name, _plugin);
  const int32_t blocks = namb_plugin_block_count(_plugin);
  NSString* rig = [NSString stringWithUTF8String:name.c_str()] ?: @"";
  if (blocks > 0)
    rig = [NSString stringWithFormat:@"%@  ·  %d block%@", rig.length ? rig : @"Rig", blocks, blocks == 1 ? @"" : @"s"];
  _rig.stringValue = rig;
  if (open)
    _launching = NO;
  _dot.layer.backgroundColor = (open ? rgb(0x3DDC84) : rgb(0x55555F)).CGColor;
  if (!_status.stringValue.length || ![_status.stringValue hasPrefix:@"Install"])
    _status.stringValue = open ? @"Editor open" : (_launching ? @"Opening the editor…" : @"Editor closed");
  _open.title = open ? @"Show editor" : @"Open editor";
}

- (void)openEditor:(id)sender
{
  if (namb_plugin_editor_open(_plugin))
  {
    namb_plugin_editor_front(_plugin);
    return;
  }
  NSURL* app = [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:@"org.namblood.app"];
  if (!app)
  {
    _status.stringValue = @"Install NAM Blood.app in Applications to edit this rig.";
    return;
  }
  const std::string link = read(namb_plugin_link_path, _plugin);
  NSWorkspaceOpenConfiguration* cfg = [NSWorkspaceOpenConfiguration configuration];
  cfg.arguments = @[ @"--link", [NSString stringWithUTF8String:link.c_str()] ];
  cfg.createsNewApplicationInstance = YES; // one editor per plugin instance, beside the standalone app
  cfg.activates = YES;
  _launching = YES;
  _status.stringValue = @"Opening the editor…";
  [[NSWorkspace sharedWorkspace] openApplicationAtURL:app configuration:cfg completionHandler:nil];
}

- (void)stop
{
  [_timer invalidate];
  _timer = nil;
  _plugin = nullptr;
}

@end

void* namb_plugin_gui_create(void* plugin)
{
  NambPluginView* v = [[NambPluginView alloc] initWithPlugin:plugin];
  return (__bridge_retained void*)v;
}

bool namb_plugin_gui_attach(void* gui, void* parent_nsview)
{
  NambPluginView* v = (__bridge NambPluginView*)gui;
  NSView* parent = (__bridge NSView*)parent_nsview;
  if (!v || !parent)
    return false;
  [parent addSubview:v];
  return true;
}

void namb_plugin_gui_refresh(void* gui)
{
  if (gui)
    [(__bridge NambPluginView*)gui refresh];
}

void namb_plugin_gui_destroy(void* gui)
{
  if (!gui)
    return;
  NambPluginView* v = (__bridge_transfer NambPluginView*)gui;
  [v stop];
  [v removeFromSuperview];
}
