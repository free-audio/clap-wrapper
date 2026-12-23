// The AUv2 answers kAudioUnitProperty_TailTime with the CLAP's tail. The fixture
// is a silent instrument whose tail the runner sets; the runner reads the
// property through the public AudioUnit API.

#include <clap/clap.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace tailtime_test
{
struct Control
{
  bool hasTail;
  uint32_t samples;
  bool active;
  bool askedInactive;
};
}  // namespace tailtime_test

#ifdef TAILTIME_FIXTURE
namespace
{
tailtime_test::Control control{};

clap_process_status process(const clap_plugin_t *, const clap_process_t *data)
{
  const auto &output = data->audio_outputs[0];
  for (uint32_t c = 0; c < output.channel_count; ++c)
    std::fill_n(output.data32[c], data->frames_count, 0.F);
  return CLAP_PROCESS_CONTINUE;
}

const clap_plugin_tail_t tail{[](const clap_plugin_t *) -> uint32_t
                              {
                                if (!control.active) control.askedInactive = true;
                                return control.samples;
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
const clap_plugin_descriptor_t descriptor{
    CLAP_VERSION, "org.free-audio.tailtime-test", "Tail time test", "Free Audio", "", "", "", "1.0", "",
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
                               [](const clap_plugin_t *, double, uint32_t, uint32_t)
                               {
                                 control.active = true;
                                 return true;
                               },
                               [](const clap_plugin_t *) { control.active = false; },
                               [](const clap_plugin_t *) { return true; },
                               [](const clap_plugin_t *) {},
                               [](const clap_plugin_t *) {},
                               process,
                               [](const clap_plugin_t *, const char *extension) -> const void *
                               {
                                 if (std::strcmp(extension, CLAP_EXT_AUDIO_PORTS) == 0)
                                   return &audioPorts;
                                 if (std::strcmp(extension, CLAP_EXT_NOTE_PORTS) == 0) return &notePorts;
                                 if (std::strcmp(extension, CLAP_EXT_TAIL) == 0 && control.hasTail)
                                   return &tail;
                                 return nullptr;
                               },
                               [](const clap_plugin_t *) {}};
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};
// Every instance shares it; the runner keeps one instance alive at a time.
extern "C" CLAP_EXPORT tailtime_test::Control *tailtime_control()
{
  return &control;
}

#else
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>

#include <stdexcept>
#include <string>

namespace
{
using tailtime_test::Control;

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
  if (std::abs(actual - expected) < 1e-9) return;
  char message[160];
  std::snprintf(message, sizeof(message), "%s: expected %.6f s, got %.6f s", what, expected, actual);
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
  auto component = AudioComponentRegister(&description, CFSTR("Free Audio: Tail time test"), 1, factory);
  require(component != nullptr, "could not register the AUv2 in this process");
  return component;
}

struct Instance
{
  AudioUnit unit = nullptr;

  Instance(AudioComponent component, double sampleRate, bool initialize = true)
  {
    status(AudioComponentInstanceNew(component, &unit), "AudioComponentInstanceNew");
    status(AudioUnitSetProperty(unit, kAudioUnitProperty_SampleRate, kAudioUnitScope_Output, 0,
                                &sampleRate, sizeof(sampleRate)),
           "set SampleRate");
    if (initialize) status(AudioUnitInitialize(unit), "AudioUnitInitialize");
  }

  ~Instance()
  {
    if (unit) AudioComponentInstanceDispose(unit);
  }

  OSStatus tailInfo() const
  {
    UInt32 size = 0;
    Boolean writable = true;
    const auto result = AudioUnitGetPropertyInfo(unit, kAudioUnitProperty_TailTime,
                                                 kAudioUnitScope_Global, 0, &size, &writable);
    if (result == noErr) require(size == sizeof(Float64) && !writable, "unexpected TailTime info");
    return result;
  }

  OSStatus tail(Float64 &seconds) const
  {
    UInt32 size = sizeof(seconds);
    return AudioUnitGetProperty(unit, kAudioUnitProperty_TailTime, kAudioUnitScope_Global, 0, &seconds,
                                &size);
  }

  double tail() const
  {
    Float64 seconds = -1;
    status(tail(seconds), "get TailTime");
    return seconds;
  }
};

// The CLAP counts its tail in samples, the AU in seconds.
void tailInSeconds(AudioComponent component, Control *control)
{
  *control = {true, 48000, false, false};
  {
    Instance instance(component, 48000);
    status(instance.tailInfo(), "get TailTime info");
    requireValue(instance.tail(), 1.0, "48000 samples at 48 kHz");
    control->samples = 0;
    requireValue(instance.tail(), 0.0, "no tail");
    control->samples = INT32_MAX;
    require(std::isinf(instance.tail()), "INT32_MAX samples are an infinite tail");
  }
  *control = {true, 48000, false, false};
  Instance instance(component, 96000);
  requireValue(instance.tail(), 0.5, "48000 samples at 96 kHz");
}

// A host can set a sample rate of 0, at which samples have no length in seconds.
void tailAtZeroSampleRate(AudioComponent component, Control *control)
{
  *control = {true, 48000, false, false};
  Instance instance(component, 0);
  require(control->active, "the plugin was not activated at a sample rate of 0");
  requireValue(instance.tail(), 0.0, "48000 samples at a sample rate of 0");
  control->samples = 0;
  requireValue(instance.tail(), 0.0, "no tail at a sample rate of 0");
}

// An inactive plugin cannot count its tail in samples and is not asked.
void tailBeforeInitialize(AudioComponent component, Control *control)
{
  *control = {true, 48000, false, false};
  Instance instance(component, 48000, false);
  requireValue(instance.tail(), 0.0, "tail before AudioUnitInitialize");
  require(!control->askedInactive, "clap_plugin_tail.get() was called on an inactive plugin");
}

// Without clap.tail the property is refused.
void noTailExtension(AudioComponent component, Control *control)
{
  *control = {false, 48000, false, false};
  Instance instance(component, 48000);
  Float64 seconds = 0;
  require(instance.tailInfo() == kAudioUnitErr_InvalidProperty,
          "TailTime info was given for a CLAP without clap.tail");
  require(instance.tail(seconds) == kAudioUnitErr_InvalidProperty,
          "TailTime was given for a CLAP without clap.tail");
}
}  // namespace

int main(int argc, char **argv)
try
{
  require(argc == 3, "expected the built AUv2 bundle path and CLAP executable name");
  const auto component = loadComponent(argv[1]);
  const std::string executable =
      std::string(argv[1]) + "/Contents/PlugIns/tailtime-test.clap/Contents/MacOS/" + argv[2];
  auto image = dlopen(executable.c_str(), RTLD_NOW | RTLD_LOCAL);
  require(image != nullptr, "could not load the embedded CLAP");
  auto controlFn = reinterpret_cast<Control *(*)()>(dlsym(image, "tailtime_control"));
  require(controlFn != nullptr, "missing CLAP export");
  auto *control = controlFn();

  noTailExtension(component, control);
  tailInSeconds(component, control);
  tailAtZeroSampleRate(component, control);
  tailBeforeInitialize(component, control);

  dlclose(image);
  std::puts("tailtime: passed");
  return 0;
}
catch (const std::exception &error)
{
  std::fprintf(stderr, "tailtime: %s\n", error.what());
  return 1;
}
#endif
