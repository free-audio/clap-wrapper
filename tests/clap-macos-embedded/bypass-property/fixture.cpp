#include "observation.h"

#include <clap/clap.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
constexpr clap_id ordinary = 1;

struct Fixture
{
  clap_plugin_t plugin{};
  Trace trace{};
  double value = 0;
};

Fixture *instance;
Fixture &self(const clap_plugin_t *plugin)
{
  return *static_cast<Fixture *>(plugin->plugin_data);
}

void receive(Fixture &fixture, const clap_input_events_t *input)
{
  for (uint32_t i = 0; i < input->size(input); ++i)
  {
    const auto *header = input->get(input, i);
    if (header->space_id != CLAP_CORE_EVENT_SPACE_ID || header->type != CLAP_EVENT_PARAM_VALUE) continue;
    ++fixture.trace.parameterEvents;
    const auto &value = *reinterpret_cast<const clap_event_param_value_t *>(header);
    if (value.param_id == ordinary) fixture.value = value.value;
  }
}

const clap_plugin_params_t params{
    [](const clap_plugin_t *) -> uint32_t { return 1; },
    [](const clap_plugin_t *, uint32_t index, clap_param_info_t *info)
    {
      if (index != 0) return false;
      *info = {};
      info->id = ordinary;
      info->flags = CLAP_PARAM_IS_AUTOMATABLE;
      std::strcpy(info->name, "Ordinary");
      info->max_value = 1;
      return true;
    },
    [](const clap_plugin_t *plugin, clap_id id, double *value)
    {
      if (id != ordinary) return false;
      *value = self(plugin).value;
      return true;
    },
    [](const clap_plugin_t *, clap_id, double value, char *text, uint32_t size)
    {
      const int written = std::snprintf(text, size, "%g", value);
      return written >= 0 && static_cast<uint32_t>(written) < size;
    },
    [](const clap_plugin_t *, clap_id, const char *text, double *value)
    {
      char *end = nullptr;
      *value = std::strtod(text, &end);
      return end != text && *end == '\0';
    },
    [](const clap_plugin_t *plugin, const clap_input_events_t *input, const clap_output_events_t *)
    { receive(self(plugin), input); }};

const clap_plugin_audio_ports_t ports{
    [](const clap_plugin_t *, bool input) -> uint32_t { return input ? 0 : 1; },
    [](const clap_plugin_t *, uint32_t index, bool input, clap_audio_port_info_t *info)
    {
      if (input || index) return false;
      *info = {};
      std::strcpy(info->name, "Stereo");
      info->flags = CLAP_AUDIO_PORT_IS_MAIN;
      info->channel_count = 2;
      info->port_type = CLAP_PORT_STEREO;
      info->in_place_pair = CLAP_INVALID_ID;
      return true;
    }};

const char *const features[]{CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
const clap_plugin_descriptor_t descriptor{
    CLAP_VERSION, "org.example.bypass-unsupported", "Bypass property", "Example", "", "", "", "1.0", "",
    features};
const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t *) -> uint32_t { return 1; },
    [](const clap_plugin_factory_t *, uint32_t index) { return index == 0 ? &descriptor : nullptr; },
    [](const clap_plugin_factory_t *, const clap_host_t *, const char *id) -> const clap_plugin_t *
    {
      if (std::strcmp(id, descriptor.id)) return nullptr;
      auto *fixture = new Fixture;
      fixture->plugin = {
          &descriptor,
          fixture,
          [](const clap_plugin_t *) { return true; },
          [](const clap_plugin_t *plugin)
          {
            instance = nullptr;
            delete &self(plugin);
          },
          [](const clap_plugin_t *, double, uint32_t, uint32_t) { return true; },
          [](const clap_plugin_t *) {},
          [](const clap_plugin_t *) { return true; },
          [](const clap_plugin_t *) {},
          [](const clap_plugin_t *plugin) { ++self(plugin).trace.resets; },
          [](const clap_plugin_t *plugin, const clap_process_t *data) -> clap_process_status
          {
            receive(self(plugin), data->in_events);
            const auto &out = data->audio_outputs[0];
            for (uint32_t channel = 0; channel < out.channel_count; ++channel)
              std::fill_n(out.data32[channel], data->frames_count, 0.F);
            return CLAP_PROCESS_CONTINUE;
          },
          [](const clap_plugin_t *, const char *ext) -> const void *
          {
            if (!std::strcmp(ext, CLAP_EXT_PARAMS)) return &params;
            if (!std::strcmp(ext, CLAP_EXT_AUDIO_PORTS)) return &ports;
            return nullptr;
          },
          [](const clap_plugin_t *) {}};
      instance = fixture;
      return &fixture->plugin;
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? nullptr : &factory; }};

extern "C" CLAP_EXPORT void read_trace(Trace *trace)
{
  *trace = instance->trace;
}
