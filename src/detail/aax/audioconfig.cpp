#include "audioconfig.h"

#include "AAX_IEffectDescriptor.h"
#include "AAX_IComponentDescriptor.h"
#include "AAX_IPropertyMap.h"

#include "../shared/midi_translation.h"

namespace CLAPAAX
{
// clang-format off

  // static maps of channel mappings for CLAP surround from AAX STEM formats
  // the order is defined by the AAX stem channel format, see AAX_Enums.h for "enum AAX_EStemFormat"
  //
  // there are a few assumptions here, since AAX does not completely map with this
  // 
  // ** Ls/Rs in 5.1/7.1
  // mapped to consistently to "Side", so Lss/Rss -> SL/SR and Lsr/Rsr -> BL/BR
  //
  // ** Lw/Rw ("Wide")
  // CLAP does not have Wide-Channels, so they will go to front, so Lw/Rw -> FLC/FRC. This seems to be a common pattern.
  //
  // ** Top Middle (Ltm/Rtm)
  // mapped to their CLAP equivalents (TFL/TFR/TSL/TSR/TBL/TBR/TC/TFC/TBC).
  //
  // additional note: if you, dearest reader, find any issue with the following definition,
  // please open a github issue, this is a "there be dragons" area for me

  // AAX -> CLAP channel constants
#define AAX_M    CLAP_SURROUND_FC
#define AAX_L    CLAP_SURROUND_FL
#define AAX_R    CLAP_SURROUND_FR
#define AAX_C    CLAP_SURROUND_FC
#define AAX_LFE  CLAP_SURROUND_LFE
#define AAX_Lc   CLAP_SURROUND_FLC
#define AAX_Rc   CLAP_SURROUND_FRC
#define AAX_Ls   CLAP_SURROUND_SL
#define AAX_Rs   CLAP_SURROUND_SR
#define AAX_Lss  CLAP_SURROUND_SL
#define AAX_Rss  CLAP_SURROUND_SR
#define AAX_Lsr  CLAP_SURROUND_BL
#define AAX_Rsr  CLAP_SURROUND_BR
#define AAX_S    CLAP_SURROUND_BC
#define AAX_Cs   CLAP_SURROUND_BC
#define AAX_Lw   CLAP_SURROUND_FLC
#define AAX_Rw   CLAP_SURROUND_FRC

// Top / Height channels
#define AAX_Ltf  CLAP_SURROUND_TFL
#define AAX_Rtf  CLAP_SURROUND_TFR
#define AAX_Ltm  CLAP_SURROUND_TSL
#define AAX_Rtm  CLAP_SURROUND_TSR
#define AAX_Ltr  CLAP_SURROUND_TBL
#define AAX_Rtr  CLAP_SURROUND_TBR
#define AAX_Lts  CLAP_SURROUND_TSL
#define AAX_Rts  CLAP_SURROUND_TSR
#define AAX_TC   CLAP_SURROUND_TC
#define AAX_TFC  CLAP_SURROUND_TFC
#define AAX_TBC  CLAP_SURROUND_TBC

  static const uint8_t aax2clap_Mono[] = { AAX_M };
  static const uint8_t aax2clap_Stereo[] = { AAX_L,                              AAX_R };
  static const uint8_t aax2clap_LCR[] = { AAX_L,         AAX_C,               AAX_R };
  static const uint8_t aax2clap_LCRS[] = { AAX_L,         AAX_C,               AAX_R, AAX_S };
  static const uint8_t aax2clap_Quad[] = { AAX_L,                              AAX_R, AAX_Ls, AAX_Rs };
  static const uint8_t aax2clap_5_0[] = { AAX_L,         AAX_C,               AAX_R, AAX_Ls, AAX_Rs };
  static const uint8_t aax2clap_5_1[] = { AAX_L,         AAX_C,               AAX_R, AAX_Ls, AAX_Rs, AAX_LFE };
  static const uint8_t aax2clap_6_0[] = { AAX_L,         AAX_C,               AAX_R, AAX_Ls, AAX_Cs, AAX_Rs };
  static const uint8_t aax2clap_6_1[] = { AAX_L,         AAX_C,               AAX_R, AAX_Ls, AAX_Cs, AAX_Rs, AAX_LFE };
  static const uint8_t aax2clap_7_0_SDDS[] = { AAX_L, AAX_Lc, AAX_C, AAX_Rc,       AAX_R, AAX_Ls, AAX_Rs };
  static const uint8_t aax2clap_7_1_SDDS[] = { AAX_L, AAX_Lc, AAX_C, AAX_Rc,       AAX_R, AAX_Ls, AAX_Rs, AAX_LFE };
  static const uint8_t aax2clap_7_0_DTS[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr };
  static const uint8_t aax2clap_7_1_DTS[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_LFE };
  static const uint8_t aax2clap_7_0_2[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_Lts, AAX_Rts };
  static const uint8_t aax2clap_7_1_2[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_LFE, AAX_Lts, AAX_Rts };
  static const uint8_t aax2clap_5_0_2[] = { AAX_L,         AAX_C,               AAX_R, AAX_Ls, AAX_Rs, AAX_Ltm, AAX_Rtm };
  static const uint8_t aax2clap_5_1_2[] = { AAX_L,         AAX_C,               AAX_R, AAX_Ls, AAX_Rs, AAX_LFE, AAX_Ltm, AAX_Rtm };
  static const uint8_t aax2clap_5_0_4[] = { AAX_L,         AAX_C,               AAX_R, AAX_Ls, AAX_Rs, AAX_Ltf, AAX_Rtf, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_5_1_4[] = { AAX_L,         AAX_C,               AAX_R, AAX_Ls, AAX_Rs, AAX_LFE, AAX_Ltf, AAX_Rtf, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_7_0_4[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_Ltf, AAX_Rtf, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_7_1_4[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_LFE, AAX_Ltf, AAX_Rtf, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_7_0_6[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_Ltf, AAX_Rtf, AAX_Ltm, AAX_Rtm, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_7_1_6[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_LFE, AAX_Ltf, AAX_Rtf, AAX_Ltm, AAX_Rtm, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_9_0_4[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lw, AAX_Rw, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_Ltf, AAX_Rtf, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_9_1_4[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lw, AAX_Rw, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_LFE, AAX_Ltf, AAX_Rtf, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_9_0_6[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lw, AAX_Rw, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_Ltf, AAX_Rtf, AAX_Ltm, AAX_Rtm, AAX_Ltr, AAX_Rtr };
  static const uint8_t aax2clap_9_1_6[] = { AAX_L,         AAX_C,               AAX_R, AAX_Lw, AAX_Rw, AAX_Lss, AAX_Rss, AAX_Lsr, AAX_Rsr, AAX_LFE, AAX_Ltf, AAX_Rtf, AAX_Ltm, AAX_Rtm, AAX_Ltr, AAX_Rtr };

#undef AAX_M 
#undef AAX_L 
#undef AAX_R 
#undef AAX_C 
#undef AAX_LF
#undef AAX_Lc
#undef AAX_Rc
#undef AAX_Ls
#undef AAX_Rs
#undef AAX_Ls
#undef AAX_Rs
#undef AAX_Ls
#undef AAX_Rs
#undef AAX_S 
#undef AAX_Cs
#undef AAX_Lw
#undef AAX_Rw

#undef AAX_Ltf 
#undef AAX_Rtf 
#undef AAX_Ltm 
#undef AAX_Rtm 
#undef AAX_Ltr 
#undef AAX_Rtr 
#undef AAX_Lts 
#undef AAX_Rts 
#undef AAX_TC  
#undef AAX_TFC 
#undef AAX_TBC

// clang-format on

static sAAXStemIndexToClapMap_t aaxchannelmaps[] = {
    {"Mono", AAX_eStemFormat_Mono, aax2clap_Mono, sizeof(aax2clap_Mono)},
    {"Stereo", AAX_eStemFormat_Stereo, aax2clap_Stereo, sizeof(aax2clap_Stereo)},
    {"LCR", AAX_eStemFormat_LCR, aax2clap_LCR, sizeof(aax2clap_LCR)},
    {"LCRS", AAX_eStemFormat_LCRS, aax2clap_LCRS, sizeof(aax2clap_LCRS)},
    {"Quad", AAX_eStemFormat_Quad, aax2clap_Quad, sizeof(aax2clap_Quad)},
    {"5_0", AAX_eStemFormat_5_0, aax2clap_5_0, sizeof(aax2clap_5_0)},
    {"5_1", AAX_eStemFormat_5_1, aax2clap_5_1, sizeof(aax2clap_5_1)},
    {"6_0", AAX_eStemFormat_6_0, aax2clap_6_0, sizeof(aax2clap_6_0)},
    {"6_1", AAX_eStemFormat_6_1, aax2clap_6_1, sizeof(aax2clap_6_1)},
    {"7_0_SDDS", AAX_eStemFormat_7_0_SDDS, aax2clap_7_0_SDDS, sizeof(aax2clap_7_0_SDDS)},
    {"7_1_SDDS", AAX_eStemFormat_7_1_SDDS, aax2clap_7_1_SDDS, sizeof(aax2clap_7_1_SDDS)},
    {"7_0_DTS", AAX_eStemFormat_7_0_DTS, aax2clap_7_0_DTS, sizeof(aax2clap_7_0_DTS)},
    {"7_1_DTS", AAX_eStemFormat_7_1_DTS, aax2clap_7_1_DTS, sizeof(aax2clap_7_1_DTS)},
    {"7_0_2", AAX_eStemFormat_7_0_2, aax2clap_7_0_2, sizeof(aax2clap_7_0_2)},
    {"7_1_2", AAX_eStemFormat_7_1_2, aax2clap_7_1_2, sizeof(aax2clap_7_1_2)},
    {"5_0_2", AAX_eStemFormat_5_0_2, aax2clap_5_0_2, sizeof(aax2clap_5_0_2)},
    {"5_1_2", AAX_eStemFormat_5_1_2, aax2clap_5_1_2, sizeof(aax2clap_5_1_2)},
    {"5_0_4", AAX_eStemFormat_5_0_4, aax2clap_5_0_4, sizeof(aax2clap_5_0_4)},
    {"5_1_4", AAX_eStemFormat_5_1_4, aax2clap_5_1_4, sizeof(aax2clap_5_1_4)},
    {"7_0_4", AAX_eStemFormat_7_0_4, aax2clap_7_0_4, sizeof(aax2clap_7_0_4)},
    {"7_1_4", AAX_eStemFormat_7_1_4, aax2clap_7_1_4, sizeof(aax2clap_7_1_4)},
    {"7_0_6", AAX_eStemFormat_7_0_6, aax2clap_7_0_6, sizeof(aax2clap_7_0_6)},
    {"7_1_6", AAX_eStemFormat_7_1_6, aax2clap_7_1_6, sizeof(aax2clap_7_1_6)},
    {"9_0_4", AAX_eStemFormat_9_0_4, aax2clap_9_0_4, sizeof(aax2clap_9_0_4)},
    {"9_1_4", AAX_eStemFormat_9_1_4, aax2clap_9_1_4, sizeof(aax2clap_9_1_4)},
    {"9_0_6", AAX_eStemFormat_9_0_6, aax2clap_9_0_6, sizeof(aax2clap_9_0_6)},
    {"9_1_6", AAX_eStemFormat_9_1_6, aax2clap_9_1_6, sizeof(aax2clap_9_1_6)},
};

void buildStemRequest(clap_audio_port_configuration_request &req, bool is_input, uint32_t port_index,
                      uint32_t aaxStemformat)
{
  req.is_input = is_input;
  req.port_index = port_index;
  req.channel_count = AAX_STEM_FORMAT_CHANNEL_COUNT(aaxStemformat);
  req.port_type = nullptr;  // unspecified, for a stem the table below does not know
  req.port_details = nullptr;
  switch (req.channel_count)
  {
    case 1:
      req.port_type = CLAP_PORT_MONO;
      break;
    case 2:
      req.port_type = CLAP_PORT_STEREO;
      break;
    default:
      for (const auto &m : aaxchannelmaps)
      {
        if (m.aaxStemformat == aaxStemformat)
        {
          req.port_type = CLAP_PORT_SURROUND;
          req.port_details = m.clapmap;
          break;
        }
      }
      break;
  }
}

// Only the main ports follow the stem: the component declares no side-chain or
// aux stems, so the host has no buffers for any other port, and CLAP leaves a
// port that no request names as it is.
static bool canApplyStems(const clap_plugin_configurable_audio_ports_t *ext, const clap_plugin_t *plugin,
                          bool hasInput, bool hasOutput, uint32_t stemIn, uint32_t stemOut)
{
  clap_audio_port_configuration_request requests[2];
  uint32_t n = 0;
  if (hasInput) buildStemRequest(requests[n++], true, 0, stemIn);
  if (hasOutput) buildStemRequest(requests[n++], false, 0, stemOut);
  return n > 0 && ext->can_apply_configuration(plugin, requests, n);
}

// The stem a main port of a plugin that cannot be configured is offered on, from its
// channel count, or nullptr when no stem has that many channels. Mono and stereo are
// certain; for a count that several layouts share, the first of them is a guess, as a
// host makes it for a port that names no layout.
static const sAAXStemIndexToClapMap_t *stemForChannelCount(uint32_t channels)
{
  for (const auto &m : aaxchannelmaps)
  {
    if (m.mapsize == channels) return &m;
  }
  return nullptr;
}

// The first note port that speaks MIDI, or without one the first with any other dialect.
static bool findNotePort(const clap_plugin_t *plugin, const clap_plugin_note_ports_t *noteports,
                         bool isInput, clap_note_port_info_t &result, uint32_t &index)
{
  constexpr uint32_t translated =
      CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI_MPE | CLAP_NOTE_DIALECT_MIDI2;
  bool found = false;
  const uint32_t count = noteports->count(plugin, isInput);
  for (uint32_t i = 0; i < count; ++i)
  {
    clap_note_port_info_t info{};
    if (!noteports->get(plugin, i, isInput, &info)) continue;
    const bool isMidi = (info.supported_dialects & CLAP_NOTE_DIALECT_MIDI) != 0;
    if (!isMidi && (found || (info.supported_dialects & translated) == 0)) continue;
    result = info;
    index = i;
    found = true;
    if (isMidi) break;
  }
  return found;
}

void getMidiNodes(const clap_plugin_info_as_aax_t *aaxinfo, const clap_plugin_t *plugin,
                  const clap_plugin_note_ports_t *noteports, plugin_bus_info_t &result)
{
  result.has_midi_in = false;
  result.has_midi_out = false;
  if (aaxinfo)
  {
    result.has_midi_in = aaxinfo->midi_in_name != nullptr;
    result.has_midi_out = aaxinfo->midi_out_name != nullptr;
    if (result.has_midi_in) result.midi_in_name = aaxinfo->midi_in_name;
    if (result.has_midi_out) result.midi_out_name = aaxinfo->midi_out_name;
  }
  if (!plugin || !noteports) return;

  clap_note_port_info_t info{};
  uint32_t index = 0;
  bool found = findNotePort(plugin, noteports, true, info, index);
  if (found && !aaxinfo)
  {
    result.has_midi_in = true;
    result.midi_in_name = info.name;
  }
  // a node the aax-info names for a plugin whose ports name no dialect feeds port 0
  if (!found && aaxinfo)
    found = noteports->count(plugin, true) > 0 && noteports->get(plugin, 0, true, &info);
  if (found)
  {
    using ClapWrapper::detail::shared::chooseInputDialect;
    constexpr uint32_t midi = CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE;
    const uint32_t dialect = chooseInputDialect(info.preferred_dialect, info.supported_dialects);
    result.midi_in_port_index = (uint16_t)index;
    result.midi_in_dialect = (dialect & midi)                      ? CLAP_NOTE_DIALECT_MIDI
                             : (dialect & CLAP_NOTE_DIALECT_MIDI2) ? CLAP_NOTE_DIALECT_MIDI2
                                                                   : CLAP_NOTE_DIALECT_CLAP;
    // a port that names no dialect gets what it always got
    result.midi_in_supports_midi = info.supported_dialects == 0 || (info.supported_dialects & midi) != 0;
  }
  else if (result.has_midi_in)
  {
    LOGINFO("the aax-info of '{}' names a MIDI input, but the plugin has no note input port",
            plugin->desc->id);
    result.has_midi_in = false;
  }

  if (aaxinfo) return;
  if (findNotePort(plugin, noteports, false, info, index))
  {
    result.has_midi_out = true;
    result.midi_out_name = info.name;
  }
}

const clap_plugin_info_as_aax_t *getAAXInfo(const Clap::Library *library, const char *pluginid)
{
  if (!library || !pluginid) return nullptr;
  for (uint32_t i = 0; i < (uint32_t)library->plugins.size(); ++i)
  {
    if (!strcmp(library->plugins[i]->id, pluginid)) return library->get_aax_info(i);
  }
  return nullptr;
}

// this function retrieves a list of available bus configurations that a plugin supports
// when the
plugin_bus_info_t getAvailableBusConfigs(Clap::Library *factory, uint32_t index)
{
  plugin_bus_info_t result;
  const auto pdesc = factory->plugins[index];

  // add an EffectDescription for each plugin available via factory; nullptr unless the
  // factory has aax-info with a get_aax_info()
  const clap_plugin_info_as_aax_t *plug_aax_info = factory->get_aax_info(index);
  // -------------------------------------------------------------------------

  if (plug_aax_info)
  {
    // a plugin without the stem functions offers no configuration
    const bool hasStems = plug_aax_info->get_num_stem_configs && plug_aax_info->get_stem_config;
    uint32_t N = hasStems ? plug_aax_info->get_num_stem_configs() : 0;
    LOGINFO("retrieving {} configs from plugin '{}'", N, pdesc->id);
    for (uint32_t i = 0; i < N; ++i)
    {
      auto *steminfo = plug_aax_info->get_stem_config(i);
      if (!steminfo) continue;
      // the name goes into the generated plugin id; without one, the formats stand in
      std::string name = steminfo->name
                             ? steminfo->name
                             : fmt::format("{}/{}", steminfo->format_in, steminfo->format_out);
      result.stemformats.push_back(
          {name, steminfo->format_in, steminfo->format_out, steminfo->plugin_id});
    }
    getMidiNodes(plug_aax_info, nullptr, nullptr, result);
    return result;
  }

  // the local microhost
  // why here? because we have factory and the clap-id
  static const clap_host_params_t micro_params = {
      [](const clap_host_t *host, clap_param_rescan_flags flags) -> void {},
      [](const clap_host_t *host, clap_id param_id, clap_param_clear_flags flags) -> void {},
      [](const clap_host_t *host) -> void {}};
  static const clap_host_audio_ports_t micro_audio_ports = {
      [](const clap_host_t *host, uint32_t flag) -> bool { return false; },
      [](const clap_host_t *host, uint32_t flags) -> void {}};
  // a plugin may make its GUI depend on the host having one
  static const clap_host_gui_t micro_gui = {
      [](const clap_host_t *) -> void {},                                     // resize_hints_changed
      [](const clap_host_t *, uint32_t, uint32_t) -> bool { return false; },  // request_resize
      [](const clap_host_t *) -> bool { return false; },                      // request_show
      [](const clap_host_t *) -> bool { return false; },                      // request_hide
      [](const clap_host_t *, bool) -> void {}};                              // closed
  static const clap_wrapper_host_information_t micro_wrapper_info = {
      [](const clap_host_t *host) -> const char * { return CLAP_WRAPPER_HOST_FLAVOR_AAX; },
      [](const clap_host_t *host) -> const char * { return nullptr; }};
  clap_host_t microhost = {
      CLAP_VERSION,
      nullptr,
      "aax_scanner",
      "clap_wrapper",
      "",
      "1.0",
      [](const struct clap_host *host, const char *extension_id) -> const void *
      {
        if (extension_id == nullptr) return nullptr;
        LOGDETAIL("plugin requests microhost extension {}", extension_id);
        if (!strcmp(CLAP_EXT_PARAMS, extension_id)) return &micro_params;
        if (!strcmp(CLAP_EXT_AUDIO_PORTS, extension_id)) return &micro_audio_ports;
        if (!strcmp(CLAP_EXT_GUI, extension_id)) return &micro_gui;
        if (!strcmp(CLAP_WRAPPER_HOST_INFORMATION, extension_id)) return &micro_wrapper_info;
        return nullptr;
      },
      [](const struct clap_host *host) -> void {},  // request_restart
      [](const struct clap_host *host) -> void {},  // request_process
      [](const struct clap_host *host) -> void {},  // request_callback
  };

  try
  {
    // create a temporary plugin instance ------------------
    auto *tmpplug =
        factory->_pluginFactory->create_plugin(factory->_pluginFactory, &microhost, pdesc->id);
    if (!tmpplug)
    {
      LOGINFO("plugin '{}' could not be created for the scan", pdesc->id);
      return result;
    }
    // a plugin whose init() fails may only be destroyed
    if (!tmpplug->init(tmpplug))
    {
      LOGINFO("plugin '{}' failed to initialize for the scan", pdesc->id);
      tmpplug->destroy(tmpplug);
      return result;
    }
    try
    {
      auto ext_aud = (clap_plugin_audio_ports *)(tmpplug->get_extension(tmpplug, CLAP_EXT_AUDIO_PORTS));
      auto ext_cap = (clap_plugin_configurable_audio_ports_t *)(tmpplug->get_extension(
          tmpplug, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS));
      auto ext_notes =
          (const clap_plugin_note_ports_t *)(tmpplug->get_extension(tmpplug, CLAP_EXT_NOTE_PORTS));

      // the window the GUI is embedded into, as Wrapped_AAX_GUI asks for it
      auto ext_gui = (const clap_plugin_gui_t *)(tmpplug->get_extension(tmpplug, CLAP_EXT_GUI));
#ifdef WIN32
      const char *windowApi = CLAP_WINDOW_API_WIN32;
#else
      const char *windowApi = CLAP_WINDOW_API_COCOA;
#endif
      result.has_gui = ext_gui && ext_gui->is_api_supported(tmpplug, windowApi, false);

      // the placeholder stems below are for a plugin without any audio port only
      const bool hasAudioPorts =
          ext_aud && (ext_aud->count(tmpplug, true) > 0 || ext_aud->count(tmpplug, false) > 0);

      if (ext_aud)
      {
        if (ext_cap)
        {
          const bool hasInput = ext_aud->count(tmpplug, true) > 0;
          const bool hasOutput = ext_aud->count(tmpplug, false) > 0;

          // go through the stem formats and check if their CLAP equivalents are valid
          result.stemformats.clear();
          for (const auto &i : aaxchannelmaps)
          {
            // input and output have the same format
            if (canApplyStems(ext_cap, tmpplug, hasInput, hasOutput, i.aaxStemformat, i.aaxStemformat))
            {
              std::string configname = fmt::format("{}/{}", i.aaxStemformat, i.aaxStemformat);

              // if yes, push it to the list of working configurations
              result.stemformats.push_back({configname, i.aaxStemformat, i.aaxStemformat});
            }
          }

          // An effect with a stereo output on a mono track. The only asymmetric
          // pair offered: every combination would clutter the host's plug-in menu.
          const uint32_t mono = AAX_eStemFormat_Mono, stereo = AAX_eStemFormat_Stereo;
          if (hasInput && hasOutput && canApplyStems(ext_cap, tmpplug, true, true, mono, stereo))
          {
            result.stemformats.push_back({fmt::format("{}/{}", mono, stereo), mono, stereo});
          }
        }
        else
        {
          // if not, the stems follow the main ports as they are
          uint32_t numinputs = ext_aud->count(tmpplug, true);
          uint32_t numoutputs = ext_aud->count(tmpplug, false);
          auto mainPortStem = [&](bool isInput) -> const sAAXStemIndexToClapMap_t *
          {
            clap_audio_port_info_t p;
            if (!ext_aud->get(tmpplug, 0, isInput, &p)) return nullptr;
            return stemForChannelCount(p.channel_count);
          };
          const sAAXStemIndexToClapMap_t *in = numinputs > 0 ? mainPortStem(true) : nullptr;
          const sAAXStemIndexToClapMap_t *out = numoutputs > 0 ? mainPortStem(false) : nullptr;

          // Only record a stem format when the plugin actually has audio ports.
          // A note-only plugin (0 in / 0 out) must leave stemformats empty so the
          // placeholder-stem path below can give it a Mono/Stereo passthrough
          // component; otherwise it would describe a bogus 0-channel component.
          if ((numinputs > 0 && !in) || (numoutputs > 0 && !out))
          {
            LOGINFO("the main audio ports of '{}' fit no stem format", pdesc->id);
          }
          else if (in || out)
          {
            // the name goes into the generated plugin id, so it keeps its form: "In/Out",
            // "In/" or "Out". A side without a port takes the other's stem, as the SDK's
            // instruments declare their input like their output.
            std::string f = in ? fmt::format("{}/", in->identifier) : std::string();
            if (out) f.append(out->identifier);
            const uint32_t informat = in ? in->aaxStemformat : out->aaxStemformat;
            const uint32_t outformat = out ? out->aaxStemformat : in->aaxStemformat;
            result.stemformats.push_back({f, informat, outformat});
          }
        }
      }
      else
      {
        LOGINFO("no audio ports extension found");
      }

      // probe MIDI note port support
      getMidiNodes(nullptr, tmpplug, ext_notes, result);

      // Pure-MIDI plugin (no audio ports) with MIDI: Pro Tools MIDI-effect
      // plugins are audio components that pass audio through (see the AAX SDK's
      // DemoMIDI_Transpose). Offer placeholder stems in every format, as the
      // SDK's Pro Tools guide asks for: an effect is only listed on Instrument
      // tracks of a format it has. The wrapper passes the AAX audio through
      // untouched at process time (the CLAP itself sees no audio ports).
      if (!hasAudioPorts && result.stemformats.empty() && (result.has_midi_in || result.has_midi_out))
      {
        for (const auto &m : aaxchannelmaps)
          result.stemformats.push_back({m.identifier, m.aaxStemformat, m.aaxStemformat});
      }

#if (CLAP_WRAPPER_LOGLEVEL == 2)
      // logging out some details
      LOGDETAIL(fmt::format("the following configurations have been determined for plugin {}:",
                            tmpplug->desc->name));
      LOGDETAIL("--------------");
      for (auto &c : result.stemformats)
      {
        LOGDETAIL(fmt::format("  #{} Channels: {}/{}", c.name,
                              AAX_STEM_FORMAT_CHANNEL_COUNT(c.format_in),
                              AAX_STEM_FORMAT_CHANNEL_COUNT(c.format_out)));
      }
#endif
    }
    catch (std::exception &e)
    {
      LOGINFO("exception thrown during scan of plugin: {}", e.what());
    }
    catch (...)
    {
      LOGINFO("something got totally wrong");
    }
    tmpplug->destroy(tmpplug);
  }
  catch (std::exception &e)
  {
    LOGINFO("exception thrown: {}", e.what());
  }
  return result;
}
}  // namespace CLAPAAX