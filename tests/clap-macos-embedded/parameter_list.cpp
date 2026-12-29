// A host may read the parameter list on a thread of its own while the plugin asks for a rescan,
// which makes the list anew: it gets the whole list, in the order the plugin gave, every time.

#include <clap/clap.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace
{
constexpr uint32_t count = 1000;
}

#ifdef PARAMETERLIST_FIXTURE
#include <clapwrapper/auv2.h>

namespace
{
const clap_plugin_params_t params{
    [](const clap_plugin_t *) { return count; },
    [](const clap_plugin_t *, uint32_t index, clap_param_info_t *info)
    {
      if (index >= count) return false;
      *info = {};
      info->id = index;
      std::snprintf(info->name, sizeof(info->name), "P%u", index);
      info->max_value = 1.0;
      return true;
    },
    [](const clap_plugin_t *, clap_id, double *value)
    {
      *value = 0.0;
      return true;
    },
    [](const clap_plugin_t *, clap_id, double value, char *display, uint32_t size)
    {
      std::snprintf(display, size, "%.3f", value);
      return true;
    },
    [](const clap_plugin_t *, clap_id, const char *, double *) { return false; },
    [](const clap_plugin_t *, const clap_input_events_t *, const clap_output_events_t *) {}};

// the last parameter first
const clap_plugin_auv2_param_ordering_t ordering{[](const clap_plugin_t *, size_t *order, size_t size)
                                                 {
                                                   for (size_t i = 0; i < size; ++i)
                                                     order[i] = size - 1 - i;
                                                   return true;
                                                 }};

const clap_host_t *pluginHost = nullptr;

const char *const features[]{CLAP_PLUGIN_FEATURE_INSTRUMENT, nullptr};
const clap_plugin_descriptor_t descriptor{CLAP_VERSION,
                                          "org.free-audio.parameterlist-test",
                                          "Parameter list test",
                                          "Free Audio",
                                          "",
                                          "",
                                          "",
                                          "1.0",
                                          "",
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
                           [](const clap_plugin_t *, const char *id) -> const void *
                           {
                             if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) return &params;
                             if (std::strcmp(id, CLAP_PLUGIN_AUV2_PARAM_ORDERING) == 0) return &ordering;
                             return nullptr;
                           },
                           [](const clap_plugin_t *) {}};
const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t *) -> uint32_t { return 1; },
    [](const clap_plugin_factory_t *, uint32_t index) { return index == 0 ? &descriptor : nullptr; },
    [](const clap_plugin_factory_t *, const clap_host_t *host, const char *id) -> const clap_plugin_t *
    {
      if (std::strcmp(id, descriptor.id) != 0) return nullptr;
      pluginHost = host;
      return &plugin;
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};
extern "C" CLAP_EXPORT void parameterlist_rescan()
{
  const auto *hostParams =
      static_cast<const clap_host_params_t *>(pluginHost->get_extension(pluginHost, CLAP_EXT_PARAMS));
  hostParams->rescan(pluginHost, CLAP_PARAM_RESCAN_INFO);
}

#else
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
void require(bool condition, const std::string &message)
{
  if (!condition) throw std::runtime_error(message);
}

void status(OSStatus result, const char *operation)
{
  require(result == noErr, std::string(operation) + " returned " + std::to_string(result));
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
      AudioComponentRegister(&description, CFSTR("Free Audio: Parameter list test"), 1, factory);
  require(component != nullptr, "could not register the AUv2 in this process");
  return component;
}

bool readsWholeList(AudioUnit unit)
{
  std::vector<AudioUnitParameterID> ids(count);
  UInt32 size = count * sizeof(AudioUnitParameterID);
  if (AudioUnitGetProperty(unit, kAudioUnitProperty_ParameterList, kAudioUnitScope_Global, 0, ids.data(),
                           &size) != noErr ||
      size != count * sizeof(AudioUnitParameterID))
    return false;
  for (uint32_t i = 0; i < count; ++i)
    if (ids[i] != count - 1 - i) return false;
  return true;
}
}  // namespace

int main(int argc, char **argv)
try
{
  require(argc == 3, "expected the built AUv2 bundle path and CLAP executable name");
  AudioUnit unit = nullptr;
  status(AudioComponentInstanceNew(loadComponent(argv[1]), &unit), "AudioComponentInstanceNew");
  status(AudioUnitInitialize(unit), "AudioUnitInitialize");
  require(readsWholeList(unit), "the list is wrong before any load");

  const std::string executable =
      std::string(argv[1]) + "/Contents/PlugIns/parameterlist-test.clap/Contents/MacOS/" + argv[2];
  auto image = dlopen(executable.c_str(), RTLD_NOW | RTLD_LOCAL);
  require(image != nullptr, "could not load the embedded CLAP");
  auto rescan = reinterpret_cast<void (*)()>(dlsym(image, "parameterlist_rescan"));
  require(rescan != nullptr, "missing CLAP export");

  std::atomic<bool> done{false};
  unsigned reads = 0, wrong = 0;
  std::thread reader(
      [&]
      {
        for (; !done; ++reads) wrong += readsWholeList(unit) ? 0 : 1;
      });
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < end) rescan();
  done = true;
  reader.join();
  require(wrong == 0, std::to_string(wrong) + " of " + std::to_string(reads) + " reads were not whole");

  AudioComponentInstanceDispose(unit);
  dlclose(image);
  std::puts("parameterlist: passed");
  return 0;
}
catch (const std::exception &error)
{
  std::fprintf(stderr, "parameterlist: %s\n", error.what());
  return 1;
}
#endif
