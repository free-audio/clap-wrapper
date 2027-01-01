/*
    MIDI input and output of the AAX wrapper, seen from both ends: what an AAX host calls, and the
    events of a CLAP that is linked into this program.

    Usage: aax-midi-tests [name of a test]
*/

#include "detail/aax/wrapper.h"

#include "AAX_ICollection.h"
#include "AAX_IACFController.h"
#include "AAX_IComponentDescriptor.h"
#include "AAX_IEffectDescriptor.h"
#include "AAX_IPropertyMap.h"
#include "AAX_UIDs.h"
#include "acfextras.h"

#include "clapwrapper/aax.h"

#include <clap/clap.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <vector>

// ------------------------------------------------------------- allocations in a render

static thread_local bool countAllocations = false;
static std::atomic<int> allocations{0};
static std::atomic<size_t> allocatedBytes{0};

void *operator new(std::size_t size)
{
  if (countAllocations) ++allocations;
  allocatedBytes += size;
  if (void *p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}
void operator delete(void *p) noexcept
{
  std::free(p);
}
void operator delete(void *p, std::size_t) noexcept
{
  std::free(p);
}

namespace
{

// for the code of the test that runs inside a render, and back again for what that calls
struct Allocations
{
  const bool before = countAllocations;
  explicit Allocations(bool count)
  {
    countAllocations = count;
  }
  ~Allocations()
  {
    countAllocations = before;
  }
};

// ------------------------------------------------------------------------ the CLAP

constexpr uint32_t CL = CLAP_NOTE_DIALECT_CLAP, MI = CLAP_NOTE_DIALECT_MIDI,
                   MP = CLAP_NOTE_DIALECT_MIDI_MPE, M2 = CLAP_NOTE_DIALECT_MIDI2;

struct Port
{
  uint32_t preferred, supported;
};
struct Plugin
{
  const char *id;
  std::vector<Port> inputs, outputs;
  bool hasAudio = true;
};
const std::vector<Plugin> kPlugins = {
    {"clap", {{CL, CL | MI}}, {{CL, CL | MI}}},
    {"clap-only", {{CL, CL}}, {{CL, CL}}},
    {"midi", {{MI, CL | MI}}, {{MI, CL | MI}}},
    {"mpe", {{MP, MP | MI}}, {{MP, MP}}},
    {"midi2", {{M2, M2 | MI}}, {{M2, M2}}},
    {"two-ports", {{CL, CL}, {CL, CL | MI}}, {{CL, CL}, {MI, MI}}},
    {"second-clap-port", {{0, 0}, {CL, CL}}, {}},
    {"note-effect", {{CL, CL}}, {{CL, CL}}, false},
    {"no-notes", {}, {}},
    {"changing", {{MI, MI}}, {{MI, MI}}},  // only outside the scan
    {"info", {{CL, CL}}, {{CL, CL}}},
    {"info-no-input", {}, {{MI, MI}}},
};

// What the plugin saw, one line per event, and what it is to send in its next process() or flush().
std::vector<std::string> received;
std::vector<std::function<bool(const clap_output_events_t *)>> toSend;
std::vector<bool> sendResults;
bool canStart = true;
std::atomic<bool> recording{true};
std::atomic<int> processed{0};
const clap_host_t *lastHost = nullptr;

std::string format(const char *fmt, ...)
{
  char text[256];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  return text;
}

std::string hex(const uint8_t *data, size_t size)
{
  std::string s;
  for (size_t i = 0; i < size; ++i) s += format("%02x", data[i]);
  return s;
}

std::string onPort(int port)
{
  return port == 0 ? "" : format(" port%d", port);
}

std::string describe(const clap_event_header_t *h)
{
  const auto t = h->time;
  switch (h->type)
  {
    case CLAP_EVENT_NOTE_ON:
    case CLAP_EVENT_NOTE_OFF:
    case CLAP_EVENT_NOTE_CHOKE:
    {
      auto *n = reinterpret_cast<const clap_event_note_t *>(h);
      const char *name = h->type == CLAP_EVENT_NOTE_ON    ? "on"
                         : h->type == CLAP_EVENT_NOTE_OFF ? "off"
                                                          : "choke";
      return format("%u %s c%d k%d v%.3f", t, name, n->channel, n->key, n->velocity) +
             onPort(n->port_index);
    }
    case CLAP_EVENT_NOTE_EXPRESSION:
    {
      auto *n = reinterpret_cast<const clap_event_note_expression_t *>(h);
      const char *name = n->expression_id == CLAP_NOTE_EXPRESSION_TUNING     ? "tuning"
                         : n->expression_id == CLAP_NOTE_EXPRESSION_PRESSURE ? "pressure"
                                                                             : "?";
      return format("%u %s c%d k%d %.3f", t, name, n->channel, n->key, n->value) + onPort(n->port_index);
    }
    case CLAP_EVENT_MIDI:
    {
      auto *m = reinterpret_cast<const clap_event_midi_t *>(h);
      return format("%u midi ", t) + hex(m->data, 3) + onPort(m->port_index);
    }
    case CLAP_EVENT_MIDI2:
    {
      auto *m = reinterpret_cast<const clap_event_midi2_t *>(h);
      return format("%u midi2 %08x %08x", t, m->data[0], m->data[1]) + onPort(m->port_index);
    }
    case CLAP_EVENT_MIDI_SYSEX:
    {
      auto *m = reinterpret_cast<const clap_event_midi_sysex_t *>(h);
      const auto port = onPort(m->port_index);
      if (m->size > 32)
      {
        const bool framed = m->buffer[0] == 0xF0 && m->buffer[m->size - 1] == 0xF7;
        return format("%u sysex of %u%s", t, m->size, framed ? "" : " BAD") + port;
      }
      return format("%u sysex ", t) + hex(m->buffer, m->size) + port;
    }
    case CLAP_EVENT_PARAM_VALUE:
      return format("%u param", t);
    default:
      return format("%u type%u", t, h->type);
  }
}

bool push(const clap_output_events_t *out, const clap_event_header_t *event)
{
  Allocations count(true);
  return out->try_push(out, event);
}

void sendAll(const clap_output_events_t *out)
{
  for (auto &s : toSend) sendResults.push_back(s(out));
  toSend.clear();
}

const Plugin &self(const clap_plugin_t *p)
{
  return *static_cast<const Plugin *>(p->plugin_data);
}

const std::vector<Port> &ports(const clap_plugin_t *p, bool isInput)
{
  return isInput ? self(p).inputs : self(p).outputs;
}

const clap_plugin_note_ports_t notePorts = {
    [](const clap_plugin_t *p, bool isInput) -> uint32_t { return (uint32_t)ports(p, isInput).size(); },
    [](const clap_plugin_t *p, uint32_t index, bool isInput, clap_note_port_info_t *info)
    {
      const auto &port = ports(p, isInput)[index];
      memset(info, 0, sizeof(*info));
      info->id = 100 - index;
      info->preferred_dialect = port.preferred;
      info->supported_dialects = port.supported;
      snprintf(info->name, sizeof(info->name), "%s %u", isInput ? "In" : "Out", index);
      return true;
    }};

const clap_plugin_audio_ports_t audioPorts = {
    [](const clap_plugin_t *p, bool isInput) -> uint32_t { return !isInput && self(p).hasAudio; },
    [](const clap_plugin_t *, uint32_t index, bool, clap_audio_port_info_t *info)
    {
      memset(info, 0, sizeof(*info));
      info->id = index;
      snprintf(info->name, sizeof(info->name), "Out");
      info->flags = CLAP_AUDIO_PORT_IS_MAIN;
      info->channel_count = 2;
      info->port_type = CLAP_PORT_STEREO;
      info->in_place_pair = CLAP_INVALID_ID;
      return true;
    }};

const clap_plugin_params_t params = {
    [](const clap_plugin_t *) -> uint32_t { return 1; },
    [](const clap_plugin_t *, uint32_t, clap_param_info_t *info)
    {
      memset(info, 0, sizeof(*info));
      info->id = 7;
      snprintf(info->name, sizeof(info->name), "P");
      info->max_value = 1;
      info->flags = CLAP_PARAM_IS_AUTOMATABLE;
      return true;
    },
    [](const clap_plugin_t *, clap_id, double *value)
    {
      *value = 0;
      return true;
    },
    [](const clap_plugin_t *, clap_id, double value, char *text, uint32_t size)
    {
      snprintf(text, size, "%f", value);
      return true;
    },
    [](const clap_plugin_t *, clap_id, const char *, double *) { return false; },
    [](const clap_plugin_t *, const clap_input_events_t *, const clap_output_events_t *out)
    { sendAll(out); }};

const clap_plugin_descriptor_t *descriptor(uint32_t index)
{
  static const char *instrument[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, nullptr};
  static const char *noteEffect[] = {CLAP_PLUGIN_FEATURE_NOTE_EFFECT, nullptr};
  static std::vector<clap_plugin_descriptor_t> d(kPlugins.size());
  const auto &p = kPlugins[index];
  d[index] = {CLAP_VERSION, p.id, p.id,  "Free Audio", "",
              "",           "",   "1.0", "",           p.hasAudio ? instrument : noteEffect};
  return &d[index];
}

clap_process_status process(const clap_plugin_t *, const clap_process_t *process)
{
  Allocations count(false);
  ++processed;
  if (!recording) return CLAP_PROCESS_CONTINUE;
  uint32_t last = 0;
  for (uint32_t e = 0; e < process->in_events->size(process->in_events); ++e)
  {
    const auto *h = process->in_events->get(process->in_events, e);
    if (h->time < last || h->time >= process->frames_count) received.push_back("BAD TIME");
    last = h->time;
    received.push_back(describe(h));
  }
  sendAll(process->out_events);
  return CLAP_PROCESS_CONTINUE;
}

const clap_plugin_factory_t factory = {
    [](const clap_plugin_factory_t *) { return (uint32_t)kPlugins.size(); },
    [](const clap_plugin_factory_t *, uint32_t index) { return descriptor(index); },
    [](const clap_plugin_factory_t *, const clap_host_t *host, const char *id) -> const clap_plugin_t *
    {
      uint32_t i = 0;
      while (strcmp(kPlugins[i].id, id) != 0) ++i;
      static const Plugin withoutNotes{"changing", {}, {}};
      const bool isScan = !strcmp(host->name, "aax_scanner");
      lastHost = host;
      auto *p = new clap_plugin_t{};
      p->desc = descriptor(i);
      p->plugin_data =
          const_cast<Plugin *>(isScan && !strcmp(id, "changing") ? &withoutNotes : &kPlugins[i]);
      p->init = [](const clap_plugin_t *) { return true; };
      p->destroy = [](const clap_plugin_t *plugin) { delete plugin; };
      p->activate = [](const clap_plugin_t *, double, uint32_t, uint32_t) { return true; };
      p->deactivate = [](const clap_plugin_t *) {};
      p->start_processing = [](const clap_plugin_t *) { return canStart; };
      p->stop_processing = [](const clap_plugin_t *) {};
      p->reset = [](const clap_plugin_t *) {};
      p->process = process;
      p->get_extension = [](const clap_plugin_t *, const char *extension) -> const void *
      {
        if (!strcmp(extension, CLAP_EXT_NOTE_PORTS)) return &notePorts;
        if (!strcmp(extension, CLAP_EXT_AUDIO_PORTS)) return &audioPorts;
        if (!strcmp(extension, CLAP_EXT_PARAMS)) return &params;
        return nullptr;
      };
      p->on_main_thread = [](const clap_plugin_t *) {};
      return p;
    }};

const clap_plugin_info_as_aax_t *aaxInfo(const clap_plugin_factory_as_aax *, uint32_t index)
{
  static const clap_plugin_aax_stem_config_t stem = {"Stereo", AAX_eStemFormat_Stereo,
                                                     AAX_eStemFormat_Stereo, 0};
  // a mask that is left out, and one that is given
  static const clap_plugin_info_as_aax_t info = {0,
                                                 0,
                                                 0,
                                                 "Info In",
                                                 "Info Out",
                                                 0,
                                                 0x000F,
                                                 []() -> uint32_t { return 1; },
                                                 [](uint32_t) { return &stem; }};
  return strncmp(kPlugins[index].id, "info", 4) == 0 ? &info : nullptr;
}
const clap_plugin_factory_as_aax_t aaxFactory = {"Tests", "Free Audio", 1, aaxInfo, nullptr};

}  // namespace

extern "C" const clap_plugin_entry_t clap_entry = {CLAP_VERSION, [](const char *) { return true; },
                                                   [] {},
                                                   [](const char *id) -> const void *
                                                   {
                                                     if (!strcmp(id, CLAP_PLUGIN_FACTORY_ID))
                                                       return &factory;
                                                     if (!strcmp(id, CLAP_PLUGIN_FACTORY_INFO_AAX))
                                                       return &aaxFactory;
                                                     return nullptr;
                                                   }};

// ------------------------------------------------------------------------ the host

namespace
{

constexpr int32_t kFrames = 512;

int failures = 0, checks = 0;

std::string join(const std::vector<std::string> &lines)
{
  std::string s;
  for (auto &l : lines) s += (s.empty() ? "" : " | ") + l;
  return s;
}

void check(const char *what, const std::string &actual, const std::string &expected)
{
  ++checks;
  if (actual == expected) return;
  ++failures;
  printf("  FAILED %s\n    expected: %s\n    actual:   %s\n", what, expected.c_str(), actual.c_str());
}
void check(const char *what, bool ok)
{
  check(what, ok ? "yes" : "no", "yes");
}

// What Pro Tools keeps of a plugin, in its cache as well.
struct PropertyMap : AAX_IPropertyMap
{
  std::map<int, AAX_CPropertyValue> values;

  AAX_CBoolean GetProperty(AAX_EProperty property, AAX_CPropertyValue *value) const override
  {
    const auto it = values.find(property);
    if (it == values.end()) return false;
    *value = it->second;
    return true;
  }
  AAX_CBoolean GetPointerProperty(AAX_EProperty, const void **) const override
  {
    return false;
  }
  AAX_Result AddProperty(AAX_EProperty property, AAX_CPropertyValue value) override
  {
    values[property] = value;
    return AAX_SUCCESS;
  }
  AAX_Result AddPointerProperty(AAX_EProperty, const void *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddPointerProperty(AAX_EProperty, const char *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result RemoveProperty(AAX_EProperty property) override
  {
    values.erase(property);
    return AAX_SUCCESS;
  }
  AAX_Result AddPropertyWithIDArray(AAX_EProperty, const AAX_SPlugInIdentifierTriad *, uint32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_CBoolean GetPropertyWithIDArray(AAX_EProperty, const AAX_SPlugInIdentifierTriad **,
                                      uint32_t *) const override
  {
    return false;
  }
  IACFUnknown *GetIUnknown() override
  {
    return nullptr;
  }
};

struct Component
{
  struct MidiNode
  {
    AAX_EMIDINodeType type;
    std::string name;
    uint32_t mask;
  };
  std::map<AAX_CFieldIndex, MidiNode> midiNodes;
  std::map<AAX_CFieldIndex, int32_t> privateData;
  std::map<int, AAX_CPropertyValue> properties;
  AAX_CInstanceInitProc init = nullptr;
};

struct ComponentDescriptor : AAX_IComponentDescriptor
{
  Component c;
  mutable PropertyMap properties;

  AAX_Result Clear() override
  {
    c = {};
    properties.values.clear();
    return AAX_SUCCESS;
  }
  AAX_Result AddAudioIn(AAX_CFieldIndex) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddAudioOut(AAX_CFieldIndex) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddAudioBufferLength(AAX_CFieldIndex) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddSampleRate(AAX_CFieldIndex) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddClock(AAX_CFieldIndex) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddSideChainIn(AAX_CFieldIndex) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddDataInPort(AAX_CFieldIndex, uint32_t, AAX_EDataInPortType) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddAuxOutputStem(AAX_CFieldIndex, int32_t, const char[]) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddPrivateData(AAX_CFieldIndex field, int32_t size, uint32_t) override
  {
    c.privateData[field] = size;
    return AAX_SUCCESS;
  }
  AAX_Result AddTemporaryData(AAX_CFieldIndex, uint32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddDmaInstance(AAX_CFieldIndex, AAX_IDma::EMode) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddMeters(AAX_CFieldIndex, const AAX_CTypeID *, const uint32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddMIDINode(AAX_CFieldIndex field, AAX_EMIDINodeType type, const char name[],
                         uint32_t mask) override
  {
    c.midiNodes[field] = {type, name, mask};
    return AAX_SUCCESS;
  }
  AAX_Result AddReservedField(AAX_CFieldIndex, uint32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddFieldOfType(AAX_CFieldIndex, AAX_CTypeID, void const *) override
  {
    return AAX_SUCCESS;
  }
  AAX_IPropertyMap *NewPropertyMap() const override
  {
    return &properties;
  }
  AAX_IPropertyMap *DuplicatePropertyMap(AAX_IPropertyMap *) const override
  {
    return nullptr;
  }
  AAX_Result AddProcessProc_Native(AAX_CProcessProc, AAX_IPropertyMap *, AAX_CInstanceInitProc init,
                                   AAX_CBackgroundProc, AAX_CSelector *) override
  {
    c.init = init;
    c.properties = properties.values;
    return AAX_SUCCESS;
  }
  AAX_Result AddProcessProc_TI(const char[], const char[], AAX_IPropertyMap *, const char[],
                               const char[], AAX_CSelector *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddProcessProc(AAX_IPropertyMap *, AAX_CSelector *, int32_t) override
  {
    return AAX_SUCCESS;
  }
};

struct EffectDescriptor : AAX_IEffectDescriptor
{
  std::vector<Component> components;
  ComponentDescriptor descriptor;
  PropertyMap properties;

  AAX_IComponentDescriptor *NewComponentDescriptor() override
  {
    return &descriptor;
  }
  AAX_Result AddComponent(AAX_IComponentDescriptor *) override
  {
    components.push_back(descriptor.c);
    return AAX_SUCCESS;
  }
  AAX_Result AddName(const char *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddCategory(uint32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result SetRole(uint32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddCategoryBypassParameter(uint32_t, AAX_CParamID) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddProcPtr(void *, AAX_CProcPtrID) override
  {
    return AAX_SUCCESS;
  }
  AAX_IPropertyMap *NewPropertyMap() override
  {
    return &properties;
  }
  AAX_Result SetProperties(AAX_IPropertyMap *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddResourceInfo(AAX_EResourceType, const char *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddMeterDescription(AAX_CTypeID, const char *, AAX_IPropertyMap *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddControlMIDINode(AAX_CTypeID, AAX_EMIDINodeType, const char[], uint32_t) override
  {
    return AAX_SUCCESS;
  }
};

struct Collection : AAX_ICollection
{
  std::map<std::string, EffectDescriptor *> effects;
  std::vector<std::unique_ptr<EffectDescriptor>> descriptors;

  AAX_IEffectDescriptor *NewDescriptor() override
  {
    descriptors.push_back(std::make_unique<EffectDescriptor>());
    return descriptors.back().get();
  }
  AAX_Result AddEffect(const char *id, AAX_IEffectDescriptor *descriptor) override
  {
    effects[id] = static_cast<EffectDescriptor *>(descriptor);
    return AAX_SUCCESS;
  }
  AAX_Result SetManufacturerName(const char *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result AddPackageName(const char *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result SetPackageVersion(uint32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_IPropertyMap *NewPropertyMap() override
  {
    return nullptr;
  }
  AAX_Result SetProperties(AAX_IPropertyMap *) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result GetHostVersion(uint32_t *) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_IDescriptionHost *DescriptionHost() override
  {
    return nullptr;
  }
  const AAX_IDescriptionHost *DescriptionHost() const override
  {
    return nullptr;
  }
  IACFDefinition *HostDefinition() const override
  {
    return nullptr;
  }
};

const Collection &scan()
{
  static Collection collection;
  static const AAX_Result result = GetEffectDescriptions(&collection);
  if (result != AAX_SUCCESS) printf("GetEffectDescriptions: %d\n", (int)result);
  return collection;
}

const std::vector<Component> &components(const char *plugin)
{
  static const std::vector<Component> none;
  const auto it = scan().effects.find(plugin);
  return it == scan().effects.end() ? none : it->second->components;
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnon-virtual-dtor"
#pragma clang diagnostic ignored "-Wdelete-non-abstract-non-virtual-dtor"
#endif
struct Controller : AAX_IACFController
{
  std::string effect;
  AAX_EStemFormat stem = AAX_eStemFormat_Stereo;

  ACFRESULT ACFMETHODCALLTYPE QueryInterface(const acfIID &iid, void **out) override
  {
    if (!(iid == IID_IAAXControllerV1))
    {
      *out = nullptr;
      return ACF_E_NOINTERFACE;
    }
    *out = static_cast<AAX_IACFController *>(this);
    return ACF_OK;
  }
  acfUInt32 ACFMETHODCALLTYPE AddRef() override
  {
    return 1;
  }
  acfUInt32 ACFMETHODCALLTYPE Release() override
  {
    return 1;
  }

  AAX_Result GetEffectID(AAX_IString *id) const override
  {
    id->Set(effect.c_str());
    return AAX_SUCCESS;
  }
  AAX_Result GetSampleRate(AAX_CSampleRate *rate) const override
  {
    *rate = 48000;
    return AAX_SUCCESS;
  }
  AAX_Result GetInputStemFormat(AAX_EStemFormat *format) const override
  {
    *format = stem;
    return AAX_SUCCESS;
  }
  AAX_Result GetOutputStemFormat(AAX_EStemFormat *format) const override
  {
    *format = stem;
    return AAX_SUCCESS;
  }
  AAX_Result GetSignalLatency(int32_t *samples) const override
  {
    *samples = 0;
    return AAX_SUCCESS;
  }
  AAX_Result GetCycleCount(AAX_EProperty, AAX_CPropertyValue *) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result GetTODLocation(AAX_CTimeOfDay *) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result SetSignalLatency(int32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result SetCycleCount(AAX_EProperty *, AAX_CPropertyValue *, int32_t) override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result PostPacket(AAX_CFieldIndex, const void *, uint32_t) override
  {
    return AAX_SUCCESS;
  }
  AAX_Result GetCurrentMeterValue(AAX_CTypeID, float *) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result GetMeterPeakValue(AAX_CTypeID, float *) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result ClearMeterPeakValue(AAX_CTypeID) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result GetMeterClipped(AAX_CTypeID, AAX_CBoolean *) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result ClearMeterClipped(AAX_CTypeID) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result GetMeterCount(uint32_t *) const override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
  AAX_Result GetNextMIDIPacket(AAX_CFieldIndex *, AAX_CMidiPacket *) override
  {
    return AAX_ERROR_UNIMPLEMENTED;
  }
};
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

struct Node : AAX_IMIDINode
{
  std::vector<AAX_CMidiPacket> packets;  // to the plugin
  AAX_CMidiStream stream{0, nullptr};
  std::vector<AAX_CMidiPacket> posted;
  // the packets to take before the rest of a render is refused; negative for all
  int room = -1;

  AAX_CMidiStream *GetNodeBuffer() override
  {
    stream.mBufferSize = (uint32_t)packets.size();
    stream.mBuffer = packets.data();
    return &stream;
  }
  AAX_Result PostMIDIPacket(AAX_CMidiPacket *packet) override
  {
    Allocations count(false);
    if (room == 0) return AAX_ERROR_FIFO_FULL;
    if (room > 0) --room;
    posted.push_back(*packet);
    return AAX_SUCCESS;
  }
  AAX_ITransport *GetTransport() override
  {
    return nullptr;
  }
};

struct Host
{
  Controller controller;
  const Component *component = nullptr;
  std::unique_ptr<ClapAsAAX> effect;
  Node input, output;
  std::map<AAX_CFieldIndex, std::vector<uint64_t>> privateData;
  void *fields[sizeof(SAAX_Wrapper_AlgorithmicContext) / sizeof(void *)] = {};
  std::vector<std::vector<float>> audio;
  std::vector<float *> channels;
  int32_t frames = kFrames;

  explicit Host(const char *plugin, AAX_EStemFormat stem = AAX_eStemFormat_Stereo)
    : audio(AAX_STEM_FORMAT_CHANNEL_COUNT(stem), std::vector<float>(kFrames))
  {
    received.clear();
    toSend.clear();
    sendResults.clear();
    canStart = true;
    for (const auto &c : components(plugin))
    {
      if (c.properties.at(AAX_eProperty_OutputStemFormat) == (int32_t)stem) component = &c;
    }
    if (!component)
    {
      printf("  FAILED %s has no such component\n", plugin);
      ++failures;
      return;
    }

    controller.effect = plugin;
    controller.stem = stem;
    effect.reset(static_cast<ClapAsAAX *>(ClapAsAAX_Create()));
    if (effect->Initialize(&controller) != AAX_SUCCESS) exit(2);

    for (const auto &[field, size] : component->privateData)
    {
      auto &data = privateData[field];
      data.assign((size_t)size / 8 + 2, 0);
      effect->ResetFieldData(field, data.data(), (uint32_t)size);
      fields[field] = data.data();
    }
    for (const auto &[field, node] : component->midiNodes)
    {
      if (node.type == AAX_eMIDINodeType_LocalInput)
        fields[field] = static_cast<AAX_IMIDINode *>(&input);
      if (node.type == AAX_eMIDINodeType_LocalOutput)
        fields[field] = static_cast<AAX_IMIDINode *>(&output);
    }
    for (auto &a : audio) channels.push_back(a.data());
    context()->mAudioInputs = context()->mAudioOutputs = channels.data();
    context()->mNumSamples = &frames;
    init(AAX_eComponentInstanceInitAction_AddingNewInstance);
  }
  ~Host()
  {
    if (!effect) return;
    init(AAX_eComponentInstanceInitAction_RemovingInstance);
    effect->Uninitialize();
  }

  SAAX_Wrapper_AlgorithmicContext *context()
  {
    return reinterpret_cast<SAAX_Wrapper_AlgorithmicContext *>(fields);
  }
  void init(AAX_EComponentInstanceInitAction action)
  {
    component->init(fields, action);
  }
  void reset()
  {
    init(AAX_eComponentInstanceInitAction_ResetInstance);
  }
  void restart()
  {
    lastHost->request_restart(lastHost);
    effect->onIdle();
  }
  // outside of a render
  void flush()
  {
    lastHost->request_process(lastHost);
    effect->onIdle();
  }

  // one render cycle; returns what the plugin received
  std::string render()
  {
    received.clear();
    renderOnly();
    return join(received);
  }
  void renderOnly()
  {
    SAAX_Wrapper_AlgorithmicContext *const instances[] = {context()};
    {
      Allocations count(true);
      AAXWrapper_AlgorithmProcessProc(instances, instances + 1);
    }
    input.packets.clear();
  }

  void midi(uint32_t time, std::vector<uint8_t> bytes)
  {
    for (size_t i = 0; i < bytes.size(); i += 4)
    {
      AAX_CMidiPacket p = {};
      p.mTimestamp = time;
      p.mLength = (uint32_t)(std::min<size_t>)(4, bytes.size() - i);
      memcpy(p.mData, bytes.data() + i, p.mLength);
      input.packets.push_back(p);
    }
  }

  // what was posted, as "time:bytes"
  std::string takePosted()
  {
    std::vector<std::string> lines;
    for (const auto &p : output.posted)
    {
      lines.push_back(format("%u:", p.mTimestamp) + hex(p.mData, p.mLength));
    }
    output.posted.clear();
    return join(lines);
  }
  // one render in which the plugin sends this; returns what was posted
  std::string send(std::vector<std::function<bool(const clap_output_events_t *)>> events)
  {
    output.posted.clear();
    sendResults.clear();
    toSend = std::move(events);
    render();
    return takePosted();
  }
};

std::string results()
{
  std::string s;
  for (const bool ok : sendResults) s += ok ? "1" : "0";
  sendResults.clear();
  return s;
}

using Send = std::function<bool(const clap_output_events_t *)>;

Send note(uint16_t type, uint32_t time, int channel, int key, double velocity, int id = -1, int port = 0)
{
  return [=](const clap_output_events_t *out)
  {
    clap_event_note_t n = {};
    n.header = {sizeof(n), time, CLAP_CORE_EVENT_SPACE_ID, type, 0};
    n.note_id = id;
    n.port_index = (int16_t)port;
    n.channel = (int16_t)channel;
    n.key = (int16_t)key;
    n.velocity = velocity;
    return push(out, &n.header);
  };
}
Send on(uint32_t time, int channel, int key, double velocity = 1, int id = -1, int port = 0)
{
  return note(CLAP_EVENT_NOTE_ON, time, channel, key, velocity, id, port);
}
Send off(uint32_t time, int channel, int key, double velocity = 0, int id = -1, int port = 0)
{
  return note(CLAP_EVENT_NOTE_OFF, time, channel, key, velocity, id, port);
}
Send choke(uint32_t time, int channel, int key, int id = -1, int port = 0)
{
  return note(CLAP_EVENT_NOTE_CHOKE, time, channel, key, 1, id, port);
}
Send expression(uint32_t time, clap_note_expression what, int channel, int key, int id, double value)
{
  return [=](const clap_output_events_t *out)
  {
    clap_event_note_expression_t n = {};
    n.header = {sizeof(n), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_NOTE_EXPRESSION, 0};
    n.expression_id = what;
    n.note_id = id;
    n.port_index = -1;
    n.channel = (int16_t)channel;
    n.key = (int16_t)key;
    n.value = value;
    return push(out, &n.header);
  };
}
Send midi(uint32_t time, uint8_t a, uint8_t b = 0, uint8_t c = 0)
{
  return [=](const clap_output_events_t *out)
  {
    clap_event_midi_t n = {};
    n.header = {sizeof(n), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0};
    n.data[0] = a;
    n.data[1] = b;
    n.data[2] = c;
    return push(out, &n.header);
  };
}
Send midi2(uint32_t time, uint32_t a, uint32_t b = 0)
{
  return [=](const clap_output_events_t *out)
  {
    clap_event_midi2_t n = {};
    n.header = {sizeof(n), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI2, 0};
    n.data[0] = a;
    n.data[1] = b;
    return push(out, &n.header);
  };
}
Send sysex(uint32_t time, std::vector<uint8_t> data)
{
  return [=](const clap_output_events_t *out)
  {
    clap_event_midi_sysex_t n = {};
    n.header = {sizeof(n), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI_SYSEX, 0};
    n.buffer = data.data();
    n.size = (uint32_t)data.size();
    return push(out, &n.header);
  };
}

std::vector<uint8_t> dump(size_t size)
{
  std::vector<uint8_t> d(size, 0x11);
  d.front() = 0xF0;
  d.back() = 0xF7;
  return d;
}

// ---------------------------------------------------------------------- description

std::string nodes(const char *plugin)
{
  std::vector<std::string> lines;
  if (components(plugin).empty()) return "no component";
  for (const auto &[field, node] : components(plugin)[0].midiNodes)
  {
    if (node.type == AAX_eMIDINodeType_Transport) continue;
    lines.push_back(format("%s '%s' %04x", node.type == AAX_eMIDINodeType_LocalInput ? "in" : "out",
                           node.name.c_str(), node.mask));
  }
  return join(lines);
}

void description()
{
  const char *both = "in 'In 0' ffff | out 'Out 0' ffff";
  check("CLAP and MIDI", nodes("clap"), both);
  check("CLAP only", nodes("clap-only"), both);
  check("MPE only", nodes("mpe"), both);
  check("MIDI 2.0 only", nodes("midi2"), both);
  check("the first port with MIDI", nodes("two-ports"), "in 'In 1' ffff | out 'Out 1' ffff");
  check("the first port with a dialect", nodes("second-clap-port"), "in 'In 1' ffff");
  check("no note ports", nodes("no-notes"), "");
  check("aax-info, one mask not set", nodes("info"), "in 'Info In' ffff | out 'Info Out' 000f");

  check("a note effect has nodes", nodes("note-effect"), both);
  std::set<int32_t> ids, formats;
  for (const auto &c : components("note-effect"))
  {
    ids.insert(c.properties.at(AAX_eProperty_PlugInID_Native));
    formats.insert(c.properties.at(AAX_eProperty_OutputStemFormat));
  }
  check("and a component for each stem format", formats.size() >= 27);
  check("each with an ID of its own", ids.size() == formats.size());
  // sessions refer to these
  check("the IDs of mono and stereo stay",
        ids.count((int32_t)AAXIDfromString("note-effect - Mono")) &&
            ids.count((int32_t)AAXIDfromString("note-effect - Stereo")));
}

void noteEffect()
{
  Host h("note-effect", AAX_eStemFormat_5_1);
  if (!h.effect) return;
  for (size_t c = 0; c < h.audio.size(); ++c) h.audio[c].assign(kFrames, (float)c + 1);
  h.midi(3, {0x90, 60, 127});
  check("input", h.render(), "3 on c0 k60 v1.000");
  check("output", h.send({on(5, 1, 61)}), "5:913d7f");
  bool same = true;
  for (size_t c = 0; c < h.audio.size(); ++c) same = same && h.audio[c][kFrames - 1] == (float)c + 1;
  check("audio passes", same && h.audio.size() == 6);
}

// A component that was described without the nodes its instance has ports for.
void placeholder()
{
  check("described without nodes", nodes("changing"), "");
  Host h("changing");
  check("renders", h.render(), "");
  check("sends into nothing", h.send({on(0, 0, 60), midi(1, 0xB0, 1, 2), sysex(2, dump(600))}), "");
  check("which is not an error", results(), "111");
  h.send(std::vector<std::function<bool(const clap_output_events_t *)>>(600, midi(0, 0xB0, 1, 1)));
  check("however much it is", results(), std::string(600, '1'));
  toSend = {on(0, 0, 60), off(0, 0, 60)};
  h.flush();
  h.reset();
  h.restart();
  check("still renders", h.render(), "");
}

// --------------------------------------------------------------------------- input

void inputCLAP()
{
  Host h("clap");
  h.midi(0, {0x92, 60, 127});
  h.midi(10, {0xA2, 60, 127});
  h.midi(20, {0x92, 60, 0});
  h.midi(30, {0x82, 61, 64});
  check("notes and key pressure are typed", h.render(),
        "0 on c2 k60 v1.000 | 10 pressure c2 k60 1.000 | 20 off c2 k60 v0.000 | 30 off c2 k61 v0.504");
  h.midi(1, {0xB2, 64, 127});
  h.midi(2, {0xE2, 0, 80});
  h.midi(3, {0xD2, 5});
  h.midi(4, {0xC2, 6});
  h.midi(5, {0xB2, 123, 0});
  h.midi(6, {0xF8});
  check("the rest stays MIDI, which the port takes", h.render(),
        "1 midi b2407f | 2 midi e20050 | 3 midi d20500 | 4 midi c20600 | 5 midi b27b00 | 6 midi f80000");
}

void inputCLAPOnly()
{
  Host h("clap-only");
  h.midi(0, {0xE0, 0x7F, 0x7F});
  h.midi(0, {0xD0, 127});
  h.midi(5, {0x90, 60, 127});
  check("bend and pressure become expressions, for new notes too", h.render(),
        "0 tuning c0 k-1 2.000 | 0 pressure c0 k-1 1.000 | 5 on c0 k60 v1.000 | "
        "5 tuning c0 k60 2.000 | 5 pressure c0 k60 1.000");
  h.midi(1, {0xB0, 120, 0});
  h.midi(2, {0xB0, 123, 0});
  h.midi(3, {0xB0, 64, 0});
  h.midi(4, {0xF8});
  check("all sound off and all notes off", h.render(),
        "1 choke c0 k-1 v0.000 | 2 off c0 k-1 v0.000 | 3 midi b04000");
  h.restart();
  h.midi(0, {0x90, 62, 127});
  check("the bend outlives a restart", h.render(),
        "0 on c0 k62 v1.000 | 0 tuning c0 k62 2.000 | 0 pressure c0 k62 1.000");
  h.reset();
  h.midi(0, {0x90, 62, 127});
  check("and a reset, as the host does not send it again", h.render(),
        "0 on c0 k62 v1.000 | 0 tuning c0 k62 2.000 | 0 pressure c0 k62 1.000");
}

void inputMIDI()
{
  Host h("midi");
  h.midi(0, {0x90, 60, 100});
  h.midi(1, {0xA0, 60, 1});
  h.midi(2, {0x90, 60, 0});
  h.midi(3, {0xF2, 1, 2});
  h.midi(4, {0xF4});
  check("everything is MIDI", h.render(),
        "0 midi 903c64 | 1 midi a03c01 | 2 midi 903c00 | 3 midi f20102");

  Host mpe("mpe");
  mpe.midi(0, {0x91, 60, 100});
  mpe.midi(1, {0xE1, 1, 2});
  check("for MPE too", mpe.render(), "0 midi 913c64 | 1 midi e10102");
}

void inputMIDI2()
{
  Host h("midi2");
  h.midi(0, {0x91, 60, 127});
  h.midi(1, {0xB1, 0, 2});
  h.midi(2, {0xB1, 32, 3});
  h.midi(3, {0xC1, 5});
  h.midi(4, {0xF8});
  h.midi(5, {0xF0, 1, 2, 3, 0xF7});
  h.midi(6, {0x91, 60, 0});
  check("MIDI 2.0 events", h.render(),
        "0 midi2 40913c00 ffff0000 | 3 midi2 40c10001 05000203 | 4 midi2 10f80000 00000000 | "
        "5 sysex f0010203f7 | 6 midi2 40813c00 00000000");
}

void inputPorts()
{
  Host h("two-ports");
  h.midi(0, {0x90, 60, 127});
  h.midi(1, {0xB0, 1, 2});
  h.midi(2, {0xF0, 1, 0xF7});
  check("the port with MIDI", h.render(),
        "0 on c0 k60 v1.000 port1 | 1 midi b00102 port1 | 2 sysex f001f7 port1");

  Host second("second-clap-port");
  second.midi(0, {0xE0, 0x7F, 0x7F});
  second.midi(1, {0x90, 60, 127});
  second.midi(2, {0xB0, 121, 0});
  check("expressions name the port", second.render(),
        "0 tuning c0 k-1 2.000 port1 | 1 on c0 k60 v1.000 port1 | 1 tuning c0 k60 2.000 port1 | "
        "2 midi b07900 port1 | 2 tuning c0 k-1 0.000 port1");

  Host info("info");
  info.midi(0, {0x90, 60, 127});
  check("aax-info", info.render(), "0 on c0 k60 v1.000");

  Host none("info-no-input");
  none.midi(0, {0x90, 60, 127});
  check("aax-info names an input the plugin does not have", none.render(), "");
  check("its output works", none.send({midi(0, 0x90, 1, 2)}), "0:900102");
}

void inputSysEx()
{
  Host h("midi");
  h.midi(7, dump(4104));  // a DX7 bank
  check("a bank dump", h.render(), "7 sysex of 4104");
  h.midi(1, dump(65536));
  check("the longest", h.render(), "1 sysex of 65536");
  h.midi(1, dump(65537));
  h.midi(2, {0x90, 60, 1});
  check("a longer one is left out, and nothing else", h.render(), "2 midi 903c01");
  for (uint32_t i = 0; i < 5; ++i) h.midi(i, dump(4104));
  check("five in one render", h.render(),
        "0 sysex of 4104 | 1 sysex of 4104 | 2 sysex of 4104 | 3 sysex of 4104 | 4 sysex of 4104");

  h.midi(500, {0xF0, 1, 2, 3});
  check("the start of one", h.render(), "");
  h.midi(4, {0xF8});
  h.midi(5, {4, 0xF7});
  check("its end in the next render, with a clock in between", h.render(),
        "0 sysex f001020304f7 | 4 midi f80000");
}

void inputOverflow()
{
  for (const char *plugin : {"midi", "clap-only", "midi2"})
  {
    Host h(plugin);
    for (uint32_t i = 0; i < 9000; ++i) h.midi(i / 20, {0xB0, 1, (uint8_t)(i & 0x7F)});
    for (uint8_t key = 0; key < 128; ++key) h.midi(500, {0x80, key, 0});
    h.midi(501, {0xB0, 64, 0});
    h.render();
    check(plugin, format("%zu", received.size()), "8321");
    check("the note offs are there",
          received.size() > 1 && received[received.size() - 2].substr(0, 4) == "500 ");
    check("and the pedal", received.back().substr(0, 4), "501 ");
  }

  // the most expressions there can be
  Host h("clap-only");
  h.midi(0, {0xE0, 0, 0});
  h.midi(0, {0xD0, 1});
  for (uint32_t i = 0; i < 9000; ++i) h.midi(1, {0x90, (uint8_t)(i & 0x7F), 1});
  h.render();
  check("every note has its expressions", format("%zu", received.size()), format("%d", 2 + 8190 * 3));
}

void inputTiming()
{
  Host h("midi");
  h.midi(9, {0xB0, 1, 1});
  h.midi(3, {0xB0, 1, 2});
  h.midi(9, {0x90, 60, 3});
  h.midi(9, {0x80, 60, 0});
  h.midi(3, {0xB0, 1, 4});
  check("sorted by time, otherwise as they came", h.render(),
        "3 midi b00102 | 3 midi b00104 | 9 midi b00101 | 9 midi 903c03 | 9 midi 803c00");
  h.midi(511, {0xB0, 1, 1});
  h.midi(512, {0xB0, 1, 2});
  h.midi(0xFFFFFFFF, {0xB0, 1, 3});
  check("times stay inside the block", h.render(),
        "511 midi b00101 | 511 midi b00102 | 511 midi b00103");
  h.effect->UpdateParameterNormalizedValue(createAAXId(7).c_str(), 0.5, AAX_eUpdateSource_Unspecified);
  h.midi(0, {0x90, 60, 3});
  check("parameters come before the notes", h.render(), "0 param | 0 midi 903c03");
}

// -------------------------------------------------------------------------- output

void outputNotes()
{
  Host h("clap");
  check("velocities",
        h.send({on(1, 0, 60, 0.001), on(2, 0, 61, 0), on(3, 0, 62, 1.5), on(4, 0, 63, 0.5),
                off(5, 0, 60, 2.0), off(6, 0, 61, -1.0), off(7, 0, 62), off(8, 0, 63, 0.5)}),
        "1:903c01 | 2:903d01 | 3:903e7f | 4:903f40 | 5:803c7f | 6:803d00 | 7:803e00 | 8:803f40");
  bool exact = true;
  for (int v = 1; v < 128; ++v)
  {
    exact = exact && h.send({on(0, 0, 60, (float)v / 127.f), off(0, 0, 60)}) ==
                         format("0:903c%02x | 0:803c00", v);
  }
  check("every velocity comes back", exact);
  check("note on needs an address", h.send({on(0, -1, 60), on(0, 0, -1), on(0, 16, 60)}), "");
  check("NOTE_END is not for the host", h.send({note(CLAP_EVENT_NOTE_END, 0, 0, 60, 0)}), "");
  check("accepted", results(), "1");
}

void outputWildcards()
{
  Host h("clap");
  h.send({on(0, 2, 60, 1, 5), on(0, 3, 60, 1, 6), on(0, 2, 64, 1, 7)});
  check("any channel", h.send({off(1, -1, 60)}), "1:823c00 | 1:833c00");
  check("nothing left of it", h.send({off(1, -1, 60)}), "");
  check("by id", h.send({off(1, -1, -1, 0, 7)}), "1:824000");

  h.send({on(0, 0, 60), on(0, 0, 61), on(0, 1, 62)});
  check("any key", h.send({off(3, 0, -1, 1)}), "3:803c7f | 3:803d7f");
  check("choke", h.send({choke(4, 1, 62)}), "4:813e00");
  h.send({on(0, 0, 60), midi(0, 0x95, 61, 1), midi2(0, 0x40963e00, 0xFFFF0000)});
  check("choke all, however they were sent", h.send({choke(4, -1, -1)}),
        "4:803c00 | 4:853d00 | 4:863e00");
  check("an unknown note is passed on", h.send({off(4, 1, 9)}), "4:810900");

  h.send({on(0, 0, 60, 1, -1, 0), on(0, 0, 61, 1, -1, 1)});
  check("of one port", h.send({off(1, -1, -1, 0, -1, 1)}), "1:803d00");
}

void outputExpressions()
{
  Host h("clap");
  h.send({on(0, 3, 60, 1, 5)});
  check("pressure, tuning",
        h.send({expression(1, CLAP_NOTE_EXPRESSION_PRESSURE, 3, 60, -1, 64 / 127.f),
                expression(2, CLAP_NOTE_EXPRESSION_PRESSURE, 3, -1, -1, 1),
                expression(3, CLAP_NOTE_EXPRESSION_TUNING, 3, 60, -1, 2),
                expression(4, CLAP_NOTE_EXPRESSION_TUNING, 3, 60, -1, 0),
                expression(5, CLAP_NOTE_EXPRESSION_PAN, 3, 60, -1, 0)}),
        "1:a33c40 | 2:d37f | 3:e37f7f | 4:e30040");
  check("accepted", results(), "11111");
  check("by id", h.send({expression(1, CLAP_NOTE_EXPRESSION_PRESSURE, -1, -1, 5, 1)}), "1:a33c7f");
}

void outputMIDI()
{
  Host h("midi");
  check("channel messages",
        h.send({midi(0, 0xB0, 1, 2), midi(1, 0xB0, 64, 127), midi(2, 0xC0, 5, 9), midi(3, 0xD0, 6, 9),
                midi(4, 0xE0, 1, 2), midi(5, 0xA0, 60, 3), midi(6, 0xB0, 0, 1), midi(7, 0xB0, 123, 0)}),
        "0:b00102 | 1:b0407f | 2:c005 | 3:d006 | 4:e00102 | 5:a03c03 | 6:b00001 | 7:b07b00");
  check("system messages", h.send({midi(0, 0xF8), midi(1, 0xF2, 1, 2), midi(2, 0xF4), midi(3, 0x12)}),
        "0:f8 | 1:f20102");
  check("accepted, all of them", results(), "1111");
}

void outputMIDI2()
{
  Host h("midi2");
  check("channel messages",
        h.send({midi2(0, 0x40903c00, 0x00010000), midi2(1, 0x40803c00, 0xFFFF0000), midi2(2, 0x20B00102),
                midi2(3, 0x10F80000)}),
        "0:903c01 | 1:803c7f | 2:b00102 | 3:f8");
  check("program change", h.send({midi2(0, 0x40C10000, 0x05000203)}), "0:c105");
  check("with its bank", h.send({midi2(0, 0x40C10001, 0x05000203)}), "0:b10002 | 0:b12003 | 0:c105");
  check("SysEx7", h.send({midi2(0, 0x30160102, 0x03040506), midi2(1, 0x31010900), midi2(2, 0x30310700)}),
        "1:f009f7 | 2:f0010203 | 2:04050607 | 2:f7");
  check("other types", h.send({midi2(0, 0x50000000), midi2(0, 0xD0000000)}), "");
  check("accepted", results(), "11");
}

void outputSysEx()
{
  Host h("midi");
  check("framed", h.send({sysex(1, {0xF0, 1, 2, 3, 4, 0xF7})}), "1:f0010203 | 1:04f7");
  check("not framed", h.send({sysex(1, {1, 2, 3}), sysex(2, {1, 2})}), "1:f0010203 | 1:f7 | 2:f00102f7");
  check("empty", h.send({sysex(1, {})}), "");
  h.send({sysex(9, dump(70001))});
  check("accepted", results(), "1");
  std::vector<uint8_t> all;
  toSend = {sysex(9, dump(70001))};
  h.render();
  for (const auto &p : h.output.posted) all.insert(all.end(), p.mData, p.mData + p.mLength);
  check("a long one", all == dump(70001));
  h.output.posted.clear();

  h.output.room = 1;
  check("no fragments after a refusal", h.send({sysex(1, dump(40))}), "1:f0111111");
  check("which is not for lack of room", results(), "1");
}

void outputRefused()
{
  Host h("midi");
  h.output.room = 1;
  check("one fits", h.send({on(0, 0, 60), on(1, 0, 61), midi(2, 0xB0, 1, 2)}), "0:903c7f");
  check("try_push tells about a note, not about what may never be taken", results(), "101");
  h.output.room = 0;
  check("a note off is refused", h.send({off(5, 0, 60)}), "");
  check("the plugin is told", results(), "0");
  h.output.room = -1;
  check("and the note is ended as soon as possible", h.send({}), "0:803c00");
  check("once", h.send({}), "");

  h.send({midi(0, 0x90, 60, 1)});
  h.output.room = 0;
  h.send({midi(5, 0x80, 60, 1)});
  h.output.room = -1;
  check("a new note is not ended by an old note off",
        h.send({}) + "; " + h.send({on(0, 0, 60), off(1, 0, 60)}), "0:803c00; 0:903c7f | 1:803c00");
}

void outputTiming()
{
  Host h("midi");
  check("times stay inside the block", h.send({midi(511, 0xB0, 0, 1), on(512, 0, 60), sysex(9999, {1})}),
        "511:b00001 | 511:903c7f | 511:f001f7");
}

void outputHangingNotes()
{
  Host h("midi");
  const auto hold = [&] { h.send({on(0, 0, 60), midi(1, 0x91, 61, 1)}); };
  const char *ended = "0:803c00 | 0:813d00";

  hold();
  h.restart();
  check("restart", h.send({on(0, 0, 60)}), std::string(ended) + " | 0:903c7f");
  check("once", h.send({}), "");
  check("a note after it is not affected", h.send({off(1, 0, 60)}), "1:803c00");

  hold();
  h.reset();
  check("reset", h.send({}), ended);

  hold();
  h.init(AAX_eComponentInstanceInitAction_RemovingInstance);
  check("stopped, in the render that is silent", h.send({}), ended);
  check("once", h.send({}), "");
  toSend.clear();
  h.init(AAX_eComponentInstanceInitAction_AddingNewInstance);

  hold();
  canStart = false;
  h.restart();
  check("a plugin that does not start again", h.send({}), ended);
  toSend = {on(0, 0, 64)};
  h.flush();
  check("it can still send a note", h.render() + h.takePosted(), "0:90407f");
  toSend.clear();
  canStart = true;
  h.restart();
  check("which ends with the next start", h.send({}), "0:804000");
}

// An instance without MIDI must not pay for it: a session can have hundreds of them.
void memory()
{
  components("no-notes");  // the scan
  const auto bytes = [](const char *plugin)
  {
    const size_t before = allocatedBytes;
    Host h(plugin);
    return allocatedBytes - before;
  };
  const size_t none = bytes("no-notes");
  printf("  bytes per instance: no-notes %zu, midi %zu, clap-only %zu\n", none, bytes("midi"),
         bytes("clap-only"));
  check("without note ports", none < 100000);
}

void outputFlush()
{
  Host h("midi");
  toSend = {on(5, 0, 60), sysex(6, {0xF0, 1, 0xF7}), off(7, 0, 60)};
  h.flush();
  check("accepted", results(), "111");
  check("nothing is posted outside a render", h.takePosted(), "");
  check("but at the start of the next one", h.send({on(3, 0, 61)}),
        "0:903c7f | 0:f001f7 | 0:803c00 | 3:903d7f");

  toSend = {on(0, 0, 62), off(0, 0, 61)};
  h.flush();
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  check("later only what ends a note", h.send({}), "0:803d00");

  toSend = {on(0, 0, 62)};
  h.flush();
  h.reset();
  check("not after a reset", h.send({}), "");

  toSend.assign(600, midi(0, 0xB0, 1, 1));
  h.flush();
  check("no more than fit", results(), std::string(512, '1') + std::string(88, '0'));
  h.send({});
}

void outputUnsupported()
{
  Host h("midi");
  const auto header = [](uint16_t space, uint16_t type)
  {
    return [=](const clap_output_events_t *out)
    {
      clap_event_note_t n = {};
      n.header = {sizeof(n), 0, space, type, 0};
      n.key = 60;
      return push(out, &n.header);
    };
  };
  check("another event space, and types for no host",
        h.send({header(7, CLAP_EVENT_NOTE_ON), header(0, CLAP_EVENT_TRANSPORT), header(0, 999)}), "");
  check("are accepted", results(), "111");

  Host none("no-notes");
  check("no output", none.send({on(0, 0, 60)}), "");
  check("accepts", results(), "1");
}

// ------------------------------------------------------------------------- threads

void threads()
{
  Host h("midi");
  recording = false;
  std::atomic<bool> stop{false};
  processed = 0;
  std::thread render(
      [&]
      {
        while (!stop)
        {
          h.midi(0, {0x90, 60, 1});
          h.midi(1, {0x80, 60, 1});
          h.renderOnly();
          std::this_thread::yield();
        }
      });
  for (int i = 0; i < 300; ++i)
  {
    toSend = {on(0, 0, i & 0x7F), sysex(0, {1, 2, 3})};
    h.flush();
    if (i % 3 == 0) h.restart();
    if (i % 3 == 1) h.reset();
    std::this_thread::yield();
  }
  while (processed < 10) std::this_thread::yield();
  stop = true;
  render.join();
  recording = true;
  check("rendered", processed >= 10);
}

const struct
{
  const char *name;
  void (*run)();
} kTests[] = {
    {"description", description},
    {"note-effect", noteEffect},
    {"placeholder", placeholder},
    {"input-clap", inputCLAP},
    {"input-clap-only", inputCLAPOnly},
    {"input-midi", inputMIDI},
    {"input-midi2", inputMIDI2},
    {"input-ports", inputPorts},
    {"input-sysex", inputSysEx},
    {"input-overflow", inputOverflow},
    {"input-timing", inputTiming},
    {"output-notes", outputNotes},
    {"output-wildcards", outputWildcards},
    {"output-expressions", outputExpressions},
    {"output-midi", outputMIDI},
    {"output-midi2", outputMIDI2},
    {"output-sysex", outputSysEx},
    {"output-refused", outputRefused},
    {"output-timing", outputTiming},
    {"output-hanging-notes", outputHangingNotes},
    {"output-flush", outputFlush},
    {"memory", memory},
    {"output-unsupported", outputUnsupported},
    {"threads", threads},
};

}  // namespace

int main(int argc, const char *argv[])
{
  for (const auto &t : kTests)
  {
    if (argc > 1 && strcmp(argv[1], t.name) != 0) continue;
    const int before = failures;
    printf("%s\n", t.name);
    fflush(stdout);
    allocations = 0;
    t.run();
    check("no allocation in a render", format("%d", allocations.load()), "0");
    if (failures == before) printf("  ok\n");
  }
  printf("%d checks, %d failed\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
