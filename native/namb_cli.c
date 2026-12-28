// namb_cli: exercise the engine without the UI.
//   namb_cli IN.wav OUT.wav BLOCK...           render a file through a chain of .nam/.wav blocks
//   namb_cli --preset PRESET IN.wav OUT.wav     render through a .nbpreset or .t3kpreset
//   namb_cli --t3k-presets                      list TONE3000 plugin presets on this Mac
//   namb_cli --devices                          list audio devices
#include <stdio.h>
#include <string.h>
#include "namb.h"

static const uint8_t* s(const char* p) { return (const uint8_t*)p; }

static int fail(void) {
  uint8_t buf[512];
  uint64_t n = namb_last_error(buf, sizeof buf);
  fprintf(stderr, "error: %.*s\n", (int)(n < sizeof buf ? n : sizeof buf), buf);
  return 1;
}

int main(int argc, char** argv) {
  if (namb_init() != 0) return fail();
  if (argc == 2 && strcmp(argv[1], "--devices") == 0) {
    for (int cap = 1; cap >= 0; --cap) {
      int n = namb_device_count(cap);
      printf("%s (%d):\n", cap ? "inputs" : "outputs", n);
      for (int i = 0; i < n; ++i) {
        uint8_t buf[256];
        uint64_t len = namb_device_name(cap, i, buf, sizeof buf);
        printf("  %d: %.*s\n", i, (int)len, buf);
      }
    }
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--t3k-presets") == 0) {
    static uint8_t list[65536];
    uint64_t n = namb_t3k_presets(list, sizeof list);
    printf("%.*s", (int)(n < sizeof list ? n : sizeof list), list);
    return 0;
  }
  const char *in, *out;
  if (argc == 5 && strcmp(argv[1], "--preset") == 0) {
    if (namb_preset_load(s(argv[2]), strlen(argv[2])) != 0) return fail();
    in = argv[3];
    out = argv[4];
  } else if (argc >= 4) {
    in = argv[1];
    out = argv[2];
    for (int i = 3; i < argc; ++i)
      if (namb_chain_insert(-1, s(argv[i]), strlen(argv[i])) < 0) return fail();
  } else {
    fprintf(stderr, "usage: namb_cli IN.wav OUT.wav BLOCK.nam|BLOCK.wav...\n"
                    "       namb_cli --preset PRESET IN.wav OUT.wav\n"
                    "       namb_cli --t3k-presets | --devices\n");
    return 2;
  }
  for (int i = 0; i < namb_chain_count(); ++i) {
    uint8_t info[4096];
    uint64_t n = namb_block_info(i, info, sizeof info);
    printf("[block %d] in %+.1f dB  out %+.1f dB  mix %.2f  %s\n%.*s", i, namb_block_get(i, NAMB_B_INPUT_DB),
           namb_block_get(i, NAMB_B_OUTPUT_DB), namb_block_get(i, NAMB_B_MIX),
           namb_block_get(i, NAMB_B_ENABLED) > 0.5 ? "on" : "off", (int)(n < sizeof info ? n : sizeof info), info);
  }
  if (namb_render_file(s(in), strlen(in), s(out), strlen(out)) != 0) return fail();
  printf("wrote %s\n", out);
  namb_shutdown();
  return 0;
}
