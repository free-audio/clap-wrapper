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
constexpr AudioUnitParameterID ordinaryParam = 1, bypassParam = 2;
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
  bool (*requestEdit)() = nullptr;
  double time = 0;

  ~Fixture()
  {
    if (unit) AudioComponentInstanceDispose(unit);
    if (library) dlclose(library);
    if (bundle) CFRelease(bundle);
  }

  void open(const char *path, const std::string &name)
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
        std::string(path) + "/Contents/PlugIns/" + name + ".clap/Contents/MacOS/" + name;
    library = dlopen(embedded.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) throw std::runtime_error(dlerror());
    readTrace = reinterpret_cast<decltype(readTrace)>(dlsym(library, "read_trace"));
    requestEdit = reinterpret_cast<decltype(requestEdit)>(dlsym(library, "request_edit"));
    require(readTrace && requestEdit, "fixture observer exports");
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

struct PropertyRead
{
  UInt32 value = 99;
  UInt32 bytes = sizeof(value);
  OSStatus status = noErr;

  bool is(UInt32 expected) const
  {
    return status == noErr && bytes == sizeof(value) && value == expected;
  }
};

PropertyRead readProperty(AudioUnit unit)
{
  PropertyRead property;
  property.status = AudioUnitGetProperty(unit, bypass, global, 0, &property.value, &property.bytes);
  return property;
}

struct Listener
{
  AudioUnit unit;
  unsigned calls = 0;
  unsigned wrongAddress = 0;
  PropertyRead last;

  explicit Listener(AudioUnit au) : unit(au)
  {
    check(AudioUnitAddPropertyListener(unit, bypass, notify, this), "register bypass listener");
  }

  ~Listener()
  {
    AudioUnitRemovePropertyListenerWithUserData(unit, bypass, notify, this);
  }

  static void notify(void *context, AudioUnit unit, AudioUnitPropertyID property, AudioUnitScope scope,
                     AudioUnitElement element)
  {
    auto &listener = *static_cast<Listener *>(context);
    ++listener.calls;
    if (unit != listener.unit || property != bypass || scope != global || element != 0)
      ++listener.wrongAddress;
    listener.last = readProperty(unit);
  }
};

OSStatus setBypass(AudioUnit unit, UInt32 value)
{
  return AudioUnitSetProperty(unit, bypass, global, 0, &value, sizeof(value));
}

bool inspect(const char *phase, AudioUnit unit, bool supported)
{
  UInt32 bytes = 0;
  Boolean writable = false;
  const auto info = AudioUnitGetPropertyInfo(unit, bypass, global, 0, &bytes, &writable);
  const auto property = readProperty(unit);
  const bool pass = supported ? info == noErr && bytes == sizeof(UInt32) && writable && property.is(0)
                              : info == kAudioUnitErr_InvalidProperty &&
                                    property.status == kAudioUnitErr_InvalidProperty;
  std::printf("%s %s info=%d bytes=%u writable=%d get=%d value=%u\n", pass ? "PASS" : "FAIL", phase,
              info, bytes, writable, property.status, property.value);
  return pass;
}

float readParam(AudioUnit unit, AudioUnitParameterID id)
{
  float value = -1;
  check(AudioUnitGetParameter(unit, id, global, 0, &value), "read AU parameter");
  return value;
}

void idle()
{
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.5, false);
}

bool unsupported(Fixture &fixture)
{
  Listener listener(fixture.unit);
  bool contract = true;
  for (const bool initialized : {false, true})
  {
    if (initialized)
    {
      const auto before = fixture.snapshot();
      const auto notifications = listener.calls;
      check(AudioUnitInitialize(fixture.unit), "initialize unsupported AU");
      const auto after = fixture.snapshot();
      const bool pass = after.activations == before.activations + 1 &&
                        after.inputEvents == before.inputEvents && after.resets == before.resets &&
                        after.processes == before.processes && listener.calls == notifications;
      contract &= pass;
      std::printf("%s unsupported activation notifications=%u input-events=%u resets=%u\n",
                  pass ? "PASS" : "FAIL", listener.calls - notifications,
                  after.inputEvents - before.inputEvents, after.resets - before.resets);
    }
    const auto phase = initialized ? "active" : "pre-init";
    contract &= inspect(phase, fixture.unit, false);
    unsigned index = 0;
    for (const UInt32 value : {0U, 1U, 0U})
    {
      const auto before = fixture.snapshot();
      const auto notifications = listener.calls;
      const auto status = setBypass(fixture.unit, value);
      if (initialized) fixture.render();
      const auto after = fixture.snapshot();
      const bool pass = status == kAudioUnitErr_InvalidProperty && listener.calls == notifications &&
                        after.inputEvents == before.inputEvents && after.resets == before.resets &&
                        after.processes == before.processes + (initialized ? 1U : 0U);
      contract &= pass;
      std::printf(
          "%s %s set[%u]=%u status=%d notifications=%u listener-get=%d events=%u resets=%u renders=%u\n",
          pass ? "PASS" : "FAIL", phase, index++, value, status, listener.calls - notifications,
          listener.last.status, after.inputEvents - before.inputEvents, after.resets - before.resets,
          after.processes - before.processes);
    }
  }

  const auto beforeIdle = fixture.snapshot();
  const auto notifications = listener.calls;
  idle();
  const auto afterIdle = fixture.snapshot();
  const bool settled = listener.calls == notifications && afterIdle.inputEvents == 0 &&
                       afterIdle.bypassEvents == 0 && afterIdle.badFlushContext == 0 &&
                       afterIdle.resets == beforeIdle.resets && listener.wrongAddress == 0;
  contract &= settled;
  std::printf(
      "%s unsupported idle notifications=%u total-notifications=%u input-events=%u total-resets=%u\n",
      settled ? "PASS" : "FAIL", listener.calls - notifications, listener.calls, afterIdle.inputEvents,
      afterIdle.resets);

  const auto beforeControl = fixture.snapshot();
  check(AudioUnitSetParameter(fixture.unit, ordinaryParam, global, 0, 0.75F, 0),
        "write ordinary AU parameter");
  const float cache = readParam(fixture.unit, ordinaryParam);
  fixture.render();
  const auto afterWrite = fixture.snapshot();
  const bool ordinary = cache == 0.75F && afterWrite.ordinaryValue == 0.75 &&
                        afterWrite.inputEvents == beforeControl.inputEvents + 1 &&
                        afterWrite.bypassEvents == beforeControl.bypassEvents &&
                        afterWrite.processes == beforeControl.processes + 1 &&
                        listener.calls == notifications;
  check(AudioUnitReset(fixture.unit, global, 0), "explicit public Reset");
  const auto afterReset = fixture.snapshot();
  const bool reset = afterReset.resets == afterWrite.resets + 1 &&
                     afterReset.inputEvents == afterWrite.inputEvents && listener.calls == notifications;
  std::printf("%s ordinary cache=%g CLAP=%g input-events=%u bypass-events=%u\n",
              ordinary ? "PASS" : "FAIL", cache, afterWrite.ordinaryValue,
              afterWrite.inputEvents - beforeControl.inputEvents,
              afterWrite.bypassEvents - beforeControl.bypassEvents);
  std::printf("%s explicit Reset callbacks=%u\n", reset ? "PASS" : "FAIL",
              afterReset.resets - afterWrite.resets);
  std::printf("unsupported contract=%s ordinary=%s explicit Reset=%s\n", contract ? "PASS" : "FAIL",
              ordinary ? "PASS" : "FAIL", reset ? "PASS" : "FAIL");
  return contract && ordinary && reset;
}

bool supported(Fixture &fixture)
{
  Listener listener(fixture.unit);
  const bool initial = inspect("supported pre-init", fixture.unit, true);
  const auto before = fixture.snapshot();
  const auto status = setBypass(fixture.unit, 1);
  const auto cached = readProperty(fixture.unit);
  const auto beforeActivation = fixture.snapshot();
  const bool hostNotification = listener.calls == 1 && listener.last.is(1);
  check(AudioUnitInitialize(fixture.unit), "initialize supported AU");
  const auto active = fixture.snapshot();
  const bool host =
      status == noErr && cached.is(1) && readProperty(fixture.unit).is(1) &&
      readParam(fixture.unit, bypassParam) == 1.F && hostNotification && listener.calls == 1 &&
      beforeActivation.inputEvents == before.inputEvents &&
      active.activations == before.activations + 1 && active.inputEvents == before.inputEvents + 1 &&
      active.bypassEvents == before.bypassEvents + 1 &&
      active.inactiveBypassEvents == before.inactiveBypassEvents + 1 && active.badFlushContext == 0 &&
      active.bypassEventsAtActivation == 1 && active.bypassAtActivation == 1 &&
      active.resets == before.resets && active.processes == before.processes;
  std::printf(
      "%s supported pre-init write status=%d get=%d value=%u notifications=%u "
      "before-events=%u inactive-bypass-events=%u activation-events=%u activation-value=%g "
      "bad-flush-context=%u resets=%u processes=%u\n",
      host ? "PASS" : "FAIL", status, cached.status, cached.value, listener.calls,
      beforeActivation.inputEvents, active.inactiveBypassEvents, active.bypassEventsAtActivation,
      active.bypassAtActivation, active.badFlushContext, active.resets, active.processes);

  const auto beforeEdit = fixture.snapshot();
  const auto notifications = listener.calls;
  require(fixture.requestEdit(), "request a plugin-owned bypass edit");
  fixture.render();
  const auto afterRender = fixture.snapshot();
  const auto duringRenderNotifications = listener.calls;
  idle();
  const auto afterEdit = fixture.snapshot();
  const auto property = readProperty(fixture.unit);
  const auto parameter = readParam(fixture.unit, bypassParam);
  const bool edit =
      property.is(0) && parameter == 0.F && listener.calls == notifications + 1 &&
      duringRenderNotifications == notifications && listener.last.is(0) && listener.wrongAddress == 0 &&
      afterRender.edits == beforeEdit.edits + 1 && afterEdit.edits == afterRender.edits &&
      afterEdit.inputEvents == beforeEdit.inputEvents && afterEdit.resets == beforeEdit.resets &&
      afterEdit.processes == beforeEdit.processes + 1 && afterEdit.badFlushContext == 0;
  std::printf(
      "%s supported plugin edit get=%d value=%u parameter=%g edits=%u "
      "render-notifications=%u total-new-notifications=%u listener-get=%d listener-value=%u "
      "echo-events=%u resets=%u\n",
      edit ? "PASS" : "FAIL", property.status, property.value, parameter,
      afterEdit.edits - beforeEdit.edits, duringRenderNotifications - notifications,
      listener.calls - notifications, listener.last.status, listener.last.value,
      afterEdit.inputEvents - beforeEdit.inputEvents, afterEdit.resets - beforeEdit.resets);
  std::printf("supported info/get=%s pre-init write=%s plugin edit=%s\n", initial ? "PASS" : "FAIL",
              host ? "PASS" : "FAIL", edit ? "PASS" : "FAIL");
  return initial && host && edit;
}
}  // namespace

int main(int argc, char **argv)
try
{
  require(argc == 3, "usage: probe supported|unsupported /path/bypass-*.component");
  const std::string mode = argv[1];
  require(mode == "supported" || mode == "unsupported", "unknown bypass mode");
  Fixture fixture;
  fixture.open(argv[2], "bypass-" + mode);
  const bool pass = mode == "supported" ? supported(fixture) : unsupported(fixture);
  check(AudioUnitUninitialize(fixture.unit), "uninitialize AU");
  return pass ? 0 : 1;
}
catch (const std::exception &error)
{
  std::fprintf(stderr, "bypass fixture setup: %s\n", error.what());
  return 2;
}
