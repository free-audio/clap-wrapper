#ifdef CLASSINFO_LOAD_STATUS_CLAP
#include <clap/clap.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <new>

namespace
{
struct Fixture
{
  clap_plugin_t plugin;
  // The saved bytes report the number of load calls and the last accepted value.
  std::array<unsigned char, 2> state{};
};

Fixture &fixture(const clap_plugin_t *plugin)
{
  return *static_cast<Fixture *>(plugin->plugin_data);
}

const clap_plugin_state_t state{[](const clap_plugin_t *plugin, const clap_ostream_t *out)
                                {
                                  const auto &bytes = fixture(plugin).state;
                                  return out->write(out, bytes.data(), bytes.size()) == bytes.size();
                                },
                                [](const clap_plugin_t *plugin, const clap_istream_t *in)
                                {
                                  auto &bytes = fixture(plugin).state;
                                  ++bytes[0];
                                  unsigned char value{};
                                  if (in->read(in, &value, 1) != 1 || (value != 'N' && value != 'J'))
                                    return false;
                                  bytes[1] = value;
                                  return true;
                                }};

const clap_plugin_audio_ports_t ports{
    [](const clap_plugin_t *, bool input) -> uint32_t { return input ? 0 : 1; },
    [](const clap_plugin_t *, uint32_t index, bool input, clap_audio_port_info_t *info)
    {
      if (index != 0 || input) return false;
      *info = {};
      std::strcpy(info->name, "Stereo Output");
      info->flags = CLAP_AUDIO_PORT_IS_MAIN;
      info->channel_count = 2;
      info->port_type = CLAP_PORT_STEREO;
      info->in_place_pair = CLAP_INVALID_ID;
      return true;
    }};

const char *const features[]{CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
const clap_plugin_descriptor_t descriptor{CLAP_VERSION,
                                          "org.free-audio.classinfo-load-status",
                                          "ClassInfo Load Status",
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
    [](const clap_plugin_factory_t *, const clap_host_t *host, const char *id) -> const clap_plugin_t *
    {
      if (!clap_version_is_compatible(host->clap_version) || std::strcmp(id, descriptor.id))
        return nullptr;
      auto *instance = new (std::nothrow) Fixture{};
      if (!instance) return nullptr;
      instance->plugin = {&descriptor,
                          instance,
                          [](const clap_plugin_t *) { return true; },
                          [](const clap_plugin_t *plugin) { delete &fixture(plugin); },
                          [](const clap_plugin_t *, double, uint32_t, uint32_t) { return true; },
                          [](const clap_plugin_t *) {},
                          [](const clap_plugin_t *) { return true; },
                          [](const clap_plugin_t *) {},
                          [](const clap_plugin_t *) {},
                          [](const clap_plugin_t *, const clap_process_t *process) -> clap_process_status
                          {
                            const auto &output = process->audio_outputs[0];
                            for (uint32_t channel = 0; channel < output.channel_count; ++channel)
                              std::fill_n(output.data32[channel], process->frames_count, 0.0f);
                            return CLAP_PROCESS_CONTINUE;
                          },
                          [](const clap_plugin_t *, const char *id) -> const void *
                          {
                            if (std::strcmp(id, CLAP_EXT_STATE) == 0) return &state;
                            if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) return &ports;
                            return nullptr;
                          },
                          [](const clap_plugin_t *) {}};
      return &instance->plugin;
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};
#else
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace
{
template <typename Ref>
struct Retained
{
  Ref value;
  ~Retained()
  {
    if (value) CFRelease(value);
  }
};

struct Instance
{
  AudioUnit unit = nullptr;
  ~Instance()
  {
    if (unit) AudioComponentInstanceDispose(unit);
  }
};

void require(bool condition, const char *message)
{
  if (!condition) throw std::runtime_error(message);
}

void checkStatus(OSStatus status, const char *action)
{
  if (status != noErr)
    throw std::runtime_error(std::string(action) + " returned OSStatus " + std::to_string(status));
}

OSType componentCode(CFDictionaryRef registration, CFStringRef key)
{
  const auto value = static_cast<CFStringRef>(CFDictionaryGetValue(registration, key));
  UInt8 bytes[4]{};
  CFIndex size{};
  require(value &&
              CFStringGetBytes(value, CFRangeMake(0, CFStringGetLength(value)), kCFStringEncodingASCII,
                               0, false, bytes, sizeof(bytes), &size) == 4 &&
              size == 4 && CFStringGetLength(value) == 4,
          "invalid component code");
  return (OSType(bytes[0]) << 24) | (OSType(bytes[1]) << 16) | (OSType(bytes[2]) << 8) | bytes[3];
}

AudioComponent registerComponent(CFBundleRef bundle)
{
  require(bundle && CFBundleLoadExecutable(bundle), "loading fixture AU bundle failed");
  const auto info = CFBundleGetInfoDictionary(bundle);
  const auto components = static_cast<CFArrayRef>(CFDictionaryGetValue(info, CFSTR("AudioComponents")));
  require(components && CFArrayGetCount(components) == 1, "expected one AU registration");
  const auto registration = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(components, 0));
  const auto factoryName =
      static_cast<CFStringRef>(CFDictionaryGetValue(registration, CFSTR("factoryFunction")));
  require(factoryName, "missing AU factory name");
  const auto factory = reinterpret_cast<AudioComponentFactoryFunction>(
      CFBundleGetFunctionPointerForName(bundle, factoryName));
  require(factory, "missing AU factory");
  const AudioComponentDescription description{componentCode(registration, CFSTR("type")),
                                              componentCode(registration, CFSTR("subtype")),
                                              componentCode(registration, CFSTR("manufacturer")), 0, 0};
  const auto component = AudioComponentRegister(&description, CFSTR("Free Audio: ClassInfo Load Status"),
                                                0x00010000, factory);
  require(component, "registering fixture AU failed");
  return component;
}

CFDictionaryRef readClassInfo(AudioUnit unit)
{
  CFDictionaryRef dictionary = nullptr;
  UInt32 size = sizeof(dictionary);
  checkStatus(AudioUnitGetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0,
                                   &dictionary, &size),
              "reading ClassInfo");
  require(dictionary && CFGetTypeID(dictionary) == CFDictionaryGetTypeID(),
          "missing ClassInfo dictionary");
  return dictionary;
}

struct Case
{
  const char *name;
  const char *nativeData;
  const char *juceData;
  OSStatus status;
  unsigned loadCalls;
  unsigned char lastAccepted;
};

bool checkClassInfo(AudioUnit unit, bool juce, const Case &test, const char *lifecycle)
{
  const Retained<CFDictionaryRef> saved{readClassInfo(unit)};
  const Retained<CFMutableDictionaryRef> dictionary{
      CFDictionaryCreateMutableCopy(nullptr, 0, saved.value)};
  const auto setData = [dict = dictionary.value](CFStringRef key, const char *payload)
  {
    if (payload)
    {
      const Retained<CFDataRef> data{
          CFDataCreate(nullptr, reinterpret_cast<const UInt8 *>(payload), std::strlen(payload))};
      CFDictionarySetValue(dict, key, data.value);
    }
    else
      CFDictionaryRemoveValue(dict, key);
  };
  setData(CFSTR(kAUPresetDataKey), test.nativeData);
  setData(CFSTR("jucePluginState"), test.juceData);
  const auto status = AudioUnitSetProperty(unit, kAudioUnitProperty_ClassInfo, kAudioUnitScope_Global, 0,
                                           &dictionary.value, sizeof(dictionary.value));
  const Retained<CFDictionaryRef> result{readClassInfo(unit)};
  const auto stateKey = juce ? CFSTR("jucePluginState") : CFSTR(kAUPresetDataKey);
  const auto bytes = static_cast<CFDataRef>(CFDictionaryGetValue(result.value, stateKey));
  require(bytes && CFGetTypeID(bytes) == CFDataGetTypeID() && CFDataGetLength(bytes) == 2,
          "missing fixture state bytes");
  const auto *observed = CFDataGetBytePtr(bytes);
  const bool pass =
      status == test.status && observed[0] == test.loadCalls && observed[1] == test.lastAccepted;
  std::fprintf(pass ? stdout : stderr,
               "%s · %s · %s · %s · status %d (expected %d), loads %u (expected %u), last value %u "
               "(expected %u)\n",
               pass ? "PASS" : "FAIL", juce ? "JUCE" : "native", lifecycle, test.name, status,
               test.status, unsigned(observed[0]), test.loadCalls, unsigned(observed[1]),
               unsigned(test.lastAccepted));
  return pass;
}

bool runCases(AudioComponent component, bool juce, bool initialized)
{
  Instance instance;
  checkStatus(AudioComponentInstanceNew(component, &instance.unit), "opening fixture AU");
  if (initialized) checkStatus(AudioUnitInitialize(instance.unit), "initializing fixture AU");
  const char *lifecycle = initialized ? "initialized" : "pre-init";
  constexpr auto rejected = kAudioUnitErr_InvalidPropertyValue;
  const Case nativeCases[]{
      {"rejected", "!", "J", rejected, 1, 0},
      {"accepted", "N", "!", noErr, 2, 'N'},
      {"empty", "", "J", noErr, 2, 'N'},
  };
  const Case juceCases[]{
      {"rejected", "N", "!", rejected, 1, 0},
      {"accepted", "!", "J", noErr, 2, 'J'},
      {"empty", "N", "", noErr, 2, 'J'},
      {"native fallback rejected", "!", nullptr, rejected, 3, 'J'},
      {"native fallback accepted", "N", nullptr, noErr, 4, 'N'},
  };
  bool pass = true;
  if (juce)
  {
    for (const auto &test : juceCases)
      pass = checkClassInfo(instance.unit, true, test, lifecycle) && pass;
  }
  else
  {
    for (const auto &test : nativeCases)
      pass = checkClassInfo(instance.unit, false, test, lifecycle) && pass;
  }
  if (initialized) checkStatus(AudioUnitUninitialize(instance.unit), "uninitializing fixture AU");
  return pass;
}
}  // namespace

int main(int argc, char **argv)
{
  if (argc != 3 || (std::strcmp(argv[2], "WRAPPER") && std::strcmp(argv[2], "JUCE")))
  {
    std::fprintf(stderr, "Usage: classinfo-load-status <component path> <WRAPPER|JUCE>\n");
    return 2;
  }
  try
  {
    const Retained<CFURLRef> url{CFURLCreateFromFileSystemRepresentation(
        nullptr, reinterpret_cast<const UInt8 *>(argv[1]), std::strlen(argv[1]), true)};
    require(url.value, "invalid component path");
    const Retained<CFBundleRef> bundle{CFBundleCreate(nullptr, url.value)};
    const auto component = registerComponent(bundle.value);
    const bool juce = std::strcmp(argv[2], "JUCE") == 0;
    const bool preInitPassed = runCases(component, juce, false);
    const bool initializedPassed = runCases(component, juce, true);
    return preInitPassed && initializedPassed ? 0 : 1;
  }
  catch (const std::exception &error)
  {
    std::fprintf(stderr, "ClassInfo test setup failed: %s\n", error.what());
    return 2;
  }
}
#endif
