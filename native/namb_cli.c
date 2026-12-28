// namb_cli: exercise the engine without the UI.
//   namb_cli MODEL.nam IN.wav OUT.wav [IR.wav]   render a file through the rig
//   namb_cli --devices                           list audio devices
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
  if (argc < 4) {
    fprintf(stderr, "usage: namb_cli MODEL.nam IN.wav OUT.wav [IR.wav]\n       namb_cli --devices\n");
    return 2;
  }
  if (namb_load_model(s(argv[1]), strlen(argv[1])) != 0) return fail();
  uint8_t info[2048];
  uint64_t n = namb_model_info(info, sizeof info);
  printf("%.*s", (int)n, info);
  if (argc > 4 && namb_load_ir(s(argv[4]), strlen(argv[4])) != 0) return fail();
  if (namb_render_file(s(argv[2]), strlen(argv[2]), s(argv[3]), strlen(argv[3])) != 0) return fail();
  printf("wrote %s\n", argv[3]);
  namb_shutdown();
  return 0;
}
