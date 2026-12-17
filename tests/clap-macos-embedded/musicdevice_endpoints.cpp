#include <clap/clap.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace musicdevice_test
{
struct CapturedEvent
{
  uint16_t type;
  uint32_t frame;
  int32_t id;
  int16_t port;
  int16_t channel;
  int16_t key;
  double value;
};

struct Capture
{
  std::array<CapturedEvent, 8> events;
  uint32_t size;
  bool invalid;
};
}  // namespace musicdevice_test

using musicdevice_test::Capture;
using musicdevice_test::CapturedEvent;

#ifdef MUSICDEVICE_FIXTURE
namespace
{
Capture capture{};
uint32_t preferredDialect = CLAP_NOTE_DIALECT_CLAP;

clap_process_status process(const clap_plugin_t *, const clap_process_t *data)
{
  const auto *input = data->in_events;
  for (uint32_t i = 0; i < input->size(input); ++i)
  {
    const auto *header = input->get(input, i);
    if (header->space_id != CLAP_CORE_EVENT_SPACE_ID || capture.size == capture.events.size())
    {
      capture.invalid = true;
      continue;
    }

    auto &event = capture.events[capture.size++];
    event.type = header->type;
    event.frame = header->time;
    if ((header->type == CLAP_EVENT_NOTE_ON || header->type == CLAP_EVENT_NOTE_OFF) &&
        header->size == sizeof(clap_event_note_t))
    {
      const auto &note = *reinterpret_cast<const clap_event_note_t *>(header);
      event = {header->type, header->time, note.note_id, note.port_index,
               note.channel, note.key,     note.velocity};
    }
    else if (header->type == CLAP_EVENT_NOTE_EXPRESSION &&
             header->size == sizeof(clap_event_note_expression_t))
    {
      const auto &expression = *reinterpret_cast<const clap_event_note_expression_t *>(header);
      if (expression.expression_id != CLAP_NOTE_EXPRESSION_TUNING) capture.invalid = true;
      event = {header->type,       header->time,   expression.note_id, expression.port_index,
               expression.channel, expression.key, expression.value};
    }
    else if (header->type == CLAP_EVENT_MIDI && header->size == sizeof(clap_event_midi_t))
    {
      const auto &midi = *reinterpret_cast<const clap_event_midi_t *>(header);
      event = {header->type,
               header->time,
               midi.data[0],
               static_cast<int16_t>(midi.port_index),
               static_cast<int16_t>(midi.data[0] & 0x0F),
               midi.data[1],
               static_cast<double>(midi.data[2])};
    }
    else
      capture.invalid = true;
  }
  const auto &output = data->audio_outputs[0];
  for (uint32_t c = 0; c < output.channel_count; ++c)
    std::fill_n(output.data32[c], data->frames_count, 0.F);
  return CLAP_PROCESS_CONTINUE;
}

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
      info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
      info->preferred_dialect = preferredDialect;
      return true;
    }};
const char *const features[]{CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
const clap_plugin_descriptor_t descriptor{CLAP_VERSION,
                                          "org.free-audio.musicdevice-test",
                                          "MusicDevice test",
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
                                 return nullptr;
                               },
                               [](const clap_plugin_t *) {}};
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};
extern "C" CLAP_EXPORT Capture *musicdevice_capture(uint32_t dialect)
{
  capture = {};
  preferredDialect = dialect;
  return &capture;
}

#else
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>

#include <limits>
#include <stdexcept>
#include <string>

namespace
{
constexpr UInt32 frames = 64;
constexpr MusicDeviceGroupID channel = 7;
constexpr auto invalidID = std::numeric_limits<NoteInstanceID>::max();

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
  // The registered factory remains callable until the process exits.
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
  require(description.componentType == kAudioUnitType_MusicDevice, "expected a MusicDevice component");
  auto component =
      AudioComponentRegister(&description, CFSTR("Free Audio: MusicDevice test"), 1, factory);
  require(component != nullptr, "could not register the AUv2 in this process");
  return component;
}

struct Instance
{
  AudioUnit unit = nullptr;

  explicit Instance(AudioComponent component)
  {
    status(AudioComponentInstanceNew(component, &unit), "AudioComponentInstanceNew");
    status(AudioUnitInitialize(unit), "AudioUnitInitialize");
  }

  ~Instance()
  {
    if (unit) AudioComponentInstanceDispose(unit);
  }

  NoteInstanceID start(float pitch, float velocity) const
  {
    const MusicDeviceNoteParams note{2, pitch, velocity, {}};
    NoteInstanceID id = invalidID;
    status(MusicDeviceStartNote(unit, kMusicNoteEvent_Unused, channel, &id, 0, &note),
           "MusicDeviceStartNote");
    return id;
  }

  void stop(NoteInstanceID id, UInt32 frame) const
  {
    status(MusicDeviceStopNote(unit, channel, id, frame), "MusicDeviceStopNote");
  }

  void render(double sampleTime = 0) const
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
    AudioUnitRenderActionFlags flags = 0;
    status(
        AudioUnitRender(unit, &flags, &time, 0, frames, reinterpret_cast<AudioBufferList *>(&buffers)),
        "AudioUnitRender");
  }
};

using CaptureEvents = Capture *(*)(uint32_t);

void expect(const CapturedEvent &event, uint16_t type, uint32_t frame, int32_t id, int16_t key,
            double value, const char *label)
{
  if (event.type == type && event.frame == frame && event.id == id && event.port == 0 &&
      event.channel == channel && event.key == key && event.value == value)
    return;
  char actual[192];
  std::snprintf(actual, sizeof(actual),
                "%s: received type %u, frame %u, id %d, port %d, channel %d, key %d, value %.17g", label,
                event.type, event.frame, event.id, event.port, event.channel, event.key, event.value);
  throw std::runtime_error(actual);
}

void checkKeyZero(AudioComponent component, CaptureEvents captureEvents)
{
  auto *capture = captureEvents(CLAP_NOTE_DIALECT_CLAP);
  const Instance instance(component);
  const auto first = instance.start(0.F, 127.F);
  instance.render();
  require(!capture->invalid && capture->size == 1, "expected the first typed onset");
  expect(capture->events[0], CLAP_EVENT_NOTE_ON, 0, first, 0, 1, "first key-zero onset");

  const auto other = instance.start(0.F, 127.F);
  instance.render(frames);
  require(!capture->invalid && capture->size == 2, "expected one additional typed onset");
  expect(capture->events[1], CLAP_EVENT_NOTE_ON, 0, other, 0, 1, "second key-zero onset");
  require(other != 0 && other != invalidID && first != other, "expected distinct same-key instances");
  require(first > 0 && first <= std::numeric_limits<int32_t>::max(),
          "first key-zero StartNote returned invalid instance ID " + std::to_string(first));

  instance.stop(first, 23);
  instance.render(2 * frames);
  require(!capture->invalid && capture->size == 3, "expected one release for the first same-key note");
  expect(capture->events[2], CLAP_EVENT_NOTE_OFF, 23, first, 0, 0, "first key-zero release");

  instance.stop(other, 31);
  instance.render(3 * frames);
  require(!capture->invalid && capture->size == 4,
          "expected one release for the remaining same-key note");
  expect(capture->events[3], CLAP_EVENT_NOTE_OFF, 31, other, 0, 0, "second key-zero release");
}

void checkUpperPitch(AudioComponent component, CaptureEvents captureEvents)
{
  std::string failures;
  const auto check = [&failures](const CapturedEvent &event, uint16_t type, uint32_t frame, int32_t id,
                                 int16_t key, double value, const char *label)
  {
    try
    {
      expect(event, type, frame, id, key, value, label);
    }
    catch (const std::runtime_error &error)
    {
      failures += std::string("\n  ") + error.what();
    }
  };
  for (const auto dialect : {CLAP_NOTE_DIALECT_CLAP, CLAP_NOTE_DIALECT_MIDI})
  {
    auto *capture = captureEvents(dialect);
    const Instance instance(component);
    const auto onsetEvents = dialect == CLAP_NOTE_DIALECT_CLAP ? 2U : 1U;
    const auto control = instance.start(60.5F, 127.F);
    instance.render();
    require(capture->size == onsetEvents, "expected only the ordinary onset in its render block");

    const auto top = instance.start(127.5F, 127.F);
    instance.render(frames);
    require(capture->size == 2 * onsetEvents, "expected only the upper onset in its render block");

    instance.stop(top, 23);
    instance.render(2 * frames);

    require(!capture->invalid, "received an invalid input event");
    const auto &events = capture->events;
    if (dialect == CLAP_NOTE_DIALECT_CLAP)
    {
      require(capture->size == 5, "expected two typed onsets, two tuning expressions, and a release");
      check(events[0], CLAP_EVENT_NOTE_ON, 0, control, 61, 1, "ordinary half semitone onset");
      check(events[1], CLAP_EVENT_NOTE_EXPRESSION, 0, control, 61, -0.5,
            "ordinary half semitone tuning");
      check(events[2], CLAP_EVENT_NOTE_ON, 0, top, 127, 1, "upper pitch onset");
      check(events[3], CLAP_EVENT_NOTE_EXPRESSION, 0, top, 127, 0.5, "upper pitch tuning");
      check(events[4], CLAP_EVENT_NOTE_OFF, 23, top, 127, 0, "upper pitch release");
    }
    else
    {
      require(capture->size == 3, "expected two raw onsets and one release");
      check(events[0], CLAP_EVENT_MIDI, 0, 0x97, 61, 127, "ordinary raw half semitone onset");
      check(events[1], CLAP_EVENT_MIDI, 0, 0x97, 127, 127, "upper raw pitch onset");
      check(events[2], CLAP_EVENT_MIDI, 23, 0x87, 127, 0, "upper raw pitch release");
    }
  }
  require(failures.empty(), "wrong pitch event" + failures);
}
}  // namespace

int main(int argc, char **argv)
try
{
  require(argc == 3, "expected the built AUv2 bundle path and CLAP executable name");
  const auto component = loadComponent(argv[1]);
  const std::string executable =
      std::string(argv[1]) + "/Contents/PlugIns/musicdevice-test.clap/Contents/MacOS/" + argv[2];
  auto image = dlopen(executable.c_str(), RTLD_NOW | RTLD_LOCAL);
  require(image != nullptr, "could not load the embedded CLAP");
  auto capture = reinterpret_cast<CaptureEvents>(dlsym(image, "musicdevice_capture"));
  require(capture != nullptr, "missing CLAP capture export");
  checkKeyZero(component, capture);
  std::puts("musicdevice-key-zero: passed");
  checkUpperPitch(component, capture);
  dlclose(image);
  std::puts("musicdevice-upper-pitch: passed");
  return 0;
}
catch (const std::exception &error)
{
  std::fprintf(stderr, "musicdevice: %s\n", error.what());
  return 1;
}
#endif
