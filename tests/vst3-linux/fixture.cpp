// The plugin the checks load: silent, with a gui that has no window, a timer and an fd
// callback. It does nothing by itself and hands every call to the check. \see fixture.h

#include "fixture.h"

#include <algorithm>
#include <cstring>

namespace
{
Fixture fixture;

void gui(const char *call)
{
  if (fixture.onGui) fixture.onGui(call);
}

const clap_plugin_gui_t guiExt{[](const clap_plugin_t *, const char *api, bool floating)
                               {
                                 gui("is_api_supported");
                                 return !floating && !std::strcmp(api, CLAP_WINDOW_API_X11);
                               },
                               [](const clap_plugin_t *, const char **, bool *) { return false; },
                               [](const clap_plugin_t *, const char *, bool)
                               {
                                 gui("create");
                                 return true;
                               },
                               [](const clap_plugin_t *) { gui("destroy"); },
                               [](const clap_plugin_t *, double)
                               {
                                 gui("set_scale");
                                 return true;
                               },
                               [](const clap_plugin_t *, uint32_t *width, uint32_t *height)
                               {
                                 gui("get_size");
                                 *width = fixture.width;
                                 *height = fixture.height;
                                 return true;
                               },
                               [](const clap_plugin_t *)
                               {
                                 gui("can_resize");
                                 return true;
                               },
                               [](const clap_plugin_t *, clap_gui_resize_hints_t *) { return false; },
                               [](const clap_plugin_t *, uint32_t *, uint32_t *)
                               {
                                 gui("adjust_size");
                                 return true;
                               },
                               [](const clap_plugin_t *, uint32_t width, uint32_t height)
                               {
                                 gui("set_size");
                                 fixture.width = width;
                                 fixture.height = height;
                                 return true;
                               },
                               [](const clap_plugin_t *, const clap_window_t *)
                               {
                                 gui("set_parent");
                                 return true;
                               },
                               [](const clap_plugin_t *, const clap_window_t *) { return false; },
                               [](const clap_plugin_t *, const char *) {},
                               [](const clap_plugin_t *)
                               {
                                 gui("show");
                                 return true;
                               },
                               [](const clap_plugin_t *)
                               {
                                 gui("hide");
                                 return true;
                               }};

const clap_plugin_timer_support_t timerExt{[](const clap_plugin_t *, clap_id id)
                                           {
                                             if (fixture.onTimer) fixture.onTimer(id);
                                           }};

const clap_plugin_posix_fd_support_t fdExt{[](const clap_plugin_t *, int fd, clap_posix_fd_flags_t flags)
                                           {
                                             if (fixture.onFd) fixture.onFd(fd, flags);
                                           }};

const clap_plugin_audio_ports_t audioPortsExt{
    [](const clap_plugin_t *, bool input) -> uint32_t { return input ? 0 : 1; },
    [](const clap_plugin_t *, uint32_t index, bool input, clap_audio_port_info_t *info)
    {
      if (input || index != 0) return false;
      *info = {};
      std::strcpy(info->name, "Out");
      info->flags = CLAP_AUDIO_PORT_IS_MAIN;
      info->channel_count = 2;
      info->port_type = CLAP_PORT_STEREO;
      info->in_place_pair = CLAP_INVALID_ID;
      return true;
    }};

const void *getExtension(const clap_plugin_t *, const char *id)
{
  if (!std::strcmp(id, CLAP_EXT_GUI)) return &guiExt;
  if (!std::strcmp(id, CLAP_EXT_TIMER_SUPPORT)) return &timerExt;
  if (!std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT)) return &fdExt;
  if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audioPortsExt;
  return nullptr;
}

clap_process_status process(const clap_plugin_t *, const clap_process_t *data)
{
  for (uint32_t c = 0; c < data->audio_outputs[0].channel_count; ++c)
    std::fill_n(data->audio_outputs[0].data32[c], data->frames_count, 0.f);
  return CLAP_PROCESS_CONTINUE;
}

const char *const features[]{CLAP_PLUGIN_FEATURE_INSTRUMENT, nullptr};
const clap_plugin_descriptor_t descriptor{CLAP_VERSION,
                                          "org.free-audio.vst3-linux-fixture",
                                          "VST3 Linux fixture",
                                          "Free Audio",
                                          "",
                                          "",
                                          "",
                                          "1.0",
                                          "",
                                          features};

const clap_plugin_t plugin{&descriptor,
                           nullptr,
                           [](const clap_plugin_t *) { return fixture.alive = true; },
                           [](const clap_plugin_t *) { fixture.alive = false; },
                           [](const clap_plugin_t *, double, uint32_t, uint32_t) { return true; },
                           [](const clap_plugin_t *) {},
                           [](const clap_plugin_t *) { return true; },
                           [](const clap_plugin_t *) {},
                           [](const clap_plugin_t *) {},
                           process,
                           getExtension,
                           [](const clap_plugin_t *) {}};

const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t *) -> uint32_t { return 1; },
    [](const clap_plugin_factory_t *, uint32_t index) { return index == 0 ? &descriptor : nullptr; },
    [](const clap_plugin_factory_t *, const clap_host_t *host, const char *id) -> const clap_plugin_t *
    {
      if (std::strcmp(id, descriptor.id) != 0) return nullptr;
      fixture.host = host;
      return &plugin;
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return !std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? &factory : nullptr; }};

extern "C" CLAP_EXPORT Fixture *vst3_linux_fixture()
{
  return &fixture;
}
