#include "observation.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace
{
constexpr auto global = kAudioUnitScope_Global;
constexpr auto bypass = kAudioUnitProperty_BypassEffect;
constexpr UInt32 frames = 64;

void require(bool condition, const char *message)
{
  if (!condition) throw std::runtime_error(message);
}

void check(OSStatus status, const char *operation)
{
  if (status != noErr)
    throw std::runtime_error(std::string(operation) + " returned " + std::to_string(status));
}

OSType code(CFDictionaryRef registration, CFStringRef key)
{
  const auto value = static_cast<CFStringRef>(CFDictionaryGetValue(registration, key));
  char bytes[5]{};
  require(value && CFStringGetLength(value) == 4 &&
              CFStringGetCString(value, bytes, sizeof(bytes), kCFStringEncodingASCII),
          "invalid component code");
  OSType result = 0;
  for (int i = 0; i < 4; ++i) result = (result << 8U) | static_cast<UInt8>(bytes[i]);
  return result;
}

struct Fixture
{
  CFBundleRef bundle = nullptr;
  AudioUnit unit = nullptr;
  void *library = nullptr;
  void (*readTrace)(Trace *) = nullptr;
  double time = 0;

  ~Fixture()
  {
    if (unit) AudioComponentInstanceDispose(unit);
    if (library) dlclose(library);
    if (bundle) CFRelease(bundle);
  }

  void open(const char *path, const char *clapName)
  {
    const auto url = CFURLCreateFromFileSystemRepresentation(
        nullptr, reinterpret_cast<const UInt8 *>(path), std::strlen(path), true);
    require(url != nullptr, "create fixture URL");
    bundle = CFBundleCreate(nullptr, url);
    CFRelease(url);
    require(bundle && CFBundleLoadExecutable(bundle), "load built fixture component");
    const auto registrations = static_cast<CFArrayRef>(
        CFDictionaryGetValue(CFBundleGetInfoDictionary(bundle), CFSTR("AudioComponents")));
    require(registrations && CFArrayGetCount(registrations) == 1, "fixture registrations");
    const auto registration = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(registrations, 0));
    const auto exportName =
        static_cast<CFStringRef>(CFDictionaryGetValue(registration, CFSTR("factoryFunction")));
    require(exportName != nullptr, "fixture AU factory name");
    const auto factory = reinterpret_cast<AudioComponentFactoryFunction>(
        CFBundleGetFunctionPointerForName(bundle, exportName));
    require(factory != nullptr, "fixture AU factory export");
    const AudioComponentDescription description{code(registration, CFSTR("type")),
                                                code(registration, CFSTR("subtype")),
                                                code(registration, CFSTR("manufacturer")), 0, 0};
    const auto component =
        AudioComponentRegister(&description, CFSTR("Example: Bypass property"), 0x10000, factory);
    require(component != nullptr, "register fixture component in this process");
    check(AudioComponentInstanceNew(component, &unit), "instantiate AU");

    const auto embedded =
        std::string(path) + "/Contents/PlugIns/" + clapName + ".clap/Contents/MacOS/" + clapName;
    library = dlopen(embedded.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) throw std::runtime_error(dlerror());
    readTrace = reinterpret_cast<decltype(readTrace)>(dlsym(library, "read_trace"));
    require(readTrace != nullptr, "fixture observer export");
  }

  Trace snapshot() const
  {
    Trace trace{};
    readTrace(&trace);
    return trace;
  }

  void render()
  {
    std::array<std::array<float, frames>, 2> samples{};
    struct StereoBuffers
    {
      UInt32 count;
      AudioBuffer buffers[2];
    };
    static_assert(offsetof(StereoBuffers, buffers) == offsetof(AudioBufferList, mBuffers));
    StereoBuffers audio{
        2, {{1, sizeof(samples[0]), samples[0].data()}, {1, sizeof(samples[1]), samples[1].data()}}};
    AudioTimeStamp stamp{};
    stamp.mFlags = kAudioTimeStampSampleTimeValid;
    stamp.mSampleTime = time;
    AudioUnitRenderActionFlags flags = 0;
    check(AudioUnitRender(unit, &flags, &stamp, 0, frames, reinterpret_cast<AudioBufferList *>(&audio)),
          "render AU");
    time += frames;
  }
};

struct Listener
{
  AudioUnit unit;
  AudioUnitPropertyID property;
  unsigned calls = 0;

  Listener(AudioUnit au, AudioUnitPropertyID id) : unit(au), property(id)
  {
    check(AudioUnitAddPropertyListener(unit, property, notify, this), "register property listener");
  }

  ~Listener()
  {
    AudioUnitRemovePropertyListenerWithUserData(unit, property, notify, this);
  }

  static void notify(void *context, AudioUnit, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement)
  {
    ++static_cast<Listener *>(context)->calls;
  }
};

bool notificationControl(AudioUnit unit)
{
  constexpr auto property = kAudioUnitProperty_MaximumFramesPerSlice;
  Listener listener(unit, property);
  UInt32 framesPerSlice = 0;
  UInt32 size = sizeof(framesPerSlice);
  check(AudioUnitGetProperty(unit, property, global, 0, &framesPerSlice, &size), "read maximum frames");
  const UInt32 limit = framesPerSlice == 512 ? 1024 : 512;
  check(AudioUnitSetProperty(unit, property, global, 0, &limit, sizeof(limit)), "set maximum frames");
  std::printf("notification control callbacks=%u\n", listener.calls);
  return listener.calls == 1;
}

bool checkBypass(Fixture &fixture, Listener &listener, bool initialized)
{
  const auto phase = initialized ? "active" : "pre-init";
  UInt32 value = 0, size = sizeof(value);
  const auto info = AudioUnitGetPropertyInfo(fixture.unit, bypass, global, 0, &size, nullptr);
  size = sizeof(value);
  const auto get = AudioUnitGetProperty(fixture.unit, bypass, global, 0, &value, &size);
  std::printf("%s info=%d get=%d\n", phase, info, get);
  bool pass = info == kAudioUnitErr_InvalidProperty && get == kAudioUnitErr_InvalidProperty;

  for (const UInt32 requested : {0U, 1U, 0U})
  {
    const auto before = fixture.snapshot();
    const auto notifications = listener.calls;
    const auto status =
        AudioUnitSetProperty(fixture.unit, bypass, global, 0, &requested, sizeof(requested));
    if (initialized) fixture.render();
    const auto after = fixture.snapshot();
    const auto callbackCount = listener.calls - notifications;
    const auto eventCount = after.parameterEvents - before.parameterEvents;
    const auto resetCount = after.resets - before.resets;
    std::printf("%s set=%u status=%d notifications=%u events=%u resets=%u\n", phase, requested, status,
                callbackCount, eventCount, resetCount);
    pass &= status == kAudioUnitErr_InvalidProperty && callbackCount == 0 && eventCount == 0 &&
            resetCount == 0;
  }
  return pass;
}

bool run(Fixture &fixture)
{
  bool pass = notificationControl(fixture.unit);
  Listener listener(fixture.unit, bypass);
  pass &= checkBypass(fixture, listener, false);
  check(AudioUnitInitialize(fixture.unit), "initialize AU");
  pass &= checkBypass(fixture, listener, true);

  const auto before = fixture.snapshot();
  pass &= listener.calls == 0 && before.parameterEvents == 0 && before.resets == 0;
  check(AudioUnitReset(fixture.unit, global, 0), "explicit AU Reset");
  const auto resets = fixture.snapshot().resets - before.resets;
  std::printf("explicit Reset callbacks=%u\n", resets);
  pass &= resets == 1;
  check(AudioUnitUninitialize(fixture.unit), "uninitialize AU");
  std::printf("unsupported bypass: %s\n", pass ? "PASS" : "FAIL");
  return pass;
}
}  // namespace

int main(int argc, char **argv)
try
{
  require(argc == 3, "usage: bypass-property-probe component embedded-clap-name");
  Fixture fixture;
  fixture.open(argv[1], argv[2]);
  return run(fixture) ? 0 : 1;
}
catch (const std::exception &error)
{
  std::fprintf(stderr, "bypass fixture setup: %s\n", error.what());
  return 2;
}
