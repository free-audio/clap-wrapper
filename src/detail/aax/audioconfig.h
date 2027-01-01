#pragma once

#include <vector>
#include <string>

#include "clap_proxy.h"
#include "factory.h"

namespace CLAPAAX
{

typedef struct stemformat_combi
{
  std::string name;
  uint32_t format_in;
  uint32_t format_out;
  uint32_t plugin_id = 0;  // AAX_eProperty_PlugInID_Native override; 0 = auto-generate
} stemformat_combi_t;

typedef struct sAAXStemIndexToClapMap
{
  const char *identifier;
  uint32_t aaxStemformat;
  const uint8_t *clapmap;
  size_t mapsize;
} sAAXStemIndexToClapMap_t;

struct plugin_bus_info_t
{
  std::vector<stemformat_combi_t> stemformats;
  bool has_midi_in = false;
  bool has_midi_out = false;
  std::string midi_in_name;
  std::string midi_out_name;
  // the note port the MIDI input node feeds, and the dialect that is translated to: CLAP, MIDI
  // (which MPE is as well) or MIDI2
  uint16_t midi_in_port_index = 0;
  uint32_t midi_in_dialect = CLAP_NOTE_DIALECT_MIDI;
  // whether the port takes MIDI 1.0 at all, be it next to CLAP notes
  bool midi_in_supports_midi = true;
  // whether the plugin has a GUI that embeds into the host's window; without one, the
  // component registers none and Pro Tools shows its own controls. Only the scan finds
  // out, so a plugin described by its aax-info keeps the GUI.
  bool has_gui = true;
};

plugin_bus_info_t getAvailableBusConfigs(Clap::Library *factory, uint32_t index);

// Decides which local MIDI nodes the component of a plugin registers: those the
// aax-info extension names, or else one per direction for the first note port
// that speaks the MIDI dialect, and without one for the first port of any other
// dialect, which the wrapper translates. Only these are MIDI nodes at process
// time; the descriptor fills the other node fields with placeholder private data.
void getMidiNodes(const clap_plugin_info_as_aax_t *aaxinfo, const clap_plugin_t *plugin,
                  const clap_plugin_note_ports_t *noteports, plugin_bus_info_t &result);

// the aax-info the factory has for a plugin, or nullptr
const clap_plugin_info_as_aax_t *getAAXInfo(const Clap::Library *library, const char *pluginid);

// Fills a request that gives a port the layout of an AAX stem format. The scan
// probes with it and EffectInit applies with it, so both ask the plugin the same.
void buildStemRequest(clap_audio_port_configuration_request &req, bool is_input, uint32_t port_index,
                      uint32_t aaxStemformat);

}  // namespace CLAPAAX