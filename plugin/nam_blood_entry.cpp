// The exported CLAP entry. clap-wrapper builds the VST3 and AU from the same code.
#include <clap/clap.h>

#include "nam_blood_clap.h"

extern "C" {
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#endif
const CLAP_EXPORT struct clap_plugin_entry clap_entry = {CLAP_VERSION, namb_clap_init, namb_clap_deinit, namb_clap_get_factory};
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
}
