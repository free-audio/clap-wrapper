/*
    MIDI output of the AUv2 wrapper, plugin to host.

    This file is compiled twice: with MIDI_OUT_FIXTURE it is the CLAP inside the component, which
    calls back into the test for the events to push; without, it is the test and the host.

    AudioToolbox puts itself between a host and a unit: whichever callback the host sets, the unit
    gets both of them, and the lists are converted and split on the way. So the tests run twice, with
    the calls made on the component itself, which shows what the wrapper sends, and through
    AudioToolbox, which shows what becomes of it.
*/

#include <clap/clap.h>

#include <cstdint>
#include <cstring>

namespace midi_out_test
{
struct PortSetup
{
  clap_id id;
  const char *name;  // null: get() fails for this port
};

// shared between the test and the plugin; everything but the calls from the plugin on the main thread
struct Fixture
{
  const PortSetup *ports;
  uint32_t numPorts;
  void (*process)(void *context, const clap_output_events_t *out, uint32_t frames);
  void (*flush)(void *context, const clap_output_events_t *out);
  void *context;
  const clap_host_t *host;  // of the last instance
  uint32_t activations;
};
}  // namespace midi_out_test

using midi_out_test::Fixture;
using midi_out_test::PortSetup;

#ifdef MIDI_OUT_FIXTURE
#include <algorithm>

namespace
{
Fixture fixture{};

clap_process_status process(const clap_plugin_t *, const clap_process_t *data)
{
  if (fixture.process) fixture.process(fixture.context, data->out_events, data->frames_count);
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
    [](const clap_plugin_t *, bool input) -> uint32_t { return input ? 0 : fixture.numPorts; },
    [](const clap_plugin_t *, uint32_t index, bool input, clap_note_port_info_t *info)
    {
      if (input || index >= fixture.numPorts || !fixture.ports[index].name) return false;
      *info = {};
      info->id = fixture.ports[index].id;
      std::strncpy(info->name, fixture.ports[index].name, sizeof(info->name) - 1);
      info->supported_dialects =
          CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI2;
      info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
      return true;
    }};
const clap_plugin_params_t params{
    [](const clap_plugin_t *) -> uint32_t { return 0; },
    [](const clap_plugin_t *, uint32_t, clap_param_info_t *) { return false; },
    [](const clap_plugin_t *, clap_id, double *) { return false; },
    [](const clap_plugin_t *, clap_id, double, char *, uint32_t) { return false; },
    [](const clap_plugin_t *, clap_id, const char *, double *) { return false; },
    [](const clap_plugin_t *, const clap_input_events_t *, const clap_output_events_t *out)
    {
      if (fixture.flush) fixture.flush(fixture.context, out);
    }};

const char *const features[]{CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
const clap_plugin_descriptor_t descriptor{CLAP_VERSION,
                                          "org.free-audio.auv2-midi-out",
                                          "AUv2 MIDI out test",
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
      if (std::strcmp(id, descriptor.id) != 0) return nullptr;
      fixture.host = host;
      return new clap_plugin_t{&descriptor,
                               nullptr,
                               [](const clap_plugin_t *) { return true; },
                               [](const clap_plugin_t *plugin) { delete plugin; },
                               [](const clap_plugin_t *, double, uint32_t, uint32_t)
                               {
                                 ++fixture.activations;
                                 return true;
                               },
                               [](const clap_plugin_t *) {},
                               [](const clap_plugin_t *) { return true; },
                               [](const clap_plugin_t *) {},
                               [](const clap_plugin_t *) {},
                               process,
                               [](const clap_plugin_t *, const char *extension) -> const void *
                               {
                                 if (!std::strcmp(extension, CLAP_EXT_AUDIO_PORTS)) return &audioPorts;
                                 if (!std::strcmp(extension, CLAP_EXT_NOTE_PORTS)) return &notePorts;
                                 if (!std::strcmp(extension, CLAP_EXT_PARAMS)) return &params;
                                 return nullptr;
                               },
                               [](const clap_plugin_t *) {}};
    }};
}  // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry{
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};
extern "C" CLAP_EXPORT Fixture *midi_out_fixture()
{
  return &fixture;
}

#else
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
constexpr UInt32 frames = 512;
AudioComponent component = nullptr;
AudioComponentFactoryFunction componentFactory = nullptr;
AudioComponentPlugInInterface *lastPlugIn = nullptr;  // behind the last instance
bool direct = true;
Fixture *fixture = nullptr;

void require(bool condition, const std::string &message)
{
  if (!condition) throw std::runtime_error(message);
}

void status(OSStatus result, const char *operation)
{
  require(result == noErr, std::string(operation) + " returned " + std::to_string(result));
}

template <class A, class B>
void expectEqual(const A &actual, const B &expected, const std::string &label)
{
  require(actual == static_cast<A>(expected),
          label + ": got " + std::to_string(actual) + ", expected " + std::to_string(expected));
}

// ------------------------------------------------------------------ the host

using Bytes = std::vector<uint8_t>;
using Words = std::vector<uint32_t>;

// one message as the host got it; SysEx is put together again
struct Message
{
  uint32_t port;
  uint64_t time;
  Bytes bytes;  // MIDI 1.0
  Words words;  // everything that came as a MIDI 2.0 channel voice message
};

enum class Kind
{
  packets,
  events1,
  events2
};
const char *name(Kind kind)
{
  return kind == Kind::packets ? "packet list" : kind == Kind::events1 ? "event list" : "MIDI 2.0 list";
}

struct Receiver
{
  std::vector<Message> messages;
  uint32_t calls = 0;
  size_t largestList = 0;
  std::string error;  // the callbacks must not throw through the wrapper
  OSStatus result = noErr;
  MIDIProtocolID expectedProtocol = kMIDIProtocol_1_0;
  Bytes openSysEx;
  // set to false once the host has taken the callback back
  std::atomic<bool> installed{true};
  std::atomic<uint32_t> late{0};
  bool countOnly = false;
  bool slow = false;
  std::function<void()> onReceive;  // once, from inside the callback

  void fail(const std::string &what)
  {
    if (error.empty()) error = what;
  }

  bool begin()
  {
    ++calls;
    if (slow) std::this_thread::sleep_for(std::chrono::microseconds(50));
    if (!installed) ++late;
    if (auto f = std::exchange(onReceive, nullptr)) f();
    return !countOnly;
  }

  void checkTime(uint64_t &last, uint64_t time)
  {
    if (time < last) fail("time stamps descend");
    if (time >= frames) fail("time stamp outside of the block");
    last = time;
  }

  void sysExPart(uint32_t port, uint64_t time, const uint8_t *data, size_t size)
  {
    openSysEx.insert(openSysEx.end(), data, data + size);
    if (!openSysEx.empty() && openSysEx.back() == 0xF7)
    {
      messages.push_back({port, time, std::move(openSysEx), {}});
      openSysEx.clear();
    }
  }

  void receive(uint32_t port, const MIDIPacketList *list)
  {
    if (!begin()) return;
    uint64_t last = 0;
    const auto *packet = &list->packet[0];
    for (uint32_t i = 0; i < list->numPackets; ++i, packet = MIDIPacketNext(packet))
    {
      checkTime(last, packet->timeStamp);
      if (packet->data[0] == 0xF0 || !openSysEx.empty())
      {
        sysExPart(port, packet->timeStamp, packet->data, packet->length);
        continue;
      }
      for (uint32_t k = 0; k < packet->length;)
      {
        const uint8_t s = packet->data[k];
        uint32_t size = 3;
        if ((s & 0xF0) == 0xC0 || (s & 0xF0) == 0xD0 || s == 0xF1 || s == 0xF3) size = 2;
        if (s >= 0xF6) size = 1;
        if (s < 0x80 || s == 0xF0 || s == 0xF7 || k + size > packet->length)
        {
          fail("malformed packet");
          return;
        }
        messages.push_back(
            {port, packet->timeStamp, Bytes(packet->data + k, packet->data + k + size), {}});
        k += size;
      }
    }
    largestList = std::max<size_t>(
        largestList, reinterpret_cast<const char *>(packet) - reinterpret_cast<const char *>(list));
  }

  void receive(uint32_t port, const MIDIEventList *list)
  {
    if (!begin()) return;
    if (list->protocol != expectedProtocol) fail("wrong protocol");
    uint64_t last = 0;
    const auto *packet = &list->packet[0];
    for (uint32_t i = 0; i < list->numPackets; ++i, packet = MIDIEventPacketNext(packet))
    {
      checkTime(last, packet->timeStamp);
      for (uint32_t k = 0; k < packet->wordCount;)
      {
        const uint32_t w = packet->words[k];
        const uint32_t type = w >> 28;
        if (type == 1 || type == 2)
        {
          if (type == 2 && list->protocol != kMIDIProtocol_1_0) fail("MIDI 1.0 message in a 2.0 list");
          const auto s = static_cast<uint8_t>(w >> 16);
          Bytes bytes{s, static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w)};
          if ((s & 0xF0) == 0xC0 || (s & 0xF0) == 0xD0) bytes.resize(2);
          if (s == 0xF1 || s == 0xF3) bytes.resize(2);
          if (s >= 0xF6) bytes.resize(1);
          messages.push_back({port, packet->timeStamp, bytes, {}});
          ++k;
        }
        else if (type == 3)
        {
          const uint32_t part = (w >> 20) & 0xF;
          const uint32_t count = (w >> 16) & 0xF;
          const uint32_t w1 = packet->words[k + 1];
          Bytes data{static_cast<uint8_t>(w >> 8),   static_cast<uint8_t>(w),
                     static_cast<uint8_t>(w1 >> 24), static_cast<uint8_t>(w1 >> 16),
                     static_cast<uint8_t>(w1 >> 8),  static_cast<uint8_t>(w1)};
          data.resize(count);
          const bool starts = part < 2;
          if (starts != openSysEx.empty()) fail("SysEx7 start or continue out of place");
          if (starts) data.insert(data.begin(), 0xF0);
          if (part == 0 || part == 3) data.push_back(0xF7);
          sysExPart(port, packet->timeStamp, data.data(), data.size());
          k += 2;
        }
        else if (type == 4)
        {
          if (list->protocol != kMIDIProtocol_2_0) fail("MIDI 2.0 message in a 1.0 list");
          messages.push_back({port, packet->timeStamp, {}, {w, packet->words[k + 1]}});
          k += 2;
        }
        else
        {
          fail("unexpected message type " + std::to_string(type));
          return;
        }
      }
    }
    largestList = std::max<size_t>(
        largestList, reinterpret_cast<const char *>(packet) - reinterpret_cast<const char *>(list));
  }

  void clear()
  {
    messages.clear();
    calls = 0;
  }
};

OSStatus packetCallback(void *userData, const AudioTimeStamp *, UInt32 port, const MIDIPacketList *list)
{
  auto *receiver = static_cast<Receiver *>(userData);
  receiver->receive(port, list);
  return receiver->result;
}

struct Instance
{
  AudioUnit unit = nullptr;
  AudioComponentPlugInInterface *plugIn = nullptr;
  double sampleTime = 0;
  const UInt32 blockSize;
  std::vector<float> left, right;
  // what the plugin does next; cleared after one render or flush
  std::function<void(const clap_output_events_t *)> onProcess, onFlush;
  uint32_t flushes = 0;

  explicit Instance(const std::vector<PortSetup> &ports = {{0, "Out"}}, UInt32 block = frames)
    : blockSize(block), left(block), right(block)
  {
    *fixture = {};
    fixture->ports = ports.data();
    fixture->numPorts = static_cast<uint32_t>(ports.size());
    fixture->context = this;
    fixture->process = [](void *context, const clap_output_events_t *out, uint32_t)
    {
      auto *self = static_cast<Instance *>(context);
      if (self->onProcess) self->onProcess(out);
    };
    fixture->flush = [](void *context, const clap_output_events_t *out)
    {
      auto *self = static_cast<Instance *>(context);
      ++self->flushes;
      if (auto f = std::move(self->onFlush)) f(out);
      self->onFlush = nullptr;
    };
    status(AudioComponentInstanceNew(component, &unit), "AudioComponentInstanceNew");
    plugIn = lastPlugIn;
    status(set(kAudioUnitProperty_MaximumFramesPerSlice, &blockSize, sizeof(blockSize)),
           "set MaximumFramesPerSlice");
  }
  Instance(const Instance &) = delete;
  ~Instance()
  {
    AudioComponentInstanceDispose(unit);
  }

  template <class Method>
  Method method(SInt16 selector) const
  {
    return reinterpret_cast<Method>(plugIn->Lookup(selector));
  }

  void initialize() const
  {
    status(direct ? method<AudioUnitInitializeProc>(kAudioUnitInitializeSelect)(plugIn)
                  : AudioUnitInitialize(unit),
           "AudioUnitInitialize");
  }
  void uninitialize() const
  {
    status(direct ? method<AudioUnitUninitializeProc>(kAudioUnitUninitializeSelect)(plugIn)
                  : AudioUnitUninitialize(unit),
           "AudioUnitUninitialize");
  }
  void reset() const
  {
    status(AudioUnitReset(unit, kAudioUnitScope_Global, 0), "AudioUnitReset");
  }

  OSStatus set(AudioUnitPropertyID id, const void *data, UInt32 size) const
  {
    if (direct)
    {
      return method<AudioUnitSetPropertyProc>(kAudioUnitSetPropertySelect)(
          plugIn, id, kAudioUnitScope_Global, 0, data, size);
    }
    return AudioUnitSetProperty(unit, id, kAudioUnitScope_Global, 0, data, size);
  }
  void setPackets(Receiver &receiver) const
  {
    const AUMIDIOutputCallbackStruct callback{packetCallback, &receiver};
    status(set(kAudioUnitProperty_MIDIOutputCallback, &callback, sizeof(callback)), "set the callback");
  }
  void setEvents(Receiver &receiver) const
  {
    auto *r = &receiver;
    AUMIDIEventListBlock block = ^OSStatus(AUEventSampleTime, uint8_t cable, const MIDIEventList *list) {
      r->receive(cable, list);
      return r->result;
    };
    status(set(kAudioUnitProperty_MIDIOutputEventListCallback, &block, sizeof(block)), "set the block");
  }
  void install(Receiver &receiver, Kind kind) const
  {
    if (kind == Kind::packets)
    {
      setPackets(receiver);
      return;
    }
    // without a protocol AudioToolbox refuses the block
    if (kind == Kind::events2 || !direct)
    {
      const SInt32 protocol = kind == Kind::events2 ? kMIDIProtocol_2_0 : kMIDIProtocol_1_0;
      status(set(kAudioUnitProperty_HostMIDIProtocol, &protocol, sizeof(protocol)), "set the protocol");
      receiver.expectedProtocol = static_cast<MIDIProtocolID>(protocol);
    }
    setEvents(receiver);
  }

  void render()
  {
    struct StereoBufferList
    {
      UInt32 size;
      AudioBuffer buffers[2];
    };
    const auto bytes = static_cast<UInt32>(blockSize * sizeof(float));
    StereoBufferList buffers{2, {{1, bytes, left.data()}, {1, bytes, right.data()}}};
    AudioTimeStamp time{};
    time.mFlags = kAudioTimeStampSampleTimeValid;
    time.mSampleTime = sampleTime;
    sampleTime += blockSize;
    AudioUnitRenderActionFlags flags = 0;
    auto *list = reinterpret_cast<AudioBufferList *>(&buffers);
    status(direct ? method<AudioUnitRenderProc>(kAudioUnitRenderSelect)(plugIn, &flags, &time, 0,
                                                                        blockSize, list)
                  : AudioUnitRender(unit, &flags, &time, 0, blockSize, list),
           "AudioUnitRender");
  }
  void render(std::function<void(const clap_output_events_t *)> push)
  {
    onProcess = std::move(push);
    render();
    onProcess = nullptr;
  }

  // lets the wrapper's idle timer run
  static void idle(double seconds)
  {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
  }
  void flush(std::function<void(const clap_output_events_t *)> push)
  {
    const auto before = flushes;
    onFlush = std::move(push);
    static_cast<const clap_host_params_t *>(fixture->host->get_extension(fixture->host, CLAP_EXT_PARAMS))
        ->request_flush(fixture->host);
    for (int i = 0; i < 200 && flushes == before; ++i)
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
    require(flushes != before, "the wrapper did not flush");
  }
};

// ---------------------------------------------------------------- the plugin

clap_event_header_t header(uint32_t size, uint16_t type, uint32_t time)
{
  return {size, time, CLAP_CORE_EVENT_SPACE_ID, type, 0};
}

bool push(const clap_output_events_t *out, const clap_event_header_t &event)
{
  return out->try_push(out, &event);
}
bool note(const clap_output_events_t *out, uint16_t type, uint32_t time, int port, int channel, int key,
          int id = -1, double velocity = 100 / 127.0)
{
  clap_event_note_t e{};
  e.header = header(sizeof(e), type, time);
  e.note_id = id;
  e.port_index = static_cast<int16_t>(port);
  e.channel = static_cast<int16_t>(channel);
  e.key = static_cast<int16_t>(key);
  e.velocity = velocity;
  return push(out, e.header);
}
bool noteOn(const clap_output_events_t *out, uint32_t time, int key, int id = -1, int channel = 0)
{
  return note(out, CLAP_EVENT_NOTE_ON, time, 0, channel, key, id);
}
bool noteOff(const clap_output_events_t *out, uint32_t time, int key, int id = -1, int channel = 0)
{
  return note(out, CLAP_EVENT_NOTE_OFF, time, 0, channel, key, id, 0);
}
bool midi(const clap_output_events_t *out, uint32_t time, std::array<uint8_t, 3> data, uint16_t port = 0)
{
  clap_event_midi_t e{};
  e.header = header(sizeof(e), CLAP_EVENT_MIDI, time);
  e.port_index = port;
  std::copy(data.begin(), data.end(), e.data);
  return push(out, e.header);
}
bool midi2(const clap_output_events_t *out, uint32_t time, uint32_t w0, uint32_t w1)
{
  clap_event_midi2_t e{};
  e.header = header(sizeof(e), CLAP_EVENT_MIDI2, time);
  e.data[0] = w0;
  e.data[1] = w1;
  return push(out, e.header);
}
bool sysEx(const clap_output_events_t *out, uint32_t time, const Bytes &data)
{
  const Bytes copy = data;  // only valid during the call, as in a real plugin
  clap_event_midi_sysex_t e{};
  e.header = header(sizeof(e), CLAP_EVENT_MIDI_SYSEX, time);
  e.buffer = copy.data();
  e.size = static_cast<uint32_t>(copy.size());
  return push(out, e.header);
}
bool expression(const clap_output_events_t *out, uint32_t time, int32_t what, int channel, int key,
                int id, double value, int port = 0)
{
  clap_event_note_expression_t e{};
  e.header = header(sizeof(e), CLAP_EVENT_NOTE_EXPRESSION, time);
  e.expression_id = what;
  e.note_id = id;
  e.port_index = static_cast<int16_t>(port);
  e.channel = static_cast<int16_t>(channel);
  e.key = static_cast<int16_t>(key);
  e.value = value;
  return push(out, e.header);
}
Bytes makeSysEx(size_t size)
{
  Bytes data(size);
  for (size_t i = 0; i < size; ++i) data[i] = static_cast<uint8_t>((i * 7 + i / 128) & 0x7F);
  data.front() = 0xF0;
  data.back() = 0xF7;
  return data;
}

// -------------------------------------------------------------------- checks

std::string text(const std::vector<Message> &messages)
{
  std::string result;
  char buffer[32];
  for (const auto &m : messages)
  {
    std::snprintf(buffer, sizeof(buffer), " [%u@%llu", m.port, static_cast<unsigned long long>(m.time));
    result += buffer;
    for (size_t i = 0; i < std::min<size_t>(m.bytes.size(), 8); ++i)
    {
      std::snprintf(buffer, sizeof(buffer), " %02x", m.bytes[i]);
      result += buffer;
    }
    for (auto w : m.words)
    {
      std::snprintf(buffer, sizeof(buffer), " %08x", w);
      result += buffer;
    }
    result += "]";
    if (result.size() > 1500) return result + " ...";
  }
  return result.empty() ? " nothing" : result;
}

void expect(Receiver &receiver, const std::vector<Message> &expected, const std::string &label)
{
  require(receiver.error.empty(), label + ": " + receiver.error);
  require(receiver.openSysEx.empty(), label + ": a SysEx message has no end");
  const auto same = [](const Message &a, const Message &b)
  { return a.port == b.port && a.time == b.time && a.bytes == b.bytes && a.words == b.words; };
  const auto &got = receiver.messages;
  require(got.size() == expected.size() && std::equal(got.begin(), got.end(), expected.begin(), same),
          label + ": got" + text(got) + ", expected" + text(expected));
  receiver.clear();
}

Message on(uint64_t time, uint8_t key, uint8_t velocity = 100, uint8_t channel = 0, uint32_t port = 0)
{
  return {port, time, {static_cast<uint8_t>(0x90 | channel), key, velocity}, {}};
}
Message off(uint64_t time, uint8_t key, uint8_t velocity = 0, uint8_t channel = 0, uint32_t port = 0)
{
  return {port, time, {static_cast<uint8_t>(0x80 | channel), key, velocity}, {}};
}

constexpr Kind kinds[]{Kind::packets, Kind::events1};

// --------------------------------------------------------------------- tests

// F1: a CLAP event says the index of the port, not its id, and a port without info keeps its place
void testRouting()
{
  for (auto kind : kinds)
  {
    const std::vector<PortSetup> ports{{1, "A"}, {0, "B"}, {5, nullptr}, {1000, "D"}};
    Instance i(ports);
    Receiver r;
    i.install(r, kind);
    i.initialize();
    bool pushed = true;
    i.render(
        [&](auto *out)
        {
          for (int p : {0, 1, 2, 3, 4, 300})
            pushed &= note(out, CLAP_EVENT_NOTE_ON, 0, p, 0, 60 + p % 8);
          pushed &= midi(out, 0, {0xB0, 1, 2}, 3);
          pushed &= midi(out, 0, {0xB0, 1, 2}, 65535);
        });
    require(pushed, "an event for an unknown port was refused");
    expect(r,
           {on(0, 60, 100, 0, 0),
            on(0, 61, 100, 0, 1),
            on(0, 62, 100, 0, 2),
            on(0, 63, 100, 0, 3),
            {3, 0, {0xB0, 1, 2}, {}}},
           name(kind));
  }
}

// F2: sample offsets, inside the block and ascending
void testOffsets()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    i.render(
        [](auto *out)
        {
          noteOn(out, 0, 60);
          noteOn(out, 10, 61);
          midi(out, 10, {0xC0, 5, 0});
          noteOff(out, 100, 60);
          noteOff(out, 50, 61);     // late: not before the one pushed ahead of it
          noteOn(out, frames, 62);  // outside
          noteOn(out, 1000000, 63);
        });
    if (direct) expectEqual(r.calls, 1u, "callbacks for one block");
    expect(r,
           {on(0, 60),
            on(10, 61),
            {0, 10, {0xC0, 5}, {}},
            off(100, 60),
            off(100, 61),
            on(frames - 1, 62),
            on(frames - 1, 63)},
           name(kind));
    i.render([](auto *out) { noteOff(out, 3, 62); });  // each block starts anew
    expect(r, {off(3, 62)}, "second block");
  }
}

// Order of all event types at the same and at different times
void testOrder()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    const Bytes sx = makeSysEx(40);
    std::vector<Message> expected;
    i.render(
        [&](auto *out)
        {
          for (uint32_t t : {0u, 0u, 7u, 7u, 300u})
          {
            const auto key = static_cast<uint8_t>(40 + expected.size());
            noteOn(out, t, key);
            expected.push_back(on(t, key));
            midi(out, t, {0xB1, 64, 127});
            expected.push_back({0, t, {0xB1, 64, 127}, {}});
            sysEx(out, t, sx);
            expected.push_back({0, t, sx, {}});
            midi(out, t, {0xF8, 0, 0});
            expected.push_back({0, t, {0xF8}, {}});
            midi2(out, t, 0x40B00700u, 0xFFFFFFFFu);
            expected.push_back({0, t, {0xB0, 7, 127}, {}});
            expression(out, t, CLAP_NOTE_EXPRESSION_PRESSURE, 0, key, -1, 1.0);
            expected.push_back({0, t, {0xA0, key, 127}, {}});
            noteOff(out, t, key);
            expected.push_back(off(t, key));
          }
        });
    expect(r, expected, name(kind));
  }
}

// F3: many events in one block. One callback while they fit, more when they do not, none lost
void testManyEvents()
{
  for (auto kind : {Kind::packets, Kind::events1, Kind::events2})
  {
    for (uint32_t count : {2000u, 30000u})
    {
      Instance i;
      Receiver r;
      i.install(r, kind);
      i.initialize();
      uint32_t refused = 0;
      i.render(
          [&](auto *out)
          {
            for (uint32_t n = 0; n < count; ++n)
            {
              // note on and off in turn, spread over the block
              const auto t = static_cast<uint32_t>(uint64_t(n) * frames / count);
              const int key = static_cast<int>(n / 2 % 128);
              refused += !((n & 1) ? noteOff(out, t, key) : noteOn(out, t, key));
            }
          });
      const std::string label = std::string(name(kind)) + ", " + std::to_string(count) + " events";
      require(r.error.empty(), label + ": " + r.error);
      expectEqual(refused, 0u, label + ", refused");
      expectEqual(r.messages.size(), count, label + ", received");
      for (uint32_t n = 0; n < count; ++n)
      {
        const auto &m = r.messages[n];
        const uint32_t s = m.bytes.empty() ? (m.words[0] >> 16) & 0xF0 : m.bytes[0];
        const uint32_t key = m.bytes.empty() ? (m.words[0] >> 8) & 0x7F : m.bytes[1];
        require(s == ((n & 1) ? 0x80u : 0x90u) && key == n / 2 % 128, label + ": out of order");
      }
      if (direct && count == 2000) expectEqual(r.calls, 1u, label + ", callbacks");
    }
  }
}

// F3: SysEx of any length arrives complete, and so does what is around it
void testLongSysEx()
{
  for (auto kind : kinds)
  {
    for (size_t size : {3u, 8u, 9u, 1000u, 1600u, 2034u, 2035u, 10000u, 49000u, 65518u, 65519u, 65536u,
                        70000u, 200000u})
    {
      Instance i;
      Receiver r;
      i.install(r, kind);
      i.initialize();
      const Bytes sx = makeSysEx(size);
      bool pushed = true;
      i.render(
          [&](auto *out)
          {
            pushed &= noteOn(out, 0, 60);
            pushed &= sysEx(out, 0, sx);
            pushed &= noteOff(out, 0, 60);
            pushed &= sysEx(out, 0, sx);
            pushed &= noteOn(out, 0, 61);
          });
      const auto label = std::string(name(kind)) + ", SysEx of " + std::to_string(size);
      require(pushed, label + ": refused");
      if (direct && size <= 10000) expectEqual(r.calls, 1u, label + ", callbacks");
      expect(r, {on(0, 60), {0, 0, sx, {}}, off(0, 60), {0, 0, sx, {}}, on(0, 61)}, label);
    }
  }
}

// F4
void testVelocity()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    std::vector<Message> expected;
    i.render(
        [&](auto *out)
        {
          for (int v = 1; v < 128; ++v)
          {
            // the value the wrapper's own input makes of it
            note(out, CLAP_EVENT_NOTE_ON, 0, 0, 0, v, -1, 1.f * static_cast<float>(v) / 127.f);
            expected.push_back(on(0, static_cast<uint8_t>(v), static_cast<uint8_t>(v)));
            note(out, CLAP_EVENT_NOTE_OFF, 0, 0, 0, v, -1, 1.f * static_cast<float>(v) / 127.f);
            expected.push_back(off(0, static_cast<uint8_t>(v), static_cast<uint8_t>(v)));
          }
          const double nan = std::numeric_limits<double>::quiet_NaN();
          const std::pair<double, int> odd[]{{0.001, 1}, {0.0, 1}, {-1.0, 1}, {1.5, 127}, {nan, 1}};
          for (const auto &[velocity, result] : odd)
          {
            note(out, CLAP_EVENT_NOTE_ON, 0, 0, 1, 60, -1, velocity);
            expected.push_back(on(0, 60, static_cast<uint8_t>(result), 1));
          }
          note(out, CLAP_EVENT_NOTE_OFF, 0, 0, 1, 60, -1, 2.0);
          expected.push_back(off(0, 60, 127, 1));
        });
    expect(r, expected, name(kind));
  }
}

// F5: the callbacks survive Uninitialize, but an old block does not hide a new callback
void testReinitialize()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    i.render([](auto *out) { noteOn(out, 0, 60), noteOff(out, 0, 60); });
    expect(r, {on(0, 60), off(0, 60)}, name(kind));
    i.uninitialize();
    i.initialize();
    i.render([](auto *out) { noteOn(out, 0, 61); });
    expect(r, {on(0, 61)}, std::string(name(kind)) + " after Uninitialize and Initialize");
  }
  if (!direct) return;  // AudioToolbox keeps the host's block itself
  Instance i;
  Receiver old, recent;
  i.install(old, Kind::events1);
  i.initialize();
  i.render([](auto *out) { noteOn(out, 0, 60), noteOff(out, 0, 60); });
  expect(old, {on(0, 60), off(0, 60)}, "block");
  i.uninitialize();
  i.setPackets(recent);
  i.initialize();
  i.render([](auto *out) { noteOn(out, 0, 61); });
  expect(recent, {on(0, 61)}, "callback installed after Uninitialize");
  expectEqual(old.calls, 0u, "calls of the old block");
}

// With both installed at the same time the block has always been the one that is used
void testBlockFirst()
{
  for (bool blockFirst : {true, false})
  {
    Instance i;
    Receiver block, callback;
    if (blockFirst) i.install(block, Kind::events1);
    i.setPackets(callback);
    if (!blockFirst) i.install(block, Kind::events1);
    i.initialize();
    i.render([](auto *out) { noteOn(out, 0, 60); });
    expect(block, {on(0, 60)}, "block");
    expectEqual(callback.calls, 0u, "calls of the callback");
  }
}

// F6, F18: the end of a note addressed with wildcards, and chokes
void testWildcards()
{
  for (auto kind : kinds)
  {
    const std::vector<PortSetup> ports{{0, "A"}, {1, "B"}};
    Instance i(ports);
    Receiver r;
    i.install(r, kind);
    i.initialize();
    const auto start = [&](auto *out)
    {
      noteOn(out, 0, 60, 1, 2);
      noteOn(out, 0, 64, 2, 2);
      noteOn(out, 0, 67, 3, 5);
      note(out, CLAP_EVENT_NOTE_ON, 0, 1, 2, 60, 4);
      midi(out, 0, {0x97, 70, 50});  // raw notes count too
    };
    const auto run = [&](const char *label, std::function<void(const clap_output_events_t *)> f,
                         const std::vector<Message> &expected)
    {
      i.render(start);
      r.clear();
      i.render(std::move(f));
      expect(r, expected, std::string(name(kind)) + ", " + label);
      // end the rest
      i.render([&](auto *out) { note(out, CLAP_EVENT_NOTE_CHOKE, 0, -1, -1, -1); });
      r.clear();
      i.render([&](auto *out) { note(out, CLAP_EVENT_NOTE_CHOKE, 0, -1, -1, -1); });
      expect(r, {}, std::string(label) + ": nothing left");
    };
    run("by note id", [&](auto *out) { note(out, CLAP_EVENT_NOTE_OFF, 9, 0, -1, -1, 2, 1.0); },
        {off(9, 64, 127, 2)});
    run("by channel", [&](auto *out) { note(out, CLAP_EVENT_NOTE_OFF, 9, 0, 2, -1, -1, 0); },
        {off(9, 60, 0, 2), off(9, 64, 0, 2)});
    run("by key on every port", [&](auto *out) { note(out, CLAP_EVENT_NOTE_OFF, 9, -1, -1, 60, -1, 0); },
        {off(9, 60, 0, 2, 0), off(9, 60, 0, 2, 1)});
    run("raw note by key", [&](auto *out) { note(out, CLAP_EVENT_NOTE_OFF, 9, 0, -1, 70, -1, 0); },
        {off(9, 70, 0, 7)});
    run("choke of one note", [&](auto *out) { note(out, CLAP_EVENT_NOTE_CHOKE, 9, 0, 5, 67); },
        {off(9, 67, 0, 5)});
    run("choke of everything", [&](auto *out) { note(out, CLAP_EVENT_NOTE_CHOKE, 9, -1, -1, -1); },
        {off(9, 60, 0, 2), off(9, 64, 0, 2), off(9, 67, 0, 5), off(9, 70, 0, 7), off(9, 60, 0, 2, 1)});
    run("no match", [&](auto *out) { note(out, CLAP_EVENT_NOTE_OFF, 9, 0, -1, -1, 99); }, {});
    run("unknown note with a key", [&](auto *out) { noteOff(out, 9, 33, -1, 4); }, {off(9, 33, 0, 4)});
    run("pressure by note id",
        [&](auto *out) { expression(out, 9, CLAP_NOTE_EXPRESSION_PRESSURE, -1, -1, 3, 1.0); },
        {{0, 9, {0xA5, 67, 127}, {}}});
    run("tuning by note id",
        [&](auto *out) { expression(out, 9, CLAP_NOTE_EXPRESSION_TUNING, -1, -1, 3, 0.0); },
        {{0, 9, {0xE5, 0, 64}, {}}});
    run("channel pressure",
        [&](auto *out) { expression(out, 9, CLAP_NOTE_EXPRESSION_PRESSURE, 2, -1, -1, 1.0); },
        {{0, 9, {0xD2, 127}, {}}});
  }
}

// the value of MIDIOutputCallbackInfo; the caller releases it
CFArrayRef copyPortNames(const Instance &i)
{
  CFArrayRef names = nullptr;
  UInt32 size = sizeof(names);
  status(AudioUnitGetProperty(i.unit, kAudioUnitProperty_MIDIOutputCallbackInfo, kAudioUnitScope_Global,
                              0, &names, &size),
         "get MIDIOutputCallbackInfo");
  return names;
}
constexpr const char *longName = "A port name that is too long for a tagged pointer";

// F7: the array holds the only reference to a name
void testPortNameReferences()
{
  const std::vector<PortSetup> ports{{0, longName}};
  Instance i(ports);
  const auto names = copyPortNames(i);
  expectEqual(CFGetRetainCount(CFArrayGetValueAtIndex(names, 0)), 1, "references to a port name");
  CFRelease(names);
}

// F7: a name that is not valid UTF-8, and a port without info
void testPortNames()
{
  const std::vector<PortSetup> ports{{0, longName}, {1, "bad \xff\xfe name"}, {2, nullptr}};
  Instance i(ports);
  const auto names = copyPortNames(i);
  expectEqual(CFArrayGetCount(names), 3, "names");
  const char *expected[]{longName, "MIDI Out 2", "MIDI Out 3"};
  for (CFIndex n = 0; n < 3; ++n)
  {
    char buffer[256]{};
    CFStringGetCString(static_cast<CFStringRef>(CFArrayGetValueAtIndex(names, n)), buffer,
                       sizeof(buffer), kCFStringEncodingUTF8);
    require(!std::strcmp(buffer, expected[n]), std::string("port name ") + buffer);
  }
  CFRelease(names);
}

// F16: without MIDI outputs GetPropertyInfo answers as GetProperty does
void testNoPorts()
{
  const std::vector<PortSetup> none;
  Instance i(none);
  UInt32 size = 0;
  expectEqual(AudioUnitGetPropertyInfo(i.unit, kAudioUnitProperty_MIDIOutputCallbackInfo,
                                       kAudioUnitScope_Global, 0, &size, nullptr),
              kAudioUnitErr_InvalidProperty, "MIDIOutputCallbackInfo without MIDI outputs");
}

// F9: clearing a callback with no data
void testClearCallbacks()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    i.render([](auto *out) { noteOn(out, 0, 60); });
    expect(r, {on(0, 60)}, name(kind));
    const auto id = kind == Kind::packets ? kAudioUnitProperty_MIDIOutputCallback
                                          : kAudioUnitProperty_MIDIOutputEventListCallback;
    status(i.set(id, nullptr, 0), "clear the callback");
    bool pushed = true;
    i.render([&](auto *out) { pushed &= noteOff(out, 0, 60); });
    expectEqual(r.calls, 0u, "calls after clearing");
    require(pushed, "refused without a callback");
    // the note the host still hears ends as soon as there is somewhere to send it
    i.install(r, kind);
    i.render();
    expect(r, {off(0, 60)}, std::string(name(kind)) + " installed again");
  }
}

// F8: a callback is out of use when SetProperty returns, with a render running all the time
void testSwapWhileRendering()
{
  for (auto kind : kinds)
  {
    Instance i;
    i.onProcess = [](auto *out)
    {
      for (uint32_t t = 0; t < 64; ++t) midi(out, t, {0xB0, 1, 2});
    };
    std::vector<std::unique_ptr<Receiver> > receivers;
    receivers.push_back(std::make_unique<Receiver>());
    receivers.back()->countOnly = receivers.back()->slow = true;
    i.install(*receivers.back(), kind);
    i.initialize();
    std::atomic<bool> stop{false};
    std::thread audio(
        [&]
        {
          while (!stop) i.render();
        });
    uint32_t late = 0, used = 0;
    for (int n = 0; n < 2000; ++n)
    {
      auto next = std::make_unique<Receiver>();
      next->countOnly = next->slow = true;
      i.install(*next, kind);
      receivers.back()->installed = false;
      receivers.push_back(std::move(next));
      if (n % 16 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    stop = true;
    audio.join();
    for (const auto &r : receivers)
    {
      late += r->late;
      used += r->calls > 0;
    }
    expectEqual(late, 0u, std::string(name(kind)) + ", calls after SetProperty returned");
    require(used > 10, "the callbacks were hardly used, the test says nothing");
  }
}

// a host that replaces the callback from inside it: no deadlock, and the block ends where it began
void testSwapFromInside()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver first, second;
    first.countOnly = true;
    first.onReceive = [&] { i.install(second, kind); };
    i.install(first, kind);
    i.initialize();
    i.render(
        [](auto *out)
        {
          for (int n = 0; n < 30000; ++n) midi(out, 0, {0xB0, 1, 2});  // more than one list
        });
    require(first.calls > 1, std::string(name(kind)) + ", the block did not go on with its callback");
    expectEqual(second.calls, 0u, "calls in the block of the swap");
    i.render([](auto *out) { midi(out, 3, {0xB0, 1, 2}); });
    expectEqual(second.calls, 1u, std::string(name(kind)) + ", calls in the next block");
  }
}

// F10
void testSystemMessages()
{
  for (auto kind : {Kind::packets, Kind::events1, Kind::events2})
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    bool pushed = true;
    i.render(
        [&](auto *out)
        {
          for (uint8_t s : {0xFA, 0xF8, 0xFB, 0xFC, 0xFE, 0xFF, 0xF6}) pushed &= midi(out, 1, {s, 9, 9});
          pushed &= midi(out, 2, {0xF2, 1, 2});
          pushed &= midi(out, 2, {0xF1, 0x23, 9});
          pushed &= midi(out, 2, {0xF3, 4, 9});
          // undefined, or not a message at all
          for (uint8_t s : {0xF4, 0xF5, 0xF9, 0xFD, 0xF0, 0xF7, 0x12}) pushed &= midi(out, 3, {s, 1, 1});
          pushed &= midi2(out, 4, 0x10F80000u, 0);
        });
    require(pushed, "a system message was refused");
    expect(r,
           {{0, 1, {0xFA}, {}},
            {0, 1, {0xF8}, {}},
            {0, 1, {0xFB}, {}},
            {0, 1, {0xFC}, {}},
            {0, 1, {0xFE}, {}},
            {0, 1, {0xFF}, {}},
            {0, 1, {0xF6}, {}},
            {0, 2, {0xF2, 1, 2}, {}},
            {0, 2, {0xF1, 0x23}, {}},
            {0, 2, {0xF3, 4}, {}},
            {0, 4, {0xF8}, {}}},
           name(kind));
  }
}

// F14, and try_push returns true for what the wrapper has no use for
void testForeignEvents()
{
  Instance i;
  Receiver r;
  i.setPackets(r);
  i.initialize();
  i.render(
      [](auto *out)
      {
        clap_event_note_t e{};
        e.header = header(sizeof(e), CLAP_EVENT_NOTE_ON, 0);
        e.header.space_id = 77;
        e.key = 60;
        e.velocity = 1;
        require(push(out, e.header), "an event of another space was refused");
        e.header = header(sizeof(e), 999, 0);
        require(push(out, e.header), "an unknown event type was refused");
        require(expression(out, 0, CLAP_NOTE_EXPRESSION_PAN, 0, 60, -1, 0.5), "pan was refused");
      });
  expect(r, {}, "foreign events");
}

// F17: the host's return code neither aborts nor stops the output
void testHostError()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    r.result = kAudioUnitErr_MIDIOutputBufferFull;
    i.install(r, kind);
    i.initialize();
    i.render([](auto *out) { noteOn(out, 0, 60); });
    i.render([](auto *out) { noteOff(out, 0, 60); });
    expect(r, {on(0, 60), off(0, 60)}, name(kind));
  }
}

// F15: notes the plugin has dropped end with the next render
void testNotesEndWithThePlugin()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    const auto play = [&](const char *label, const std::function<void()> &interrupt)
    {
      i.render(
          [](auto *out)
          {
            noteOn(out, 0, 60, 7), noteOn(out, 0, 61, 8, 3), midi(out, 0, {0x94, 62, 1}),
                noteOff(out, 5, 60, 7);
          });
      r.clear();
      interrupt();
      i.render([](auto *out) { noteOn(out, 0, 61, 9, 3); });
      const auto what = std::string(name(kind)) + " after " + label;
      expect(r, {off(0, 61, 0, 3), off(0, 62, 0, 4), on(0, 61, 100, 3)}, what);
      i.render([](auto *out) { noteOff(out, 0, 61, 9, 3); });
      expect(r, {off(0, 61, 0, 3)}, what + ", once");
    };
    play("Reset", [&] { i.reset(); });
    play("a restart",
         [&]
         {
           const auto before = fixture->activations;
           fixture->host->request_restart(fixture->host);
           for (int n = 0; n < 1000 && fixture->activations == before; ++n) Instance::idle(0.01);
           require(fixture->activations != before, "the wrapper did not restart the plugin");
         });
  }
}
void testNotesEndAfterUninitialize()
{
  Instance i;
  Receiver r;
  i.setPackets(r);
  i.initialize();
  i.render([](auto *out) { noteOn(out, 0, 60); });
  r.clear();
  i.uninitialize();
  i.setPackets(r);
  i.initialize();
  i.render();
  expect(r, {off(0, 60)}, "after Uninitialize and Initialize");
}

using Push = std::function<void(const clap_output_events_t *)>;

// A flush and the render right behind it. What was pushed in the flush is only good for 200 ms, so
// it is done over if this machine was too busy for that.
void flushAndRender(Instance &i, Receiver &r, const Push &before, const Push &flushed,
                    const Push &rendered = nullptr)
{
  using Clock = std::chrono::steady_clock;
  for (int attempt = 0; attempt < 20; ++attempt)
  {
    i.reset();
    i.render();
    i.render(before);
    r.clear();
    Clock::time_point start;
    i.flush(
        [&](auto *out)
        {
          start = Clock::now();
          flushed(out);
        });
    i.render(rendered);
    if (Clock::now() - start < std::chrono::milliseconds(150)) return;
  }
  require(false, "this machine is too busy to render within 150 ms of a flush");
}

// F15: MIDI pushed while the host does not render goes out soon or not at all
void testFlush()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    const Bytes sx = makeSysEx(100), sx2 = makeSysEx(50);
    bool pushed = true;
    const auto events = [&](auto *out)
    {
      pushed &= noteOn(out, 0, 60);
      pushed &= sysEx(out, 0, sx);
      pushed &= sysEx(out, 0, sx2);
      pushed &= noteOff(out, 0, 60);
    };
    const std::string label = name(kind);
    flushAndRender(i, r, nullptr, events, [](auto *out) { noteOn(out, 0, 65); });
    expect(r, {on(0, 60), {0, 0, sx, {}}, {0, 0, sx2, {}}, off(0, 60), on(0, 65)},
           label + ", render right after the flush");
    require(pushed, "refused during a flush");

    i.flush(events);
    Instance::idle(0.4);
    i.render();
    expect(r, {}, label + ", render long after the flush");

    // but the end of a note the host hears is not lost
    i.flush([](auto *out) { note(out, CLAP_EVENT_NOTE_OFF, 0, 0, -1, -1); });
    Instance::idle(0.4);
    i.render();
    expect(r, {off(0, 65)}, label + ", note off from a flush");

    i.flush(events);
    i.reset();
    i.render();
    expect(r, {}, label + ", Reset after the flush");

    // no room: refused, and what was accepted arrives
    uint32_t accepted = 0;
    bool any = false;
    flushAndRender(i, r, nullptr,
                   [&](auto *out)
                   {
                     accepted = 0;
                     for (int n = 0; n < 5000; ++n)
                     {
                       if (midi(out, 0, {0xB0, 1, static_cast<uint8_t>(n & 0x7F)}))
                         ++accepted;
                       else
                         any = true;
                     }
                   });
    require(any, label + ": nothing was refused during a flush");
    expectEqual(r.messages.size(), accepted, label + ", events accepted during a flush");
  }
}

void testFlushNoteOffs()
{
  const Push controllers = [](auto *out)
  {
    while (midi(out, 0, {0xB0, 1, 2}))
    {
    }
  };
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    const std::string label = name(kind);
    const Push play60 = [](auto *out) { noteOn(out, 0, 60); };

    // the end of a sounding note is sent once, in whichever form it is pushed
    flushAndRender(i, r, play60, [](auto *out) { noteOff(out, 0, 60); });
    expect(r, {off(0, 60)}, label + ", note off");
    flushAndRender(i, r, play60, [](auto *out) { midi(out, 0, {0x80, 60, 0}); });
    expect(r, {off(0, 60)}, label + ", MIDI note off");
    flushAndRender(i, r, play60, [](auto *out) { noteOff(out, 0, 60), noteOff(out, 0, 60); });
    expect(r, {off(0, 60)}, label + ", two note offs");
    // one for a note we know nothing of is still passed on
    flushAndRender(i, r, play60, [](auto *out) { noteOff(out, 0, 61); });
    expect(r, {off(0, 61)}, label + ", note off of an unknown note");

    // the same key again: both notes end
    flushAndRender(i, r, play60,
                   [](auto *out) { noteOff(out, 0, 60), noteOn(out, 0, 60), noteOff(out, 0, 60); });
    expect(r, {off(0, 60), on(0, 60), off(0, 60)}, label + ", played again");
    flushAndRender(i, r, play60, [](auto *out) { noteOff(out, 0, 60), noteOn(out, 0, 60); });
    expect(r, {off(0, 60), on(0, 60)}, label + ", and held");

    // a full queue takes the ends of the notes that are in it, and of no others
    bool ends = true, others = false;
    flushAndRender(i, r, nullptr,
                   [&](auto *out)
                   {
                     noteOn(out, 0, 70);
                     noteOn(out, 0, 71, 5);
                     midi(out, 0, {0x93, 72, 1});
                     midi2(out, 0, 0x40944900u, 0x80000000u);
                     controllers(out);
                     for (int key = 0; key < 70; ++key) others |= noteOff(out, 0, key);
                     others |= midi(out, 0, {0x84, 70, 0});
                     ends &= noteOff(out, 0, 70);
                     ends &= note(out, CLAP_EVENT_NOTE_OFF, 0, -1, -1, -1, 5, 0);
                     ends &= midi(out, 0, {0x93, 72, 0});
                     ends &= midi2(out, 0, 0x40844900u, 0);
                   });
    require(ends, label + ": the end of a queued note was refused");
    require(!others, label + ": a full queue accepted a note off for no note");
    std::array<int, 128> sounding{};
    for (const auto &m : r.messages)
    {
      const bool isOn = (m.bytes[0] & 0xF0) == 0x90 && m.bytes[2] != 0;
      if (isOn) ++sounding[m.bytes[1]];
      if ((m.bytes[0] & 0xF0) == 0x80 || ((m.bytes[0] & 0xF0) == 0x90 && !isOn)) --sounding[m.bytes[1]];
    }
    for (int key = 0; key < 128; ++key)
      expectEqual(sounding[key], 0, label + ", notes left on key " + std::to_string(key));
    require(r.messages.size() > 500, label + ": events are missing");
    r.clear();
  }
}

void testFlushEmptySysEx()
{
  for (auto kind : kinds)
  {
    Instance i;
    Receiver r;
    i.install(r, kind);
    i.initialize();
    const Bytes sx = makeSysEx(100);
    bool accepted = true;
    const Push events = [&](auto *out)
    {
      clap_event_midi_sysex_t e{};
      e.header = header(sizeof(e), CLAP_EVENT_MIDI_SYSEX, 0);
      e.size = 1000;  // but no data
      accepted &= push(out, e.header);
      e.buffer = sx.data();
      e.size = 0;
      accepted &= push(out, e.header);
      sysEx(out, 0, sx);
    };
    flushAndRender(i, r, nullptr, events);
    expect(r, {{0, 0, sx, {}}}, std::string(name(kind)) + ", from a flush");
    i.render(events);
    expect(r, {{0, 0, sx, {}}}, std::string(name(kind)) + ", from a render");
    require(accepted, "a SysEx without data was refused");
  }
}

// F11, F12: a host that asked for MIDI 2.0
void testMidi2()
{
  Instance i;
  Receiver r;
  i.install(r, Kind::events2);
  i.initialize();
  const auto m = [](uint64_t time, uint32_t w0, uint32_t w1) { return Message{0, time, {}, {w0, w1}}; };

  i.render(
      [](auto *out)
      {
        // passed on as they are, but for the group
        midi2(out, 0, 0x45913C03u, 0x12345678u);
        midi2(out, 0, 0x40010A03u, 0x89ABCDEFu);
        midi2(out, 0, 0x40210007u, 0x60000000u);
        midi2(out, 0, 0x40C20001u, 0x05000102u);
        midi2(out, 1, 0x40813C00u, 0x80000000u);
        midi2(out, 1, 0x20B00740u, 0);
      });
  expect(r,
         {m(0, 0x40913C03, 0x12345678), m(0, 0x40010A03, 0x89ABCDEF), m(0, 0x40210007, 0x60000000),
          m(0, 0x40C20001, 0x05000102), m(1, 0x40813C00, 0x80000000), m(1, 0x40B00700, 0x80000000)},
         "MIDI 2.0 events");

  i.render(
      [](auto *out)
      {
        note(out, CLAP_EVENT_NOTE_ON, 0, 0, 0, 60, 1, 1.0);
        note(out, CLAP_EVENT_NOTE_ON, 0, 0, 0, 64, 2, 0.5);
        note(out, CLAP_EVENT_NOTE_ON, 0, 0, 0, 65, 3, 0.0);
        expression(out, 1, CLAP_NOTE_EXPRESSION_TUNING, 0, 60, 1, 12.0);
        expression(out, 2, CLAP_NOTE_EXPRESSION_TUNING, -1, -1, 1, -48.0);
        expression(out, 3, CLAP_NOTE_EXPRESSION_TUNING, 0, -1, -1, 2.0);
        expression(out, 4, CLAP_NOTE_EXPRESSION_PRESSURE, 0, 64, 2, 1.0);
        note(out, CLAP_EVENT_NOTE_OFF, 5, 0, -1, -1, -1, 1.0);
        note(out, CLAP_EVENT_NOTE_ON, 6, 0, 0, 60, 4, 1.0);
        note(out, CLAP_EVENT_NOTE_OFF, 7, 0, 0, 60, 4, 0.0);
        note(out, CLAP_EVENT_NOTE_ON, 8, 0, 0, 60, 5, 1.0);
        note(out, CLAP_EVENT_NOTE_OFF, 8, 0, 0, 60, 5, 0.0);
      });
  expect(r,
         {m(0, 0x40903C00, 0xFFFF0000), m(0, 0x40904000, 0x80000000), m(0, 0x40904100, 0x00010000),
          // the range once, then the bend of that note only
          m(1, 0x40200007, 48u << 25), m(1, 0x40603C00, 0xA0000000), m(2, 0x40603C00, 0),
          m(3, 0x40E00000, 0xFFFFFFFF), m(4, 0x40A04000, 0xFFFFFFFF), m(5, 0x40803C00, 0xFFFF0000),
          m(5, 0x40804000, 0xFFFF0000), m(5, 0x40804100, 0xFFFF0000),
          // the next note on that key starts untuned
          m(6, 0x40F03C03, 0), m(6, 0x40603C00, 0x80000000), m(6, 0x40903C00, 0xFFFF0000),
          m(7, 0x40803C00, 0), m(8, 0x40903C00, 0xFFFF0000), m(8, 0x40803C00, 0)},
         "CLAP events");

  i.render(
      [](auto *out)
      {
        midi(out, 0, {0x93, 60, 64});
        midi(out, 0, {0x93, 60, 0});  // a note off
        midi(out, 0, {0xB3, 7, 127});
        midi(out, 0, {0xB3, 7, 65});
        midi(out, 0, {0xE3, 0, 64});
        midi(out, 0, {0xE3, 127, 127});
        midi(out, 0, {0xD3, 0, 0});
        midi(out, 1, {0xC3, 9, 0});
        midi(out, 1, {0xB3, 0, 3});
        midi(out, 1, {0xB3, 32, 4});
        midi(out, 1, {0xC3, 9, 0});
        midi(out, 2, {0xB3, 6, 64});  // no parameter selected
        midi(out, 2, {0xB3, 101, 0});
        midi(out, 2, {0xB3, 100, 0});
        midi(out, 2, {0xB3, 6, 48});
        midi(out, 2, {0xB3, 38, 1});
        midi(out, 3, {0xB3, 99, 5});
        midi(out, 3, {0xB3, 98, 6});
        midi(out, 3, {0xB3, 6, 127});
        midi(out, 3, {0xB3, 38, 127});
      });
  expect(r,
         {m(0, 0x40933C00, 0x80000000), m(0, 0x40833C00, 0), m(0, 0x40B30700, 0xFFFFFFFF),
          // 65 = 1000001: above the center the lower six bits repeat
          m(0, 0x40B30700, 0x82082082), m(0, 0x40E30000, 0x80000000), m(0, 0x40E30000, 0xFFFFFFFF),
          m(0, 0x40D30000, 0), m(1, 0x40C30000, 0x09000000), m(1, 0x40C30001, 0x09000304),
          m(2, 0x40B30600, 0x80000000), m(2, 0x40230000, 48u << 25),
          m(2, 0x40230000, (48u << 25) | (1u << 18)), m(3, 0x40330506, 0xFE03F01F),
          m(3, 0x40330506, 0xFFFFFFFF)},
         "MIDI 1.0 events");

  const Bytes sx = makeSysEx(100);
  i.render([&](auto *out) { sysEx(out, 3, sx); });
  expect(r, {{0, 3, sx, {}}}, "SysEx");

  if (!direct) return;  // AudioToolbox does not pass this on
  // a host that goes back to nothing gets 1.0 again
  status(i.set(kAudioUnitProperty_HostMIDIProtocol, nullptr, 0), "clear the protocol");
  r.expectedProtocol = kMIDIProtocol_1_0;
  i.render([](auto *out) { midi2(out, 0, 0x40903C00u, 0xC8000000u); });
  expect(r, {on(0, 60, 100)}, "protocol cleared");
}

// How much one list takes, for the record
void testCapacity()
{
  enum What
  {
    sameOffset,
    distinctOffsets,
    sysExSize
  };
  for (auto kind : {Kind::packets, Kind::events1, Kind::events2})
  {
    size_t result[3]{};
    for (auto what : {sameOffset, distinctOffsets, sysExSize})
    {
      const std::vector<PortSetup> ports{{0, "Out"}};
      Instance i(ports, 1u << 15);
      Receiver r;
      r.countOnly = true;
      i.install(r, kind);
      i.initialize();
      constexpr size_t limit = 1u << 17;
      size_t fits = 0, tooMany = limit;
      while (tooMany - fits > 1)
      {
        const size_t count = (fits + tooMany) / 2;
        r.clear();
        i.render(
            [&](auto *out)
            {
              if (what == sysExSize)
                sysEx(out, 0, makeSysEx(count + 2));
              else
                for (size_t n = 0; n < count; ++n)
                  midi(out, what == sameOffset ? 0 : static_cast<uint32_t>(n), {0xB0, 1, 2});
            });
        (r.calls <= 1 ? fits : tooMany) = count;
      }
      require(tooMany < limit, "no list can take that much, so events were dropped");
      result[what] = fits;
    }
    std::printf(
        "  one %s takes %zu messages at the same offset, %zu at distinct ones, or a SysEx of %zu "
        "bytes\n",
        name(kind), result[sameOffset], result[distinctOffsets], result[sysExSize] + 2);
    require(result[distinctOffsets] >= 512 && result[sysExSize] >= 6000,
            "a list takes less than it should");
  }
}

const struct
{
  const char *name;
  void (*run)();
  bool directOnly;  // about what AudioToolbox does itself
} tests[]{
    {"routing", testRouting, false},
    {"offsets", testOffsets, false},
    {"order", testOrder, false},
    {"many-events", testManyEvents, false},
    {"long-sysex", testLongSysEx, false},
    {"velocity", testVelocity, false},
    {"reinitialize", testReinitialize, false},
    {"block-first", testBlockFirst, true},
    {"wildcards", testWildcards, false},
    {"port-names", testPortNames, true},
    {"port-name-references", testPortNameReferences, true},
    {"no-ports", testNoPorts, true},
    {"clear-callbacks", testClearCallbacks, true},
    {"swap-while-rendering", testSwapWhileRendering, true},
    {"swap-from-inside", testSwapFromInside, true},
    {"system-messages", testSystemMessages, false},
    {"foreign-events", testForeignEvents, false},
    {"host-error", testHostError, false},
    {"notes-end-with-the-plugin", testNotesEndWithThePlugin, false},
    {"notes-end-after-uninitialize", testNotesEndAfterUninitialize, false},
    {"flush", testFlush, false},
    {"flush-note-offs", testFlushNoteOffs, false},
    {"flush-empty-sysex", testFlushEmptySysEx, false},
    {"midi2", testMidi2, false},
    {"capacity", testCapacity, true},
};

AudioComponent loadComponent(const char *path)
{
  auto url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8 *>(path),
                                                     static_cast<CFIndex>(std::strlen(path)), true);
  auto bundle = CFBundleCreate(nullptr, url);
  CFRelease(url);
  require(bundle && CFBundleLoadExecutable(bundle), "could not load the built AUv2 bundle");
  auto info = CFBundleGetInfoDictionary(bundle);
  auto entries = static_cast<CFArrayRef>(CFDictionaryGetValue(info, CFSTR("AudioComponents")));
  require(entries && CFArrayGetCount(entries) == 1, "expected one AudioComponents entry");
  auto entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(entries, 0));
  auto factoryName = static_cast<CFStringRef>(CFDictionaryGetValue(entry, CFSTR("factoryFunction")));
  componentFactory = reinterpret_cast<AudioComponentFactoryFunction>(
      CFBundleGetFunctionPointerForName(bundle, factoryName));
  require(componentFactory != nullptr, "missing AUv2 factory export");
  const auto factory = [](const AudioComponentDescription *wanted)
  {
    lastPlugIn = componentFactory(wanted);
    return lastPlugIn;
  };
  // for this process only
  const AudioComponentDescription description{kAudioUnitType_MusicDevice, 'MdOt', 'FrAD', 0, 0};
  auto result =
      AudioComponentRegister(&description, CFSTR("Free Audio: AUv2 MIDI out test"), 1, factory);
  require(result != nullptr, "could not register the AUv2 in this process");
  return result;
}
}  // namespace

// arguments: the component, the name of the CLAP executable in it, and optionally one test
int main(int argc, char **argv)
{
  int failed = 0;
  try
  {
    require(argc >= 3, "expected the built AUv2 bundle path and the CLAP executable name");
    component = loadComponent(argv[1]);
    const std::string executable =
        std::string(argv[1]) + "/Contents/PlugIns/auv2-midi-out.clap/Contents/MacOS/" + argv[2];
    auto image = dlopen(executable.c_str(), RTLD_NOW | RTLD_LOCAL);
    require(image != nullptr, "could not load the embedded CLAP");
    fixture = reinterpret_cast<Fixture *(*)()>(dlsym(image, "midi_out_fixture"))();
  }
  catch (const std::exception &error)
  {
    std::fprintf(stderr, "auv2-midi-out: %s\n", error.what());
    return 1;
  }
  for (bool mode : {true, false})
  {
    direct = mode;
    std::printf("-- %s\n", direct ? "calling the component" : "through AudioToolbox");
    for (const auto &test : tests)
    {
      if (!direct && test.directOnly) continue;
      if (argc > 3 && std::strcmp(argv[3], test.name) != 0) continue;
      try
      {
        test.run();
        std::printf("ok      %s\n", test.name);
      }
      catch (const std::exception &error)
      {
        std::printf("FAILED  %s: %s\n", test.name, error.what());
        ++failed;
      }
      std::fflush(stdout);
    }
  }
  return failed ? 1 : 0;
}
#endif
