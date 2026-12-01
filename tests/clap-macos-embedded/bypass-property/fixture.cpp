#include "observation.h"

#include <clap/clap.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>

namespace
{
constexpr clap_id ordinary = 1, bypass = 2;

struct Fixture
{
  clap_plugin_t plugin{};
  const clap_host_t *host;
  Trace trace{};
  bool active = false;
  bool editRequested = false;
};

Fixture *instance;
Fixture &self(const clap_plugin_t *plugin)
{
  return *static_cast<Fixture *>(plugin->plugin_data);
}

void receive(Fixture &fixture, const clap_input_events_t *input, bool inFlush)
{
  fixture.trace.inputEvents += input->size(input);
  for (uint32_t i = 0; i < input->size(input); ++i)
  {
    const auto *header = input->get(input, i);
    if (header->space_id != CLAP_CORE_EVENT_SPACE_ID || header->type != CLAP_EVENT_PARAM_VALUE) continue;
    const auto &value = *reinterpret_cast<const clap_event_param_value_t *>(header);
    if (value.param_id == ordinary) fixture.trace.ordinaryValue = value.value;
    if (FIXTURE_HAS_BYPASS && value.param_id == bypass)
    {
      ++fixture.trace.bypassEvents;
      if (inFlush && !fixture.active) ++fixture.trace.inactiveBypassEvents;
      fixture.trace.bypassValue = value.value;
    }
  }
}

const clap_plugin_params_t params{
    [](const clap_plugin_t *) -> uint32_t { return FIXTURE_HAS_BYPASS ? 2 : 1; },
    [](const clap_plugin_t *, uint32_t index, clap_param_info_t *info)
    {
      if (index >= (FIXTURE_HAS_BYPASS ? 2U : 1U)) return false;
      *info = {};
      info->id = index == 0 ? ordinary : bypass;
      info->flags = CLAP_PARAM_IS_AUTOMATABLE;
      if (info->id == bypass) info->flags |= CLAP_PARAM_IS_BYPASS | CLAP_PARAM_IS_STEPPED;
      std::strcpy(info->name, index == 0 ? "Ordinary" : "Bypass");
      info->max_value = 1;
      return true;
    },
    [](const clap_plugin_t *plugin, clap_id id, double *value)
    {
      auto &fixture = self(plugin);
      if (id == ordinary)
        *value = fixture.trace.ordinaryValue;
      else if (FIXTURE_HAS_BYPASS && id == bypass)
        *value = fixture.trace.bypassValue;
      else
        return false;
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
    {
      auto &fixture = self(plugin);
      const auto *threads = static_cast<const clap_host_thread_check_t *>(
          fixture.host->get_extension(fixture.host, CLAP_EXT_THREAD_CHECK));
      if (!threads || !(fixture.active ? threads->is_audio_thread(fixture.host)
                                       : threads->is_main_thread(fixture.host) && pthread_main_np()))
        ++fixture.trace.badFlushContext;
      receive(fixture, input, true);
    }};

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
    CLAP_VERSION, FIXTURE_ID, "Bypass property", "Example", "", "", "", "1.0", "", features};
const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t *) -> uint32_t { return 1; },
    [](const clap_plugin_factory_t *, uint32_t index) { return index == 0 ? &descriptor : nullptr; },
    [](const clap_plugin_factory_t *, const clap_host_t *host, const char *id) -> const clap_plugin_t *
    {
      if (std::strcmp(id, descriptor.id)) return nullptr;
      auto *fixture = new Fixture;
      fixture->host = host;
      fixture->plugin = {
          &descriptor,
          fixture,
          [](const clap_plugin_t *) { return true; },
          [](const clap_plugin_t *plugin)
          {
            instance = nullptr;
            delete &self(plugin);
          },
          [](const clap_plugin_t *plugin, double, uint32_t, uint32_t)
          {
            auto &fixture = self(plugin);
            ++fixture.trace.activations;
            fixture.trace.bypassAtActivation = fixture.trace.bypassValue;
            fixture.trace.bypassEventsAtActivation = fixture.trace.bypassEvents;
            fixture.active = true;
            return true;
          },
          [](const clap_plugin_t *plugin) { self(plugin).active = false; },
          [](const clap_plugin_t *) { return true; },
          [](const clap_plugin_t *) {},
          [](const clap_plugin_t *plugin) { ++self(plugin).trace.resets; },
          [](const clap_plugin_t *plugin, const clap_process_t *data) -> clap_process_status
          {
            auto &fixture = self(plugin);
            ++fixture.trace.processes;
            receive(fixture, data->in_events, false);
            if (fixture.editRequested)
            {
              fixture.editRequested = false;
              fixture.trace.bypassValue = 0;
              const clap_event_param_value_t edit{
                  {sizeof(clap_event_param_value_t), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE,
                   CLAP_EVENT_IS_LIVE},
                  bypass,
                  nullptr,
                  -1,
                  -1,
                  -1,
                  -1,
                  0};
              if (data->out_events->try_push(data->out_events, &edit.header)) ++fixture.trace.edits;
            }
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

extern "C" CLAP_EXPORT bool request_edit()
{
  if (!FIXTURE_HAS_BYPASS || !instance || !instance->active) return false;
  instance->editRequested = true;
  return true;
}
