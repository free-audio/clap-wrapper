// The smallest plugin the standalone starts: no gui, no ports, no parameters.

#include <clap/clap.h>

#include <cstring>

namespace
{
const char *const features[]{CLAP_PLUGIN_FEATURE_INSTRUMENT, nullptr};
const clap_plugin_descriptor_t descriptor{
    CLAP_VERSION, "org.free-audio.wm-class-test", "WM_CLASS test", "Free Audio", "", "", "", "1.0", "",
    features};
const clap_plugin_t plugin{&descriptor,
                           nullptr,
                           [](const clap_plugin_t *) { return true; },
                           [](const clap_plugin_t *) {},
                           [](const clap_plugin_t *, double, uint32_t, uint32_t) { return true; },
                           [](const clap_plugin_t *) {},
                           [](const clap_plugin_t *) { return true; },
                           [](const clap_plugin_t *) {},
                           [](const clap_plugin_t *) {},
                           [](const clap_plugin_t *, const clap_process_t *) -> clap_process_status
                           { return CLAP_PROCESS_CONTINUE; },
                           [](const clap_plugin_t *, const char *) -> const void * { return nullptr; },
                           [](const clap_plugin_t *) {}};
const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t *) -> uint32_t { return 1; },
    [](const clap_plugin_factory_t *, uint32_t index) { return index == 0 ? &descriptor : nullptr; },
    [](const clap_plugin_factory_t *, const clap_host_t *, const char *) { return &plugin; }};
}  // namespace

extern const clap_plugin_entry_t clap_entry;
const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return !std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? &factory : nullptr; }};
