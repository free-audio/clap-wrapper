/*
 * Tests of the AUv2 wrapper's MIDI input. Built twice: as a CLAP that records the events it
 * receives, and as a plain executable that loads the wrapped component in process and drives
 * it the way a host does. Each check that fails prints where; the exit code is then non-zero.
 */

#include <clap/clap.h>

#include <atomic>
#include <cstdint>
#include <vector>

namespace midi_in_test
{
struct Event
{
  uint16_t type;
  uint32_t time;
  int32_t noteID;
  int port, channel, key;  // for raw MIDI: the channel nibble and the first data byte
  int expression;
  double value;  // velocity, expression or parameter value, second data byte
  std::vector<uint8_t> bytes;
  uint32_t words[4];
};

// shared by the plugin and the test, which live in the same process
struct Shared
{
  // set up before an instance is created
  uint32_t dialects = CLAP_NOTE_DIALECT_CLAP;
  uint32_t preferred = CLAP_NOTE_DIALECT_CLAP;
  bool hasNotePorts = true, hasParams = true;

  const clap_host_t *host = nullptr;
  std::vector<Event> events;
  std::atomic<bool> holdFlush{false}, inFlush{false};
  std::atomic<uint32_t> restarts{0};
  bool sendNote = false;  // the next process() outputs a note
  void (*onDeactivate)() = nullptr;
  void (*onActivate)() = nullptr;
};
}  // namespace midi_in_test

using midi_in_test::Event;
using midi_in_test::Shared;

#ifdef AUV2_MIDI_IN_FIXTURE
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace
{
Shared shared;

void record(const clap_input_events_t *in)
{
  for (uint32_t i = 0; i < in->size(in); ++i)
  {
    const auto *header = in->get(in, i);
    Event e{};
    e.type = header->type;
    e.time = header->time;
    switch (header->type)
    {
      case CLAP_EVENT_NOTE_ON:
      case CLAP_EVENT_NOTE_OFF:
      {
        const auto &n = *reinterpret_cast<const clap_event_note_t *>(header);
        e.noteID = n.note_id;
        e.port = n.port_index;
        e.channel = n.channel;
        e.key = n.key;
        e.value = n.velocity;
        break;
      }
      case CLAP_EVENT_NOTE_EXPRESSION:
      {
        const auto &n = *reinterpret_cast<const clap_event_note_expression_t *>(header);
        e.noteID = n.note_id;
        e.port = n.port_index;
        e.channel = n.channel;
        e.key = n.key;
        e.expression = n.expression_id;
        e.value = n.value;
        break;
      }
      case CLAP_EVENT_PARAM_VALUE:
        e.value = reinterpret_cast<const clap_event_param_value_t *>(header)->value;
        break;
      case CLAP_EVENT_MIDI:
      {
        const auto &n = *reinterpret_cast<const clap_event_midi_t *>(header);
        e.port = n.port_index;
        e.bytes.assign(n.data, n.data + 3);
        e.channel = n.data[0] & 0x0F;
        e.key = n.data[1];
        e.value = n.data[2];
        break;
      }
      case CLAP_EVENT_MIDI2:
        std::copy_n(reinterpret_cast<const clap_event_midi2_t *>(header)->data, 4, e.words);
        break;
      case CLAP_EVENT_MIDI_SYSEX:
      {
        const auto &n = *reinterpret_cast<const clap_event_midi_sysex_t *>(header);
        e.bytes.assign(n.buffer, n.buffer + n.size);
        break;
      }
      default:
        break;
    }
    shared.events.push_back(e);
  }
}

clap_process_status process(const clap_plugin_t *, const clap_process_t *p)
{
  record(p->in_events);
  if (shared.sendNote)
  {
    shared.sendNote = false;
    clap_event_note_t note{};
    note.header = {sizeof(note), 7, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_NOTE_ON, 0};
    note.note_id = -1;
    note.key = 60;
    note.velocity = 1.0;
    p->out_events->try_push(p->out_events, &note.header);
  }
  for (uint32_t i = 0; i < p->audio_outputs_count; ++i)
    for (uint32_t c = 0; c < p->audio_outputs[i].channel_count; ++c)
      std::fill_n(p->audio_outputs[i].data32[c], p->frames_count, 0.5F);
  return CLAP_PROCESS_CONTINUE;
}

const clap_plugin_audio_ports_t audioPorts{
    [](const clap_plugin_t *, bool) -> uint32_t { return 1; },
    [](const clap_plugin_t *, uint32_t, bool, clap_audio_port_info_t *info)
    {
      *info = {};
      std::strcpy(info->name, "Stereo");
      info->flags = CLAP_AUDIO_PORT_IS_MAIN;
      info->channel_count = 2;
      info->port_type = CLAP_PORT_STEREO;
      info->in_place_pair = CLAP_INVALID_ID;
      return true;
    }};

const clap_plugin_note_ports_t notePorts{
    [](const clap_plugin_t *, bool) -> uint32_t { return 1; },
    [](const clap_plugin_t *, uint32_t, bool, clap_note_port_info_t *info)
    {
      *info = {};
      std::strcpy(info->name, "Notes");
      info->supported_dialects = shared.dialects;
      info->preferred_dialect = shared.preferred;
      return true;
    }};

const clap_plugin_params_t params{
    [](const clap_plugin_t *) -> uint32_t { return 1; },
    [](const clap_plugin_t *, uint32_t, clap_param_info_t *info)
    {
      *info = {};
      info->id = 7;
      info->flags = CLAP_PARAM_IS_AUTOMATABLE;
      std::strcpy(info->name, "Parameter");
      info->max_value = 1.0;
      return true;
    },
    [](const clap_plugin_t *, clap_id, double *value)
    {
      *value = 0.0;
      return true;
    },
    [](const clap_plugin_t *, clap_id, double value, char *text, uint32_t size)
    { return std::snprintf(text, size, "%f", value) > 0; },
    [](const clap_plugin_t *, clap_id, const char *, double *) { return false; },
    [](const clap_plugin_t *, const clap_input_events_t *in, const clap_output_events_t *)
    {
      if (shared.holdFlush)
      {
        shared.inFlush = true;
        while (shared.holdFlush) usleep(100);
        shared.inFlush = false;
      }
      record(in);
    }};

const char *const features[]{CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, nullptr};
const clap_plugin_descriptor_t descriptor{CLAP_VERSION,
                                          "org.free-audio.auv2-midi-in-fixture",
                                          "MIDI in fixture",
                                          "Free Audio",
                                          "",
                                          "",
                                          "",
                                          "1.0",
                                          "",
                                          features};

const void *getExtension(const clap_plugin_t *, const char *id)
{
  if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &audioPorts;
  if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS) && shared.hasNotePorts) return &notePorts;
  if (!std::strcmp(id, CLAP_EXT_PARAMS) && shared.hasParams) return &params;
  return nullptr;
}

const clap_plugin_factory_t factory{
    [](const clap_plugin_factory_t *) -> uint32_t { return 1; },
    [](const clap_plugin_factory_t *, uint32_t) { return &descriptor; },
    [](const clap_plugin_factory_t *, const clap_host_t *host, const char *) -> const clap_plugin_t *
    {
      shared.host = host;
      return new clap_plugin_t{&descriptor,
                               nullptr,
                               [](const clap_plugin_t *) { return true; },
                               [](const clap_plugin_t *plugin) { delete plugin; },
                               [](const clap_plugin_t *, double, uint32_t, uint32_t)
                               {
                                 if (shared.onActivate) shared.onActivate();
                                 return true;
                               },
                               [](const clap_plugin_t *)
                               {
                                 ++shared.restarts;
                                 if (shared.onDeactivate) shared.onDeactivate();
                               },
                               [](const clap_plugin_t *) { return true; },
                               [](const clap_plugin_t *) {},
                               [](const clap_plugin_t *) {},
                               process,
                               getExtension,
                               [](const clap_plugin_t *) {}};
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};
extern "C" CLAP_EXPORT Shared *midi_in_shared()
{
  return &shared;
}

#else
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <dlfcn.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>

namespace
{
int failures{0};
int checks{0};

#define CHECK(condition)                                                  \
  do                                                                      \
  {                                                                       \
    ++checks;                                                             \
    if (!(condition))                                                     \
    {                                                                     \
      ++failures;                                                         \
      std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
    }                                                                     \
  } while (false)

constexpr UInt32 blockSize = 512;
constexpr uint32_t CLAP = CLAP_NOTE_DIALECT_CLAP, MIDI = CLAP_NOTE_DIALECT_MIDI,
                   MPE = CLAP_NOTE_DIALECT_MIDI_MPE, MIDI2 = CLAP_NOTE_DIALECT_MIDI2;

Shared *shared;
AudioComponent component;
AudioUnit current;                   // for the callbacks without a context
std::function<void()> onInput;       // called from inside Render, when it pulls its input
std::function<void()> onMIDIOutput;  // called from inside Render, when it delivers MIDI output

OSStatus pullInput(void *, AudioUnitRenderActionFlags *, const AudioTimeStamp *, UInt32, UInt32,
                   AudioBufferList *buffers)
{
  for (UInt32 i = 0; i < buffers->mNumberBuffers; ++i)
    if (buffers->mBuffers[i].mData)
      std::memset(buffers->mBuffers[i].mData, 0, buffers->mBuffers[i].mDataByteSize);
  if (onInput) onInput();
  return noErr;
}

OSStatus midiOutput(void *, const AudioTimeStamp *, UInt32, const MIDIPacketList *)
{
  if (onMIDIOutput) onMIDIOutput();
  return noErr;
}

struct Unit
{
  AudioUnit unit = nullptr;
  double position = 0;

  explicit Unit(uint32_t preferred, uint32_t dialects = 0, bool initialize = true)
  {
    shared->preferred = preferred;
    shared->dialects = dialects ? dialects : preferred;
    CHECK(AudioComponentInstanceNew(component, &unit) == noErr);
    current = unit;
    const AURenderCallbackStruct input{pullInput, nullptr};
    AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &input,
                         sizeof(input));
    const UInt32 frames = blockSize;
    AudioUnitSetProperty(unit, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0,
                         &frames, sizeof(frames));
    if (initialize) CHECK(AudioUnitInitialize(unit) == noErr);
    shared->events.clear();
  }
  ~Unit()
  {
    if (unit) AudioComponentInstanceDispose(unit);
    shared->events.clear();
  }

  // returns whether the plugin rendered the block
  bool render()
  {
    std::array<float, blockSize> left{}, right{};
    struct
    {
      UInt32 count;
      AudioBuffer buffers[2];
    } list{2, {{1, sizeof(left), left.data()}, {1, sizeof(right), right.data()}}};
    AudioTimeStamp time{};
    time.mFlags = kAudioTimeStampSampleTimeValid;
    time.mSampleTime = position;
    position += blockSize;
    AudioUnitRenderActionFlags flags = 0;
    return AudioUnitRender(unit, &flags, &time, 0, blockSize,
                           reinterpret_cast<AudioBufferList *>(&list)) == noErr &&
           left[0] == 0.5F;
  }
  std::vector<Event> block()
  {
    shared->events.clear();
    render();
    auto events = shared->events;
    shared->events.clear();
    return events;
  }

  void midi(uint8_t status, uint8_t data1, uint8_t data2, UInt32 offset = 0) const
  {
    MusicDeviceMIDIEvent(unit, status, data1, data2, offset);
  }
  void packets(MIDIProtocolID protocol, const std::vector<UInt32> &words, UInt32 offset = 0) const
  {
    if (__builtin_available(macOS 12.0, *))
    {
      alignas(8) uint8_t buffer[2048];
      auto *list = reinterpret_cast<MIDIEventList *>(buffer);
      auto *packet = MIDIEventListInit(list, protocol);
      MIDIEventListAdd(list, sizeof(buffer), packet, 0, words.size(), words.data());
      MusicDeviceMIDIEventList(unit, offset, list);
    }
  }
  NoteInstanceID start(float pitch, float velocity, MusicDeviceGroupID group = 0,
                       UInt32 offset = 0) const
  {
    const MusicDeviceNoteParams note{2, pitch, velocity, {}};
    NoteInstanceID id = 0;
    CHECK(MusicDeviceStartNote(unit, kMusicNoteEvent_Unused, group, &id, offset, &note) == noErr);
    return id;
  }
  void parameter(float value, UInt32 offset = 0) const
  {
    AudioUnitSetParameter(unit, 7, kAudioUnitScope_Global, 0, value, offset);
  }
};

bool near(double a, double b)
{
  return std::abs(a - b) < 1e-6;
}

bool isNote(const Event &e, uint16_t type, int channel, int key, uint32_t time)
{
  return e.type == type && e.channel == channel && e.key == key && e.time == time;
}

bool isExpression(const Event &e, int expression, int channel, int key, double value, uint32_t time)
{
  return e.type == CLAP_EVENT_NOTE_EXPRESSION && e.expression == expression && e.channel == channel &&
         e.key == key && near(e.value, value) && e.time == time;
}

bool isMIDI(const Event &e, std::vector<uint8_t> bytes, uint32_t time)
{
  return e.type == CLAP_EVENT_MIDI && e.bytes == bytes && e.time == time;
}

// runs the main run loop, and with it the wrapper's idle timer, until done() or for ten seconds
bool idleUntil(const std::function<bool()> &done)
{
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!done())
  {
    if (std::chrono::steady_clock::now() > end) return false;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
  }
  return true;
}

// calls action on a "render thread" while the idle tick holds the process lock in a flush
void duringIdleFlush(Unit &u, const std::function<void()> &action)
{
  shared->holdFlush = true;
  u.parameter(0.25F);
  std::atomic<bool> done{false};
  std::thread renderThread(
      [&]
      {
        while (!shared->inFlush) usleep(100);
        action();
        shared->holdFlush = false;
        done = true;
      });
  CHECK(idleUntil([&] { return done.load(); }));
  shared->holdFlush = false;
  renderThread.join();
  shared->events.clear();
}

bool restart()
{
  const uint32_t before = shared->restarts;
  shared->host->request_restart(shared->host);
  return idleUntil([&] { return shared->restarts != before; });
}

void testOrder()
{
  Unit u(CLAP);
  u.midi(0xB0, 1, 1, 200);
  u.midi(0x90, 60, 100, 100);
  u.midi(0x80, 60, 0, 300);
  u.midi(0xB0, 1, 2, 200);
  u.midi(0x90, 62, 100, 300);  // behind the note off of the same sample
  u.midi(0xB0, 1, 3, 200);
  u.parameter(0.5F, 200);
  const auto e = u.block();
  CHECK(e.size() == 7);
  if (e.size() != 7) return;
  CHECK(isNote(e[0], CLAP_EVENT_NOTE_ON, 0, 60, 100));
  CHECK(isMIDI(e[1], {0xB0, 1, 1}, 200));
  CHECK(isMIDI(e[2], {0xB0, 1, 2}, 200));
  CHECK(isMIDI(e[3], {0xB0, 1, 3}, 200));
  CHECK(e[4].type == CLAP_EVENT_PARAM_VALUE && e[4].time == 200);
  CHECK(isNote(e[5], CLAP_EVENT_NOTE_OFF, 0, 60, 300));
  CHECK(isNote(e[6], CLAP_EVENT_NOTE_ON, 0, 62, 300));
}

// F1
void testSkippedRender()
{
  Unit u(CLAP);
  const std::vector<uint8_t> sysex{0xF0, 1, 2, 3, 0xF7};
  u.midi(0x90, 60, 100, 500);
  u.midi(0xB0, 1, 1, 400);  // before the note in time, though queued after it
  u.midi(0xB0, 1, 2, 400);
  MusicDeviceSysEx(u.unit, sysex.data(), static_cast<UInt32>(sysex.size()));
  duringIdleFlush(u, [&] { CHECK(!u.render()); });
  u.midi(0x80, 60, 0, 10);
  auto e = u.block();
  CHECK(e.size() == 5);
  if (e.size() == 5)
  {
    CHECK(e[0].type == CLAP_EVENT_MIDI_SYSEX && e[0].time == 0 && e[0].bytes == sysex);
    CHECK(isMIDI(e[1], {0xB0, 1, 1}, 0));
    CHECK(isMIDI(e[2], {0xB0, 1, 2}, 0));
    CHECK(isNote(e[3], CLAP_EVENT_NOTE_ON, 0, 60, 0));
    CHECK(isNote(e[4], CLAP_EVENT_NOTE_OFF, 0, 60, 10));
  }

  // without an event of its own in the next block
  u.midi(0x90, 61, 100, 500);
  duringIdleFlush(u, [&] { CHECK(!u.render()); });
  e = u.block();
  CHECK(e.size() == 1 && isNote(e[0], CLAP_EVENT_NOTE_ON, 0, 61, 0));

  // and the block after that is back to normal
  u.midi(0x80, 61, 0, 500);
  e = u.block();
  CHECK(e.size() == 1 && isNote(e[0], CLAP_EVENT_NOTE_OFF, 0, 61, 500));
}

// F4, and the velocity half of F16
void testStartNote()
{
  {
    Unit u(MIDI2);
    const auto id = u.start(60.5F, 0.5F, 3, 9);
    u.start(64.F, 64.F, 3, 10);
    u.start(65.F, 127.F, 3, 11);
    u.start(66.F, 0.F, 3, 12);
    MusicDeviceStopNote(u.unit, 3, id, 20);
    const auto e = u.block();
    CHECK(e.size() == 5);
    if (e.size() == 5)
    {
      for (const auto &event : e) CHECK(event.type == CLAP_EVENT_MIDI2);
      // key 61 with its pitch as attribute 3, in units of 1/512 semitone
      CHECK(e[0].words[0] == 0x40933D03 && e[0].words[1] == ((256u << 16) | 30976u) && e[0].time == 9);
      CHECK(e[1].words[0] == 0x40934000 && e[1].words[1] == 0x80000000);
      CHECK(e[2].words[0] == 0x40934100 && e[2].words[1] == 0xFFFF0000);
      // velocity 0 would be a note off once translated to MIDI 1.0
      CHECK(e[3].words[0] == 0x40934200 && e[3].words[1] == 0x00010000);
      CHECK(e[4].words[0] == 0x40833D00 && e[4].words[1] == 0 && e[4].time == 20);
    }
  }
  {
    Unit u(MIDI);
    u.start(60.F, 0.5F);
    u.start(61.F, 99.6F);
    u.start(62.F, 0.2F);
    u.start(63.F, 200.F);
    const auto e = u.block();
    CHECK(e.size() == 4);
    if (e.size() == 4)
    {
      CHECK(isMIDI(e[0], {0x90, 60, 1}, 0));
      CHECK(isMIDI(e[1], {0x90, 61, 100}, 0));
      CHECK(isMIDI(e[2], {0x90, 62, 1}, 0));
      CHECK(isMIDI(e[3], {0x90, 63, 127}, 0));
    }
  }
  {
    Unit u(CLAP);
    u.start(60.F, 200.F);
    const auto e = u.block();
    CHECK(e.size() == 1 && e[0].value == 1.0);
  }
}

// F5
void testRestart()
{
  for (const bool hasParams : {true, false})
  {
    shared->hasParams = hasParams;
    Unit u(CLAP);
    u.midi(0xE0, 0, 0x60);
    u.block();

    const std::vector<uint8_t> sysex{0xF0, 1, 2, 3, 0xF7};
    u.midi(0x90, 60, 100, 300);
    u.midi(0xB0, 1, 1, 100);
    MusicDeviceSysEx(u.unit, sysex.data(), static_cast<UInt32>(sysex.size()));
    shared->onDeactivate = [] { MusicDeviceMIDIEvent(current, 0x80, 60, 0, 50); };
    shared->onActivate = []
    {
      MusicDeviceMIDIEvent(current, 0xB0, 1, 2, 20);
      const MusicDeviceNoteParams note{2, 72.F, 127.F, {}};
      NoteInstanceID id = 0;
      CHECK(MusicDeviceStartNote(current, kMusicNoteEvent_Unused, 1, &id, 0, &note) == noErr);
    };
    CHECK(restart());
    shared->onActivate = shared->onDeactivate = nullptr;

    const auto e = u.block();
    CHECK(e.size() == 7);
    if (e.size() == 7)
    {
      CHECK(e[0].type == CLAP_EVENT_MIDI_SYSEX && e[0].bytes == sysex);
      CHECK(isMIDI(e[1], {0xB0, 1, 1}, 0));
      CHECK(isNote(e[2], CLAP_EVENT_NOTE_ON, 0, 60, 0));
      // the bend was sent before the restart and is still in effect
      CHECK(isExpression(e[3], CLAP_NOTE_EXPRESSION_TUNING, 0, 60, 1.0, 0));
      CHECK(isNote(e[4], CLAP_EVENT_NOTE_OFF, 0, 60, 0));
    }
    std::set<int> rest;
    for (size_t i = 5; i < e.size(); ++i) rest.insert(e[i].type);
    CHECK(rest == (std::set<int>{CLAP_EVENT_NOTE_ON, CLAP_EVENT_MIDI}));
  }
  shared->hasParams = true;

  // the host taking the unit down is another matter: nothing is kept
  Unit u(CLAP);
  u.midi(0x90, 60, 100, 300);
  AudioUnitUninitialize(u.unit);
  u.midi(0x90, 61, 100, 300);
  AudioUnitInitialize(u.unit);
  CHECK(u.block().empty());
}

// F6
void testChannelState()
{
  constexpr int tuning = CLAP_NOTE_EXPRESSION_TUNING, pressure = CLAP_NOTE_EXPRESSION_PRESSURE;
  Unit u(CLAP);

  u.midi(0x90, 59, 100);
  CHECK(u.block().size() == 1);  // nothing but the note while all is at its default

  // a note started with the wheel and the pressure held, on that channel only
  u.midi(0xE2, 0, 0x60, 5);
  u.midi(0xD2, 127, 0, 6);
  auto e = u.block();
  CHECK(e.size() == 2 && isExpression(e[0], tuning, 2, -1, 1.0, 5) &&
        isExpression(e[1], pressure, 2, -1, 1.0, 6));
  u.midi(0x92, 60, 100, 30);
  u.midi(0xE2, 0, 0x20, 30);  // and moved at the same sample: the later value has the last word
  u.midi(0x93, 60, 100, 31);
  e = u.block();
  CHECK(e.size() == 5);
  if (e.size() == 5)
  {
    CHECK(isNote(e[0], CLAP_EVENT_NOTE_ON, 2, 60, 30));
    CHECK(isExpression(e[1], tuning, 2, 60, 1.0, 30));
    CHECK(isExpression(e[2], pressure, 2, 60, 1.0, 30));
    CHECK(isExpression(e[3], tuning, 2, -1, -1.0, 30));
    CHECK(isNote(e[4], CLAP_EVENT_NOTE_ON, 3, 60, 31));
  }

  // time decides, not the order of the calls
  u.midi(0x94, 60, 100, 200);
  u.midi(0x94, 61, 100, 50);
  u.midi(0xE4, 0, 0x60, 100);
  e = u.block();
  CHECK(e.size() == 4);
  if (e.size() == 4)
  {
    CHECK(isNote(e[0], CLAP_EVENT_NOTE_ON, 4, 61, 50));
    CHECK(isExpression(e[1], tuning, 4, -1, 1.0, 100));
    CHECK(isNote(e[2], CLAP_EVENT_NOTE_ON, 4, 60, 200));
    CHECK(isExpression(e[3], tuning, 4, 60, 1.0, 200));
  }

  // StartNote has a pitch of its own, which adds to the bend
  u.start(70.25F, 100.F, 4);
  e = u.block();
  CHECK(e.size() == 2 && isExpression(e[1], tuning, 4, 70, 1.25, 0) && e[1].noteID == e[0].noteID);

  // RPN 0 sets the range, and the controllers are still passed on
  u.midi(0xB5, 101, 0);
  u.midi(0xB5, 100, 0);
  u.midi(0xB5, 6, 48);
  u.midi(0xB5, 38, 50);
  u.midi(0xE5, 0, 0x60);
  e = u.block();
  CHECK(e.size() == 5 && isMIDI(e[2], {0xB5, 6, 48}, 0) && isExpression(e[4], tuning, 5, -1, 24.25, 0));
  // an NRPN does not
  u.midi(0xB5, 99, 0);
  u.midi(0xB5, 98, 0);
  u.midi(0xB5, 6, 12);
  u.midi(0xE5, 0, 0x20);
  e = u.block();
  CHECK(e.size() == 4 && isExpression(e[3], tuning, 5, -1, -24.25, 0));

  // reset all controllers: bend and pressure, not the range
  u.midi(0xD5, 64, 0);
  u.block();
  u.midi(0xB5, 121, 0, 10);
  u.midi(0x95, 60, 100, 11);
  u.midi(0xE5, 0, 0x60, 12);
  e = u.block();
  CHECK(e.size() == 5);
  if (e.size() == 5)
  {
    CHECK(isMIDI(e[0], {0xB5, 121, 0}, 10));
    CHECK(isExpression(e[1], tuning, 5, -1, 0.0, 10));
    CHECK(isExpression(e[2], pressure, 5, -1, 0.0, 10));
    CHECK(isNote(e[3], CLAP_EVENT_NOTE_ON, 5, 60, 11));
    CHECK(isExpression(e[4], tuning, 5, -1, 24.25, 12));
  }

  // so does a reset of the unit
  AudioUnitReset(u.unit, kAudioUnitScope_Global, 0);
  u.midi(0x95, 60, 100);
  u.midi(0xE5, 0, 0x60);
  e = u.block();
  CHECK(e.size() == 2 && isExpression(e[1], tuning, 5, -1, 24.25, 0));

  // MPE configuration of a zone with two members
  u.midi(0xB0, 101, 0);
  u.midi(0xB0, 100, 6);
  u.midi(0xB0, 6, 2);
  for (const uint8_t status : {0xE0, 0xE1, 0xE2, 0xE3}) u.midi(status, 0, 0x60);
  e = u.block();
  CHECK(e.size() == 7 && isExpression(e[3], tuning, 0, -1, 1.0, 0) &&
        isExpression(e[4], tuning, 1, -1, 24.0, 0) && isExpression(e[5], tuning, 2, -1, 24.0, 0) &&
        isExpression(e[6], tuning, 3, -1, 1.0, 0));

  // the host initializes the unit again and has no reason to repeat any of it
  CHECK(AudioUnitUninitialize(u.unit) == noErr);
  CHECK(AudioUnitInitialize(u.unit) == noErr);
  u.midi(0x91, 60, 100);
  u.midi(0xE2, 0, 0x20);
  e = u.block();
  CHECK(e.size() == 3 && isExpression(e[1], tuning, 1, 60, 24.0, 0) &&
        isExpression(e[2], tuning, 2, -1, -24.0, 0));
  // but a Reset in between is one
  CHECK(AudioUnitUninitialize(u.unit) == noErr);
  AudioUnitReset(u.unit, kAudioUnitScope_Global, 0);
  CHECK(AudioUnitInitialize(u.unit) == noErr);
  u.midi(0x91, 60, 100);
  u.midi(0xE1, 0, 0x60);
  e = u.block();
  CHECK(e.size() == 2 && isExpression(e[1], tuning, 1, -1, 24.0, 0));

  // a zone that shrinks or goes away gives its channels back, also to the other zone
  const auto zone = [&u](uint8_t manager, uint8_t members)
  {
    u.midi(0xB0 | manager, 101, 0);
    u.midi(0xB0 | manager, 100, 6);
    u.midi(0xB0 | manager, 6, members);
    u.block();
  };
  const auto hasRange = [&u](uint8_t channel, double range)
  {
    u.midi(0xE0 | channel, 0, 0x60);
    const auto b = u.block();
    return b.size() == 1 && isExpression(b[0], tuning, channel, -1, range / 2, 0);
  };
  zone(0, 1);
  CHECK(hasRange(1, 48) && hasRange(2, 2));
  zone(0, 0);
  CHECK(hasRange(1, 2) && hasRange(2, 2));
  zone(0, 10);
  zone(15, 7);  // takes 8 to 10 from the lower zone
  CHECK(hasRange(7, 48) && hasRange(8, 48) && hasRange(14, 48) && hasRange(15, 2));
  zone(0, 0);
  CHECK(hasRange(1, 2) && hasRange(7, 2) && hasRange(8, 48) && hasRange(14, 48));
  zone(15, 0);
  CHECK(hasRange(8, 2) && hasRange(14, 2));

  // a port that takes raw MIDI gets just that
  Unit raw(MIDI);
  raw.midi(0xE0, 0, 0x60);
  raw.midi(0x90, 60, 100);
  e = raw.block();
  CHECK(e.size() == 2 && isMIDI(e[0], {0xE0, 0, 0x60}, 0) && isMIDI(e[1], {0x90, 60, 100}, 0));
}

// F7
void testSysEx7()
{
  using Bytes = std::vector<uint8_t>;
  Unit u(MIDI);
  const auto received = [&u]
  {
    std::vector<Bytes> messages;
    for (const auto &e : u.block()) messages.push_back(e.bytes);
    return messages;
  };
  // groups 0 and 1 interleaved
  u.packets(kMIDIProtocol_1_0,
            {0x30160102, 0x03040506, 0x31162122, 0x23242526, 0x30310700, 0, 0x31312700, 0});
  CHECK(received() == (std::vector<Bytes>{{0xF0, 1, 2, 3, 4, 5, 6, 7, 0xF7},
                                          {0xF0, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0xF7}}));
  // an end and a continue without a start
  u.packets(kMIDIProtocol_1_0, {0x30310700, 0, 0x30260102, 0x03040506, 0x30310700, 0});
  CHECK(received().empty());
  // Reset and a new initialization drop the beginning of a message
  u.packets(kMIDIProtocol_1_0, {0x30160102, 0x03040506});
  AudioUnitReset(u.unit, kAudioUnitScope_Global, 0);
  u.packets(kMIDIProtocol_1_0, {0x30310700, 0});
  CHECK(received().empty());
  u.packets(kMIDIProtocol_1_0, {0x30160102, 0x03040506});
  AudioUnitUninitialize(u.unit);
  AudioUnitInitialize(u.unit);
  u.packets(kMIDIProtocol_1_0, {0x30310700, 0});
  CHECK(received().empty());
  // one packet
  u.packets(kMIDIProtocol_1_0, {0x30021112, 0});
  CHECK(received() == (std::vector<Bytes>{{0xF0, 0x11, 0x12, 0xF7}}));
  // far more than is reserved for one message
  Bytes expected(1, 0xF0);
  u.packets(kMIDIProtocol_1_0, {0x30160101, 0x01010101});
  for (int i = 0; i < 5000; ++i) u.packets(kMIDIProtocol_1_0, {0x30260101, 0x01010101});
  u.packets(kMIDIProtocol_1_0, {0x30360101, 0x01010101});
  expected.insert(expected.end(), 5002 * 6, 1);
  expected.push_back(0xF7);
  CHECK(received() == (std::vector<Bytes>{expected}));
  // and the same through the SysEx call
  Bytes big(1000000, 0x11);
  big.front() = 0xF0;
  big.back() = 0xF7;
  MusicDeviceSysEx(u.unit, big.data(), static_cast<UInt32>(big.size()));
  CHECK(received() == (std::vector<Bytes>{big}));
}

// F9
void testFullQueue()
{
  Unit u(CLAP);
  u.midi(0x91, 40, 100);
  const auto first = u.start(41.F, 100.F, 1), second = u.start(41.F, 100.F, 1);
  u.block();

  // the host stops rendering but goes on sending, for many blocks
  for (int i = 0; i < 20000; ++i)
    u.midi(i & 1 ? 0x80 : 0x90, static_cast<uint8_t>(50 + i % 7), 100,
           static_cast<UInt32>(511 - i % 512));
  u.midi(0x81, 40, 0, 3);
  MusicDeviceStopNote(u.unit, 1, first, 2);
  MusicDeviceStopNote(u.unit, 1, second, 1);
  u.midi(0xB3, 64, 0, 0);
  u.midi(0xB3, 123, 0, 0);
  auto e = u.block();
  CHECK(e.size() > 8000 && e.size() < 8192 + 16 * 137);
  // No note hangs: after the last note on of each key comes a note off.
  std::set<int> held{256 + 40, 256 + 41};
  bool sorted = true;
  for (size_t i = 0; i < e.size(); ++i)
  {
    if (i > 0) sorted = sorted && e[i - 1].time <= e[i].time;
    if (e[i].type == CLAP_EVENT_NOTE_ON) held.insert(e[i].channel * 256 + e[i].key);
    if (e[i].type == CLAP_EVENT_NOTE_OFF) held.erase(e[i].channel * 256 + e[i].key);
  }
  CHECK(sorted);
  CHECK(held.empty());
  // one release for the two notes on the same key, so it has to address both
  size_t releases = 0;
  for (const auto &event : e)
    if (event.type == CLAP_EVENT_NOTE_OFF && event.key == 41)
    {
      ++releases;
      CHECK(event.noteID == -1);
    }
  CHECK(releases == 1);
  CHECK(e.size() > 2 && isMIDI(e[e.size() - 2], {0xB3, 64, 0}, 0) &&
        isMIDI(e[e.size() - 1], {0xB3, 123, 0}, 0));

  // the next block is unaffected
  u.midi(0x90, 60, 100, 77);
  e = u.block();
  CHECK(e.size() == 1 && isNote(e[0], CLAP_EVENT_NOTE_ON, 0, 60, 77));

  // SysEx is bounded by its size
  std::vector<uint8_t> dump(4 * 1024 * 1024, 1);
  dump.front() = 0xF0;
  dump.back() = 0xF7;
  for (int i = 0; i < 6; ++i) MusicDeviceSysEx(u.unit, dump.data(), static_cast<UInt32>(dump.size()));
  CHECK(u.block().size() == 4);
}

// F11, F14, F15
void testPortsAndMessages()
{
  shared->hasNotePorts = false;
  {
    Unit u(CLAP);
    u.midi(0x90, 60, 100);
    u.midi(0xB0, 1, 1);
    const uint8_t sysex[]{0xF0, 1, 0xF7};
    MusicDeviceSysEx(u.unit, sysex, sizeof(sysex));
    u.start(60.F, 100.F);
    u.parameter(0.5F);
    const auto e = u.block();
    CHECK(e.size() == 1 && e[0].type == CLAP_EVENT_PARAM_VALUE);
  }
  shared->hasNotePorts = true;

  const auto supportsMPE = [](const Unit &u)
  {
    UInt32 value = 0, size = sizeof(value);
    return AudioUnitGetProperty(u.unit, kAudioUnitProperty_SupportsMPE, kAudioUnitScope_Global, 0,
                                &value, &size) == noErr &&
           size == sizeof(value) && value == 1;
  };
  CHECK(supportsMPE(Unit(MPE)));
  CHECK(supportsMPE(Unit(CLAP, CLAP | MPE)));
  CHECK(!supportsMPE(Unit(CLAP)));
  CHECK(!supportsMPE(Unit(MIDI)));

  {
    Unit u(MIDI);
    u.packets(kMIDIProtocol_1_0, {0x10F80000, 0x10FA0000, 0x10F21020, 0x10F90000}, 4);
    auto e = u.block();
    CHECK(e.size() == 3);
    if (e.size() == 3)
    {
      CHECK(isMIDI(e[0], {0xF8, 0, 0}, 4));
      CHECK(isMIDI(e[1], {0xFA, 0, 0}, 4));
      CHECK(isMIDI(e[2], {0xF2, 0x10, 0x20}, 4));
    }
    u.midi(0xFC, 0, 0, 6);
    e = u.block();
    CHECK(e.size() == 1 && isMIDI(e[0], {0xFC, 0, 0}, 6));
  }
  {
    Unit u(MIDI2);
    u.packets(kMIDIProtocol_2_0, {0x10F80000, 0x50031122, 0x33000000, 0, 0}, 4);
    const auto e = u.block();
    CHECK(e.size() == 2);
    if (e.size() == 2)
    {
      CHECK(e[0].type == CLAP_EVENT_MIDI2 && e[0].words[0] == 0x10F80000 && e[0].time == 4);
      CHECK(e[1].type == CLAP_EVENT_MIDI2 && e[1].words[0] == 0x50031122 && e[1].words[1] == 0x33000000);
    }
  }
  {
    Unit u(CLAP);
    u.packets(kMIDIProtocol_1_0, {0x10F80000});
    CHECK(u.block().empty());
  }
}

// A render thread, a MIDI thread and the main thread with its idle ticks and restarts, all at
// once. Nothing may get lost or overtake. Most useful with a sanitizer.
void testThreads()
{
  Unit u(MIDI);
  constexpr int count = 6000;
  std::atomic<bool> sent{false}, rendered{false};
  std::thread midiThread(
      [&]
      {
        for (int i = 0; i < count; ++i)
        {
          u.midi(0xB0, static_cast<uint8_t>(i & 0x3F), static_cast<uint8_t>(i >> 6));
          if (i % 8 == 0) usleep(300);
        }
        sent = true;
      });
  std::thread renderThread(
      [&]
      {
        while (!sent)
        {
          u.render();
          usleep(200);
        }
        rendered = true;
      });
  while (!rendered)
  {
    shared->host->request_restart(shared->host);
    u.parameter(0.5F);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
  }
  midiThread.join();
  renderThread.join();
  // everything is at rest now; two renders in case the first one meets an idle tick
  u.render();
  u.render();

  int next = 0;
  bool inOrder = true;
  for (const auto &e : shared->events)
  {
    if (e.type != CLAP_EVENT_MIDI) continue;
    inOrder = inOrder && e.key + (static_cast<int>(e.value) << 6) == next;
    ++next;
  }
  CHECK(next == count);
  CHECK(inOrder);
}

// F8 and OUT F13. Last, because a failure leaves a thread that never ends.
void testReentrance()
{
  const auto renderInTime = [](Unit &u)
  {
    auto done = std::make_shared<std::atomic<bool> >(false);
    std::thread(
        [&u, done]
        {
          u.render();
          *done = true;
        })
        .detach();
    for (int i = 0; i < 1000 && !*done; ++i) usleep(1000);
    return done->load();
  };

  static const std::vector<uint8_t> first{0xF0, 1, 0xF7}, second{0xF0, 2, 2, 0xF7};
  const auto sendAll = []
  {
    MusicDeviceMIDIEvent(current, 0x90, 60, 100, 33);
    MusicDeviceSysEx(current, second.data(), static_cast<UInt32>(second.size()));
    AudioUnitSetParameter(current, 7, kAudioUnitScope_Global, 0, 0.75F, 44);
  };

  for (const bool fromOutput : {false, true})
  {
    auto *u = new Unit(CLAP);
    const AUMIDIOutputCallbackStruct callback{midiOutput, nullptr};
    AudioUnitSetProperty(u->unit, kAudioUnitProperty_MIDIOutputCallback, kAudioUnitScope_Global, 0,
                         &callback, sizeof(callback));
    shared->sendNote = fromOutput;
    (fromOutput ? onMIDIOutput : onInput) = sendAll;
    u->midi(0x80, 50, 0, 5);
    MusicDeviceSysEx(u->unit, first.data(), static_cast<UInt32>(first.size()));
    const bool inTime = renderInTime(*u);
    CHECK(inTime);
    if (!inTime) return;
    onInput = onMIDIOutput = nullptr;

    auto e = shared->events;
    CHECK(e.size() == 2 && e[0].bytes == first && isNote(e[1], CLAP_EVENT_NOTE_OFF, 0, 50, 5));
    u->midi(0x80, 60, 0, 40);
    e = u->block();
    CHECK(e.size() == 4);
    if (e.size() == 4)
    {
      CHECK(e[0].type == CLAP_EVENT_MIDI_SYSEX && e[0].bytes == second);
      CHECK(isNote(e[1], CLAP_EVENT_NOTE_ON, 0, 60, 33));
      CHECK(isNote(e[2], CLAP_EVENT_NOTE_OFF, 0, 60, 40));
      CHECK(e[3].type == CLAP_EVENT_PARAM_VALUE && e[3].time == 44 && near(e[3].value, 0.75));
    }
    delete u;
  }
}

AudioComponent load(const char *path)
{
  auto url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8 *>(path),
                                                     static_cast<CFIndex>(std::strlen(path)), true);
  auto bundle = CFBundleCreate(nullptr, url);
  CFRelease(url);
  if (!bundle || !CFBundleLoadExecutable(bundle)) return nullptr;
  auto entries = static_cast<CFArrayRef>(
      CFDictionaryGetValue(CFBundleGetInfoDictionary(bundle), CFSTR("AudioComponents")));
  auto name = static_cast<CFStringRef>(CFDictionaryGetValue(
      static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(entries, 0)), CFSTR("factoryFunction")));
  auto factory =
      reinterpret_cast<AudioComponentFactoryFunction>(CFBundleGetFunctionPointerForName(bundle, name));
  const AudioComponentDescription description{'aumf', 'MiIn', 'FrAD', 0, 0};
  return AudioComponentRegister(&description, CFSTR("Free Audio: MIDI in fixture"), 1, factory);
}
}  // namespace

int main(int argc, char **argv)
{
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  if (argc != 3) return 2;
  component = load(argv[1]);
  const auto executable =
      std::string(argv[1]) + "/Contents/PlugIns/auv2-midi-in-fixture.clap/Contents/MacOS/" + argv[2];
  auto *image = dlopen(executable.c_str(), RTLD_NOW | RTLD_LOCAL);
  auto *getShared = image ? reinterpret_cast<Shared *(*)()>(dlsym(image, "midi_in_shared")) : nullptr;
  if (!component || !getShared)
  {
    std::puts("could not load the fixture");
    return 2;
  }
  shared = getShared();

  const std::pair<const char *, void (*)()> tests[]{{"order", testOrder},
                                                    {"skipped render", testSkippedRender},
                                                    {"start note", testStartNote},
                                                    {"restart", testRestart},
                                                    {"channel state", testChannelState},
                                                    {"sysex7", testSysEx7},
                                                    {"full queue", testFullQueue},
                                                    {"ports and messages", testPortsAndMessages},
                                                    {"threads", testThreads},
                                                    {"reentrance", testReentrance}};
  for (const auto &[name, test] : tests)
  {
    const int checksBefore = checks, failuresBefore = failures;
    test();
    std::printf("== %s: %d checks, %d failed\n", name, checks - checksBefore, failures - failuresBefore);
  }
  std::printf("auv2-midi-in: %d checks, %d failures\n", checks, failures);
  std::fflush(stdout);
  std::_Exit(failures == 0 ? 0 : 1);
}
#endif
