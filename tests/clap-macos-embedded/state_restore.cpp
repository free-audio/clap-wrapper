// A state load supersedes the parameter sets queued before it (#661). The
// fixture is a silent instrument with one parameter that it saves and loads;
// the runner drives the AUv2 through the public AudioUnit API with no run loop,
// so the wrapper's idle tick never runs and a unit that has rendered once
// counts as rendering for the rest of the test.

#include <clap/clap.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace staterestore_test
{
struct Observed
{
  double value;
  uint32_t noteOns;
};
constexpr clap_id paramId = 7;
}  // namespace staterestore_test

#ifdef STATERESTORE_FIXTURE
namespace
{
using staterestore_test::paramId;
staterestore_test::Observed observed{};

void applyEvents(const clap_input_events_t *input)
{
  for (uint32_t i = 0; i < input->size(input); ++i)
  {
    const auto *header = input->get(input, i);
    if (header->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
    if (header->type == CLAP_EVENT_PARAM_VALUE)
    {
      const auto *ev = reinterpret_cast<const clap_event_param_value_t *>(header);
      if (ev->param_id == paramId) observed.value = ev->value;
    }
    if (header->type == CLAP_EVENT_NOTE_ON) ++observed.noteOns;
  }
}

clap_process_status process(const clap_plugin_t *, const clap_process_t *data)
{
  applyEvents(data->in_events);
  const auto &output = data->audio_outputs[0];
  for (uint32_t c = 0; c < output.channel_count; ++c)
    std::fill_n(output.data32[c], data->frames_count, 0.F);
  return CLAP_PROCESS_CONTINUE;
}

const clap_plugin_params_t params{
    [](const clap_plugin_t *) -> uint32_t { return 1; },
    [](const clap_plugin_t *, uint32_t index, clap_param_info_t *info)
    {
      if (index != 0) return false;
      *info = {};
      info->id = paramId;
      info->flags = CLAP_PARAM_IS_AUTOMATABLE;
      std::strcpy(info->name, "Level");
      info->min_value = 0.0;
      info->max_value = 1.0;
      info->default_value = 0.0;
      return true;
    },
    [](const clap_plugin_t *, clap_id id, double *value)
    {
      if (id != paramId) return false;
      *value = observed.value;
      return true;
    },
    [](const clap_plugin_t *, clap_id, double value, char *display, uint32_t size)
    {
      std::snprintf(display, size, "%.3f", value);
      return true;
    },
    [](const clap_plugin_t *, clap_id, const char *display, double *value)
    {
      *value = std::strtod(display, nullptr);
      return true;
    },
    [](const clap_plugin_t *, const clap_input_events_t *in, const clap_output_events_t *)
    { applyEvents(in); }};

const clap_plugin_state_t state{
    [](const clap_plugin_t *, const clap_ostream_t *stream)
    { return stream->write(stream, &observed.value, sizeof(observed.value)) == sizeof(observed.value); },
    [](const clap_plugin_t *, const clap_istream_t *stream)
    {
      double value = 0;
      if (stream->read(stream, &value, sizeof(value)) != sizeof(value)) return false;
      observed.value = value;
      return true;
    }};

const clap_plugin_audio_ports_t audioPorts{
    [](const clap_plugin_t *, bool input) -> uint32_t { return input ? 0 : 1; },
    [](const clap_plugin_t *, uint32_t index, bool input, clap_audio_port_info_t *info)
    {
      if (input || index != 0) return false;
      *info = {};
      std::strcpy(info->name, "Stereo");
      info->flags = CLAP_AUDIO_PORT_IS_MAIN;
      info->channel_count = 2;
      info->port_type = CLAP_PORT_STEREO;
      info->in_place_pair = CLAP_INVALID_ID;
      return true;
    }};
const clap_plugin_note_ports_t notePorts{
    [](const clap_plugin_t *, bool input) -> uint32_t { return input ? 1 : 0; },
    [](const clap_plugin_t *, uint32_t index, bool input, clap_note_port_info_t *info)
    {
      if (!input || index != 0) return false;
      *info = {};
      std::strcpy(info->name, "Notes");
      info->supported_dialects = CLAP_NOTE_DIALECT_CLAP;
      info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
      return true;
    }};
const char *const features[]{CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
const clap_plugin_descriptor_t descriptor{CLAP_VERSION,
                                          "org.free-audio.staterestore-test",
                                          "State restore test",
                                          "Free Audio",
                                          "",
                                          "",
                                          "",
                                          "1.0",
                                          "",
                                          features};
const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t *) -> uint32_t { return 1; },
    [](const clap_plugin_factory_t *, uint32_t index) { return index == 0 ? &descriptor : nullptr; },
    [](const clap_plugin_factory_t *, const clap_host_t *, const char *id) -> const clap_plugin_t *
    {
      if (std::strcmp(id, descriptor.id) != 0) return nullptr;
      return new clap_plugin_t{&descriptor,
                               nullptr,
                               [](const clap_plugin_t *) { return true; },
                               [](const clap_plugin_t *plugin) { delete plugin; },
                               [](const clap_plugin_t *, double, uint32_t, uint32_t) { return true; },
                               [](const clap_plugin_t *) {},
                               [](const clap_plugin_t *) { return true; },
                               [](const clap_plugin_t *) {},
                               [](const clap_plugin_t *) {},
                               process,
                               [](const clap_plugin_t *, const char *extension) -> const void *
                               {
                                 if (std::strcmp(extension, CLAP_EXT_AUDIO_PORTS) == 0)
                                   return &audioPorts;
                                 if (std::strcmp(extension, CLAP_EXT_NOTE_PORTS) == 0) return &notePorts;
                                 if (std::strcmp(extension, CLAP_EXT_PARAMS) == 0) return &params;
                                 if (std::strcmp(extension, CLAP_EXT_STATE) == 0) return &state;
                                 return nullptr;
                               },
                               [](const clap_plugin_t *) {}};
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};
// Every instance shares it; the runner keeps one instance alive at a time.
extern "C" CLAP_EXPORT staterestore_test::Observed *staterestore_observed()
{
  return &observed;
}

#else
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>

#include <array>
#include <stdexcept>
#include <string>

namespace
{
using staterestore_test::Observed;
using staterestore_test::paramId;
constexpr UInt32 frames = 64;

void require(bool condition, const std::string &message)
{
  if (!condition) throw std::runtime_error(message);
}

void status(OSStatus result, const char *operation)
{
  require(result == noErr, std::string(operation) + " returned " + std::to_string(result));
}

void requireValue(double actual, double expected, const char *what)
{
  if (std::abs(actual - expected) < 1e-6) return;
  char message[160];
  std::snprintf(message, sizeof(message), "%s: expected %.3f, got %.3f", what, expected, actual);
  throw std::runtime_error(message);
}

AudioComponent loadComponent(const char *path)
{
  auto url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8 *>(path),
                                                     std::strlen(path), true);
  auto bundle = CFBundleCreate(nullptr, url);
  CFRelease(url);
  require(bundle && CFBundleLoadExecutable(bundle), "could not load the built AUv2 bundle");
  auto info = CFBundleGetInfoDictionary(bundle);
  auto registrations = static_cast<CFArrayRef>(CFDictionaryGetValue(info, CFSTR("AudioComponents")));
  require(registrations && CFArrayGetCount(registrations) == 1, "expected one AudioComponents entry");
  auto entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(registrations, 0));
  auto name = static_cast<CFStringRef>(CFDictionaryGetValue(entry, CFSTR("factoryFunction")));
  require(name != nullptr, "missing AUv2 factory name");
  auto factory =
      reinterpret_cast<AudioComponentFactoryFunction>(CFBundleGetFunctionPointerForName(bundle, name));
  require(factory != nullptr, "missing AUv2 factory export");
  const auto code = [entry](CFStringRef key)
  {
    auto value = static_cast<CFStringRef>(CFDictionaryGetValue(entry, key));
    char bytes[5]{};
    require(value && CFStringGetLength(value) == 4 &&
                CFStringGetCString(value, bytes, sizeof(bytes), kCFStringEncodingASCII),
            "invalid AudioComponents code");
    OSType result = 0;
    for (unsigned i = 0; i < 4; ++i) result = (result << 8U) | static_cast<uint8_t>(bytes[i]);
    return result;
  };
  const AudioComponentDescription description{code(CFSTR("type")), code(CFSTR("subtype")),
                                              code(CFSTR("manufacturer")), 0, 0};
  auto component =
      AudioComponentRegister(&description, CFSTR("Free Audio: State restore test"), 1, factory);
  require(component != nullptr, "could not register the AUv2 in this process");
  return component;
}

struct Instance
{
  AudioUnit unit = nullptr;
  double sampleTime = 0;

  explicit Instance(AudioComponent component, bool initialize = true)
  {
    status(AudioComponentInstanceNew(component, &unit), "AudioComponentInstanceNew");
    if (initialize) this->initialize();
  }

  ~Instance()
  {
    if (unit) AudioComponentInstanceDispose(unit);
  }

  void initialize() const
  {
    status(AudioUnitInitialize(unit), "AudioUnitInitialize");
  }

  void set(double value) const
  {
    status(AudioUnitSetParameter(unit, paramId, kAudioUnitScope_Global, 0,
                                 static_cast<AudioUnitParameterValue>(value), 0),
           "AudioUnitSetParameter");
  }

  double get() const
  {
    AudioUnitParameterValue value = -1;
    status(AudioUnitGetParameter(unit, paramId, kAudioUnitScope_Global, 0, &value),
           "AudioUnitGetParameter");
    return value;
  }

  void startNote() const
  {
    const MusicDeviceNoteParams note{2, 60.F, 100.F, {}};
    NoteInstanceID id = 0;
    status(MusicDeviceStartNote(unit, kMusicNoteEvent_Unused, 0, &id, 0, &note), "MusicDeviceStartNote");
  }

  CFPropertyListRef save() const
  {
    CFPropertyListRef state = nullptr;
    UInt32 size = sizeof(state);
    status(AudioUnitGetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &state,
                                &size),
           "get ClassInfo");
    return state;
  }

  void restore(CFPropertyListRef state) const
  {
    status(AudioUnitSetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0, &state,
                                sizeof(state)),
           "set ClassInfo");
  }

  void render()
  {
    std::array<float, frames> left{}, right{};
    struct StereoBufferList
    {
      UInt32 size;
      AudioBuffer buffers[2];
    };
    StereoBufferList buffers{2, {{1, sizeof(left), left.data()}, {1, sizeof(right), right.data()}}};
    AudioTimeStamp time{};
    time.mFlags = kAudioTimeStampSampleTimeValid;
    time.mSampleTime = sampleTime;
    sampleTime += frames;
    AudioUnitRenderActionFlags flags = 0;
    status(
        AudioUnitRender(unit, &flags, &time, 0, frames, reinterpret_cast<AudioBufferList *>(&buffers)),
        "AudioUnitRender");
  }
};

// A state that holds 0.25, saved from a unit that had rendered it.
CFPropertyListRef makeState(AudioComponent component, Observed *observed)
{
  Instance instance(component);
  instance.set(0.25);
  instance.render();
  requireValue(observed->value, 0.25, "state source");
  return instance.save();
}

// The bug: while the host renders, a set queued before the restore must not
// reach the plugin after it. Notes queued with it still do.
void restoreWhileRendering(AudioComponent component, CFPropertyListRef state, Observed *observed)
{
  Instance instance(component);
  instance.render();
  *observed = {};

  instance.set(0.75);
  instance.startNote();
  instance.restore(state);
  instance.render();

  requireValue(observed->value, 0.25, "rendering: plugin value after restore");
  requireValue(instance.get(), 0.25, "rendering: AU parameter after restore");
  require(observed->noteOns == 1, "rendering: the note queued before the restore was lost");
}

// Initialized but never rendered: the set is delivered before the load, which
// then overrides it.
void restoreWhileStopped(AudioComponent component, CFPropertyListRef state, Observed *observed)
{
  Instance instance(component);
  *observed = {};

  instance.set(0.75);
  instance.restore(state);
  requireValue(observed->value, 0.25, "stopped: plugin value after restore");
  instance.render();
  requireValue(observed->value, 0.25, "stopped: plugin value after the next render");
  requireValue(instance.get(), 0.25, "stopped: AU parameter after restore");
}

// Uninitialized: the set waits on the deactivated-state adapter and is
// delivered before the load.
void restoreUninitialized(AudioComponent component, CFPropertyListRef state, Observed *observed)
{
  Instance instance(component, false);
  *observed = {};

  instance.set(0.75);
  instance.restore(state);
  instance.initialize();
  instance.render();
  requireValue(observed->value, 0.25, "uninitialized: plugin value after restore");
  requireValue(instance.get(), 0.25, "uninitialized: AU parameter after restore");
}

// The plugin refuses the state: the host gets an error, and the set dropped for
// the load does not stay in the AU element.
void restoreRefusedWhileRendering(AudioComponent component, CFPropertyListRef state, Observed *observed)
{
  Instance instance(component);
  instance.render();
  *observed = {0.5, 0};

  auto refused = CFDictionaryCreateMutableCopy(nullptr, 0, static_cast<CFDictionaryRef>(state));
  const UInt8 tooShort = 0;
  auto data = CFDataCreate(nullptr, &tooShort, 1);
  CFDictionarySetValue(refused, CFSTR(kAUPresetDataKey), data);
  CFRelease(data);

  instance.set(0.75);
  const auto result = AudioUnitSetProperty(instance.unit, kAudioUnitProperty_ClassInfo,
                                           kAudioUnitScope_Global, 0, &refused, sizeof(refused));
  CFRelease(refused);
  require(result == kAudioUnitErr_InvalidPropertyValue,
          "refused: set ClassInfo returned " + std::to_string(result));
  requireValue(instance.get(), 0.5, "refused: AU parameter after restore");
  instance.render();
  requireValue(observed->value, 0.5, "refused: plugin value after restore");
}
}  // namespace

int main(int argc, char **argv)
try
{
  require(argc == 3, "expected the built AUv2 bundle path and CLAP executable name");
  const auto component = loadComponent(argv[1]);
  const std::string executable =
      std::string(argv[1]) + "/Contents/PlugIns/staterestore-test.clap/Contents/MacOS/" + argv[2];
  auto image = dlopen(executable.c_str(), RTLD_NOW | RTLD_LOCAL);
  require(image != nullptr, "could not load the embedded CLAP");
  auto observedFn = reinterpret_cast<Observed *(*)()>(dlsym(image, "staterestore_observed"));
  require(observedFn != nullptr, "missing CLAP export");
  auto *observed = observedFn();

  auto state = makeState(component, observed);
  restoreWhileRendering(component, state, observed);
  restoreWhileStopped(component, state, observed);
  restoreUninitialized(component, state, observed);
  restoreRefusedWhileRendering(component, state, observed);
  CFRelease(state);

  dlclose(image);
  std::puts("staterestore: passed");
  return 0;
}
catch (const std::exception &error)
{
  std::fprintf(stderr, "staterestore: %s\n", error.what());
  return 1;
}
#endif
