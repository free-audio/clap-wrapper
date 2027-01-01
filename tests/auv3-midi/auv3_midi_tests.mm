/*
    MIDI input and output of the AUv3 wrapper, seen from both ends: the AUAudioUnit API a host uses,
    and the events of a CLAP that is linked into this program.

    Usage: auv3-midi-tests [name of a test]
*/

#import "detail/auv3/auv3_audiounit.h"
#import "detail/standalone/auv3_host_midi.h"

#include <clap/clap.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

// ------------------------------------------------------------------------ the CLAP

namespace
{

struct Dialects
{
  const char *id;
  uint32_t preferred, supported;
};
const Dialects kPlugins[] = {
    {"clap", CLAP_NOTE_DIALECT_CLAP, CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI},
    {"clap+midi2", CLAP_NOTE_DIALECT_CLAP, CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI2},
    {"midi", CLAP_NOTE_DIALECT_MIDI, CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI},
    {"mpe", CLAP_NOTE_DIALECT_MIDI_MPE, CLAP_NOTE_DIALECT_MIDI_MPE | CLAP_NOTE_DIALECT_MIDI},
    {"midi2", CLAP_NOTE_DIALECT_MIDI2, CLAP_NOTE_DIALECT_MIDI2},
    {"no-audio", CLAP_NOTE_DIALECT_MIDI, CLAP_NOTE_DIALECT_MIDI},
    {"input-only", CLAP_NOTE_DIALECT_MIDI, CLAP_NOTE_DIALECT_MIDI},
};
constexpr uint32_t kNumPlugins = sizeof(kPlugins) / sizeof(kPlugins[0]);

// What the plugin saw, one line per event, and what it is to send in its next process() or flush().
std::vector<std::string> received;
std::vector<std::function<bool(const clap_output_events_t *)>> toSend;
std::vector<bool> sendResults;
std::string calls;  // life cycle
int instancesActive = 0;
double activeSampleRate = 0;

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

std::string describe(const clap_event_header_t *h)
{
  const auto t = h->time;
  switch (h->type)
  {
    case CLAP_EVENT_NOTE_ON:
    case CLAP_EVENT_NOTE_OFF:
    {
      auto *n = reinterpret_cast<const clap_event_note_t *>(h);
      return format("%u %s c%d k%d v%.2f id%d", t, h->type == CLAP_EVENT_NOTE_ON ? "on" : "off",
                    n->channel, n->key, n->velocity, n->note_id);
    }
    case CLAP_EVENT_NOTE_EXPRESSION:
    {
      auto *n = reinterpret_cast<const clap_event_note_expression_t *>(h);
      const char *name = n->expression_id == CLAP_NOTE_EXPRESSION_TUNING     ? "tuning"
                         : n->expression_id == CLAP_NOTE_EXPRESSION_PRESSURE ? "pressure"
                                                                             : "?";
      return format("%u %s c%d k%d %.2f id%d", t, name, n->channel, n->key, n->value, n->note_id);
    }
    case CLAP_EVENT_MIDI:
      return format("%u midi ", t) + hex(reinterpret_cast<const clap_event_midi_t *>(h)->data, 3);
    case CLAP_EVENT_MIDI2:
    {
      auto *m = reinterpret_cast<const clap_event_midi2_t *>(h);
      return format("%u midi2 %08x %08x", t, m->data[0], m->data[1]);
    }
    case CLAP_EVENT_MIDI_SYSEX:
    {
      auto *m = reinterpret_cast<const clap_event_midi_sysex_t *>(h);
      if (m->size > 32) return format("%u sysex of %u", t, m->size);
      return format("%u sysex ", t) + hex(m->buffer, m->size);
    }
    default:
      return format("%u type%u", t, h->type);
  }
}

void sendAll(const clap_output_events_t *out)
{
  for (auto &s : toSend) sendResults.push_back(s(out));
  toSend.clear();
}

const Dialects *dialects(const clap_plugin_t *p)
{
  return static_cast<const Dialects *>(p->plugin_data);
}

const clap_plugin_note_ports_t notePorts = {
    [](const clap_plugin_t *, bool isInput) -> uint32_t { return isInput ? 1 : 3; },
    [](const clap_plugin_t *p, uint32_t index, bool isInput, clap_note_port_info_t *info)
    {
      memset(info, 0, sizeof(*info));
      info->id = 100 - index;
      info->preferred_dialect = dialects(p)->preferred;
      info->supported_dialects = dialects(p)->supported;
      // one port without a description, and one whose name is not UTF-8
      if (!isInput && index == 1) return false;
      strcpy(info->name, (!isInput && index == 2) ? "\xC3" : "Notes");
      return true;
    }};

const clap_plugin_audio_ports_t audioPorts = {
    [](const clap_plugin_t *p, bool isInput) -> uint32_t
    {
      if (!strcmp(p->desc->id, "input-only")) return isInput ? 1 : 0;
      return isInput || !strcmp(p->desc->id, "no-audio") ? 0 : 2;
    },
    [](const clap_plugin_t *, uint32_t index, bool, clap_audio_port_info_t *info)
    {
      memset(info, 0, sizeof(*info));
      info->id = index;
      strcpy(info->name, "Out");
      info->flags = index == 0 ? CLAP_AUDIO_PORT_IS_MAIN : 0;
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
      strcpy(info->name, "P");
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
  static const char *features[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, nullptr};
  static clap_plugin_descriptor_t d[kNumPlugins];
  d[index] = {CLAP_VERSION, kPlugins[index].id, kPlugins[index].id, "Free Audio", "", "", "", "1.0", "",
              features};
  return &d[index];
}

const clap_plugin_factory_t factory = {
    [](const clap_plugin_factory_t *) { return kNumPlugins; },
    [](const clap_plugin_factory_t *, uint32_t index) { return descriptor(index); },
    [](const clap_plugin_factory_t *, const clap_host_t *, const char *id) -> const clap_plugin_t *
    {
      uint32_t i = 0;
      while (strcmp(kPlugins[i].id, id) != 0) ++i;
      auto *p = new clap_plugin_t{};
      p->desc = descriptor(i);
      p->plugin_data = const_cast<Dialects *>(&kPlugins[i]);
      p->init = [](const clap_plugin_t *) { return true; };
      p->destroy = [](const clap_plugin_t *plugin) { delete plugin; };
      p->activate = [](const clap_plugin_t *, double sampleRate, uint32_t, uint32_t)
      {
        activeSampleRate = sampleRate;
        calls += "A";
        return ++instancesActive == 1;
      };
      p->deactivate = [](const clap_plugin_t *)
      {
        calls += "D";
        --instancesActive;
      };
      p->start_processing = [](const clap_plugin_t *) { return true; };
      p->stop_processing = [](const clap_plugin_t *) {};
      p->reset = [](const clap_plugin_t *) { calls += "R"; };
      p->process = [](const clap_plugin_t *, const clap_process_t *process) -> clap_process_status
      {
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
      };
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

}  // namespace

extern "C" const clap_plugin_entry_t clap_entry = {
    CLAP_VERSION, [](const char *) { return true; }, [] {}, [](const char *id) -> const void *
    { return strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &factory : nullptr; }};

// ------------------------------------------------------------------------ the host

// What a generated factory does, in the form +registerSubclass: needs for the v2 bridge.
static NSString *bridgedPlugin = @"clap";
@interface BridgedAudioUnit : ClapAUv3AudioUnit
@end
@implementation BridgedAudioUnit
- (instancetype)initWithComponentDescription:(AudioComponentDescription)description
                                     options:(AudioComponentInstantiationOptions)options
                                       error:(NSError **)error
{
  return [super initWithComponentDescription:description
                                     options:options
                                       error:error
                                    clapName:@"test"
                                      clapId:bridgedPlugin
                                   clapIndex:0];
}
@end

namespace
{

constexpr uint32_t kFrames = 512;
const AudioComponentDescription kDescription = {'aumu', 'MdT3', 'FrAD', 0, 0};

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

struct Host
{
  ClapAUv3AudioUnit *au = nil;
  AURenderBlock renderBlock = nil;
  AUScheduleMIDIEventBlock schedule = nil;
  double time = 48000;
  std::vector<std::string> sent;  // MIDI output
  std::vector<float> audio = std::vector<float>(2 * kFrames);

  explicit Host(const char *plugin)
  {
    received.clear();
    toSend.clear();
    sendResults.clear();
    calls.clear();
    NSError *error = nil;
    au = [[ClapAUv3AudioUnit alloc] initWithComponentDescription:kDescription
                                                         options:0
                                                           error:&error
                                                        clapName:@"test"
                                                          clapId:@(plugin)
                                                       clapIndex:0];
    if (!au)
    {
      NSLog(@"no audio unit: %@", error);
      exit(2);
    }
    au.maximumFramesToRender = kFrames;
    renderBlock = au.renderBlock;
    schedule = au.scheduleMIDIEventBlock;
  }
  ~Host()
  {
    if (au.renderResourcesAllocated) [au deallocateRenderResources];
  }

  void start()
  {
    NSError *error = nil;
    if (![au allocateRenderResourcesAndReturnError:&error])
    {
      NSLog(@"allocateRenderResources: %@", error);
      exit(2);
    }
  }
  void stop()
  {
    [au deallocateRenderResources];
  }

  // one render cycle, which pulls both busses
  std::string render()
  {
    received.clear();
    for (NSInteger bus = 0; bus < 2; ++bus)
    {
      AudioUnitRenderActionFlags flags = 0;
      AudioTimeStamp stamp = {};
      stamp.mSampleTime = time;
      stamp.mFlags = kAudioTimeStampSampleTimeValid;
      struct
      {
        AudioBufferList list;
        AudioBuffer second;
      } buffers;
      buffers.list.mNumberBuffers = 2;
      for (uint32_t c = 0; c < 2; ++c)
        (&buffers.list.mBuffers[0])[c] = {1, kFrames * 4, audio.data() + c * kFrames};
      const auto status = renderBlock(&flags, &stamp, kFrames, bus, &buffers.list, nil);
      if (status != noErr) received.push_back(format("render failed: %d", static_cast<int>(status)));
    }
    time += kFrames;
    return join(received);
  }

  void midi(uint32_t offset, std::vector<uint8_t> bytes)
  {
    schedule(static_cast<AUEventSampleTime>(time) + offset, 0, static_cast<NSInteger>(bytes.size()),
             bytes.data());
  }

  struct Packet
  {
    uint64_t time;
    std::vector<uint32_t> words;
  };
  void list(uint32_t offset, MIDIProtocolID protocol, const std::vector<Packet> &packets)
  {
    alignas(8) uint8_t buffer[4096];
    auto *l = reinterpret_cast<MIDIEventList *>(buffer);
    auto *p = MIDIEventListInit(l, protocol);
    for (auto &k : packets)
      p = MIDIEventListAdd(l, sizeof(buffer), p, k.time, k.words.size(), k.words.data());
    au.scheduleMIDIEventListBlock(static_cast<AUEventSampleTime>(time) + offset, 0, l);
  }

  // MIDI output, as "offset/cable:bytes"
  void listen()
  {
    auto *self = this;
    au.MIDIOutputEventBlock = ^OSStatus(AUEventSampleTime when, uint8_t cable, NSInteger size,
                                        const uint8_t *data) {
      const auto offset = static_cast<int>(static_cast<double>(when) - self->time);
      self->sent.push_back(size > 32
                               ? format("%d/%d:%ld bytes", offset, cable, (long)size)
                               : format("%d/%d:", offset, cable) + hex(data, static_cast<size_t>(size)));
      return noErr;
    };
  }
  void listenToLists(MIDIProtocolID protocol)
  {
    auto *self = this;
    au.hostMIDIProtocol = protocol;
    au.MIDIOutputEventListBlock =
        ^OSStatus(AUEventSampleTime when, uint8_t cable, const MIDIEventList *l) {
          const auto base = static_cast<int>(static_cast<double>(when) - self->time);
          const MIDIEventPacket *p = &l->packet[0];
          for (UInt32 i = 0; i < l->numPackets; ++i, p = MIDIEventPacketNext(p))
          {
            auto s = format("%d/%d:", base + static_cast<int>(p->timeStamp), cable);
            for (UInt32 w = 0; w < p->wordCount; ++w) s += format(w ? " %08x" : "%08x", p->words[w]);
            self->sent.push_back(s);
          }
          return noErr;
        };
  }
  std::string takeSent()
  {
    const auto s = join(sent);
    sent.clear();
    return s;
  }
};

void sendNote(uint16_t type, uint32_t time, int16_t port, int16_t channel, int16_t key, double velocity,
              int32_t id = -1, uint16_t space = CLAP_CORE_EVENT_SPACE_ID)
{
  toSend.push_back(
      [=](const clap_output_events_t *out)
      {
        const clap_event_note_t n = {
            {sizeof(n), time, space, type, 0}, id, port, channel, key, velocity};
        return out->try_push(out, &n.header);
      });
}
void sendMidi(uint32_t time, uint8_t a, uint8_t b, uint8_t c, uint16_t port = 0)
{
  toSend.push_back(
      [=](const clap_output_events_t *out)
      {
        const clap_event_midi_t m = {
            {sizeof(m), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0}, port, {a, b, c}};
        return out->try_push(out, &m.header);
      });
}
void sendSysEx(uint32_t time, uint32_t size)
{
  toSend.push_back(
      [=](const clap_output_events_t *out)
      {
        std::vector<uint8_t> data(size, 0x11);
        data.front() = 0xF0;
        data.back() = 0xF7;
        const clap_event_midi_sysex_t m = {
            {sizeof(m), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI_SYSEX, 0}, 0, data.data(), size};
        const bool ok = out->try_push(out, &m.header);
        std::fill(data.begin(), data.end(), 0x55);  // it was only valid during the call
        return ok;
      });
}

// ------------------------------------------------------------------------ input

void inputCLAP()
{
  Host h("clap");
  h.start();
  h.midi(10, {0x92, 60, 127});
  h.midi(20, {0xA2, 60, 127});
  h.midi(30, {0x82, 60, 0});
  h.midi(40, {0x92, 61, 127});
  h.midi(50, {0x92, 61, 0});
  h.midi(60, {0xB2, 7, 99});
  h.midi(70, {0xC2, 5});
  check("notes and pressure are typed, the rest is raw", h.render(),
        "10 on c2 k60 v1.00 id0 | 20 pressure c2 k60 1.00 id0 | 30 off c2 k60 v0.00 id0 | "
        "40 on c2 k61 v1.00 id1 | 50 off c2 k61 v0.00 id1 | 60 midi b20763 | 70 midi c20500");
}

void inputMIDI()
{
  Host h("midi");
  h.start();
  h.midi(10, {0x92, 60, 127});
  h.midi(20, {0xE2, 1, 65});
  h.midi(30, {0xD2, 9});
  h.midi(40, {0xF8});
  h.midi(50, {0x92, 60, 0});
  check("raw MIDI, byte for byte", h.render(),
        "10 midi 923c7f | 20 midi e20141 | 30 midi d20900 | 40 midi f80000 | 50 midi 923c00");
  h.list(5, kMIDIProtocol_2_0, {{0, {0x40923C00, 0xFFFF0000}}});
  check("MIDI 2.0 from the host", h.render(), "5 midi 923c7f");
}

void inputMIDI2()
{
  Host h("midi2");
  check("asks for MIDI 2.0", h.au.AudioUnitMIDIProtocol == kMIDIProtocol_2_0);
  h.start();
  h.midi(10, {0x92, 60, 127});
  check("MIDI 1.0 from the host", h.render(), "10 midi2 40923c00 ffff0000");
  h.list(5, kMIDIProtocol_2_0, {{0, {0x40923C00, 0x12340000}}, {0, {0x40003C01, 0x80000000}}});
  check("full resolution and per-note controllers", h.render(),
        "5 midi2 40923c00 12340000 | 5 midi2 40003c01 80000000");
  h.midi(3, {0xF8});
  check("realtime", h.render(), "3 midi2 10f80000 00000000");
}

void inputPreference()
{
  Host h("clap+midi2");
  check("asks for MIDI 1.0", h.au.AudioUnitMIDIProtocol == kMIDIProtocol_1_0);
  h.start();
  h.list(5, kMIDIProtocol_2_0, {{0, {0x40923C00, 0xFFFF0000}}});
  check("CLAP notes, as the port prefers them", h.render(), "5 on c2 k60 v1.00 id0");
  check("MPE", Host("mpe").au.supportsMPE && !Host("midi").au.supportsMPE);
}

void inputRetrigger()
{
  Host h("clap");
  h.start();
  h.midi(0, {0x90, 60, 127});
  h.render();
  h.midi(100, {0x80, 60, 0});
  h.midi(100, {0x90, 60, 127});
  check("a note held since an earlier block", h.render(),
        "100 off c0 k60 v0.00 id0 | 100 on c0 k60 v1.00 id1");
  h.midi(200, {0x80, 60, 0});
  h.render();

  h.midi(100, {0x80, 62, 0});
  h.midi(100, {0x90, 62, 127});
  check("a short tap in the wrong order", h.render(),
        "100 on c0 k62 v1.00 id2 | 101 off c0 k62 v0.00 id2");
  h.midi(0, {0x90, 62, 127});
  h.midi(9, {0x80, 62, 0});
  check("the next tap has its own id", h.render(), "0 on c0 k62 v1.00 id3 | 9 off c0 k62 v0.00 id3");

  h.midi(0, {0x90, 64, 127});
  h.midi(5, {0x90, 64, 127});
  h.midi(9, {0x80, 64, 0});
  check("an off for two notes ends both", h.render(),
        "0 on c0 k64 v1.00 id4 | 5 on c0 k64 v1.00 id5 | 9 off c0 k64 v0.00 id-1");

  h.midi(0, {0x90, 65, 127});
  h.midi(5, {0xB0, 123, 0});
  h.render();
  h.midi(7, {0x80, 65, 0});
  h.midi(7, {0x90, 65, 127});
  check("the off of a held note after all notes off", h.render(),
        "7 off c0 k65 v0.00 id-1 | 7 on c0 k65 v1.00 id7");
}

void inputChannelState()
{
  Host h("clap");
  h.start();
  h.midi(0, {0xE0, 0, 96});
  h.midi(5, {0xD0, 127});
  h.midi(9, {0x90, 60, 127});
  check("a new note gets the bend and pressure of its channel", h.render(),
        "0 tuning c0 k-1 1.00 id-1 | 5 pressure c0 k-1 1.00 id-1 | 9 on c0 k60 v1.00 id0 | "
        "9 tuning c0 k60 1.00 id0 | 9 pressure c0 k60 1.00 id0");

  h.midi(0, {0xB1, 101, 0});
  h.midi(0, {0xB1, 100, 0});
  h.midi(0, {0xB1, 6, 12});
  h.render();
  h.midi(0, {0xE1, 0, 96});
  check("bend range", h.render(), "0 tuning c1 k-1 6.00 id-1");

  h.stop();
  h.start();
  h.midi(0, {0x91, 60, 127});
  check("survives a restart", h.render(), "0 on c1 k60 v1.00 id0 | 0 tuning c1 k60 6.00 id0");
}

void inputSysEx()
{
  Host h("clap");
  h.start();
  h.midi(3, {0xF0, 1, 2, 3, 4, 5, 6, 7, 8, 0xF7});
  check("complete", h.render(), "3 sysex f00102030405060708f7");

  std::vector<uint8_t> large(20000, 0x22);
  large.front() = 0xF0;
  large.back() = 0xF7;
  h.midi(3, large);
  check("large", h.render(), "3 sysex of 20000");

  h.list(0, kMIDIProtocol_1_0,
         {{0, {0x30160102, 0x03040506}},
          {0, {0x35161112, 0x13141516}},
          {0, {0x30310700, 0}},
          {0, {0x35311700, 0}}});
  check("two groups interleaved", h.render(), "0 sysex f001020304050607f7 | 0 sysex f011121314151617f7");
  h.list(0, kMIDIProtocol_1_0, {{0, {0x30310700, 0}}});
  check("an end without a start", h.render(), "");

  h.list(0, kMIDIProtocol_1_0, {{0, {0x30160102, 0x03040506}}});
  check("first half", h.render(), "");
  h.list(8, kMIDIProtocol_1_0, {{0, {0x30310700, 0}}});
  check("second half in the next block", h.render(), "8 sysex f001020304050607f7");
}

void inputTiming()
{
  Host h("midi");
  h.start();
  h.midi(kFrames + 88, {0xB0, 1, 1});
  h.midi(0, {0xB0, 1, 0});
  check("this block", h.render(), "0 midi b00100");
  check("the next one", h.render(), "88 midi b00101");

  h.list(10, kMIDIProtocol_1_0, {{0, {0x20B00101}}, {40, {0x20B00102}}, {50, {0x20B00103}}});
  check("sample offsets in a list", h.render(), "10 midi b00101 | 50 midi b00102 | 60 midi b00103");
  h.list(10, kMIDIProtocol_1_0, {{123456789012ull, {0x20B00101}}, {123456789099ull, {0x20B00102}}});
  check("host times in a list", h.render(), "10 midi b00101 | 10 midi b00102");

  for (uint8_t i = 0; i < 100; ++i) h.midi(7, {0xB0, 1, i});
  h.render();
  bool inOrder = received.size() == 100;
  for (uint32_t i = 0; inOrder && i < 100; ++i) inOrder = received[i] == format("7 midi b001%02x", i);
  check("events at one time keep their order", inOrder);
  h.list(500, kMIDIProtocol_1_0, {{5, {0x20B00101}}, {20, {0x20B00102}}});
  check("a packet past the end stays behind the others", h.render(),
        "505 midi b00101 | 511 midi b00102");
}

void inputReset()
{
  Host h("clap");
  h.start();
  h.midi(0, {0xE0, 0, 96});
  h.midi(0, {0x90, 60, 127});
  h.list(0, kMIDIProtocol_1_0, {{0, {0x30160102, 0x03040506}}});
  h.render();
  calls.clear();
  [h.au reset];
  check("the plugin is reset", calls, "R");
  h.midi(4, {0x80, 60, 0});
  h.midi(4, {0x90, 60, 127});
  h.list(4, kMIDIProtocol_1_0, {{0, {0x30310700, 0}}});
  check("nothing is held, bent or half received", h.render(),
        "4 on c0 k60 v1.00 id1 | 5 off c0 k60 v0.00 id1");

  [h.au reset];
  h.time -= kFrames;
  h.midi(6, {0x90, 61, 127});
  check("a host may start again at the same time", h.render(), "6 on c0 k61 v1.00 id2");

  h.stop();
  calls.clear();
  [h.au reset];
  check("not while it is inactive", calls, "");
}

// ------------------------------------------------------------------------ output

void outputMessages()
{
  Host h("clap");
  h.listen();
  h.start();
  sendNote(CLAP_EVENT_NOTE_ON, 0, 0, 1, 60, 1.0);
  sendNote(CLAP_EVENT_NOTE_ON, 100, 0, 1, 61, 0.001);
  sendNote(CLAP_EVENT_NOTE_ON, 100, 0, 1, 62, 64.0 / 127.0 - 1e-9);
  sendNote(CLAP_EVENT_NOTE_ON, 100, 0, 1, 63, 1.5);
  sendNote(CLAP_EVENT_NOTE_OFF, 200, 0, 1, 60, 0.5);
  sendNote(CLAP_EVENT_NOTE_CHOKE, 200, 0, 1, 61, 0.0);
  sendMidi(300, 0xC1, 5, 99);
  sendMidi(300, 0xF8, 99, 99);
  sendMidi(300, 0xB1, 7, 100);
  h.render();
  check("one call per message, each at its own time", h.takeSent(),
        "0/0:913c7f | 100/0:913d01 | 100/0:913e40 | 100/0:913f7f | 200/0:813c40 | 200/0:813d00 | "
        "300/0:c105 | 300/0:f8 | 300/0:b10764");

  sendNote(CLAP_EVENT_NOTE_OFF, 9999, -1, -1, -1, 0.0);
  h.render();
  check("wildcards, and a time past the block", h.takeSent(), "511/0:813e00 | 511/0:813f00");
  sendNote(CLAP_EVENT_NOTE_ON, 0, 0, 1, 60, 1.0, -1, 77);
  h.render();
  check("an event of another space", h.takeSent(), "");
  bool all = true;
  for (bool ok : sendResults) all &= ok;
  check("try_push accepts everything", all);
}

void outputPorts()
{
  Host h("clap");
  NSArray<NSString *> *names = h.au.MIDIOutputNames;
  check("a name for every port",
        [[names componentsJoinedByString:@", "] isEqualToString:@"Notes, MIDI Out 2, MIDI Out 3"]);
  h.listen();
  h.start();
  sendNote(CLAP_EVENT_NOTE_ON, 0, 2, 0, 60, 1.0);
  sendMidi(0, 0xB0, 1, 2, 1);
  sendMidi(0, 0xB0, 1, 2, 3);
  h.render();
  auto sent = h.sent;
  std::sort(sent.begin(), sent.end());
  check("the port is the cable", join(sent), "0/1:b00102 | 0/2:903c7f");
}

void outputLists()
{
  Host h("clap");
  h.listenToLists(kMIDIProtocol_1_0);
  h.start();
  sendNote(CLAP_EVENT_NOTE_ON, 0, 0, 1, 60, 1.0);
  sendNote(CLAP_EVENT_NOTE_ON, 100, 2, 1, 61, 1.0);
  sendMidi(300, 0xF8, 0, 0);
  h.render();
  check("MIDI 1.0", h.takeSent(), "0/0:20913c7f | 300/0:10f80000 | 100/2:20913d7f");

  for (uint32_t i = 0; i < 20000; ++i) sendMidi(i / 40, 0xB0, i & 0x7F, (i >> 7) & 0x7F);
  h.render();
  size_t words = 0;
  for (auto &s : h.sent) words += static_cast<size_t>(std::count(s.begin(), s.end(), ' ')) + 1;
  check("20000 events in one block", format("%zu", words), "20000");
  h.sent.clear();

  sendSysEx(0, 100000);
  sendNote(CLAP_EVENT_NOTE_OFF, 1, 0, 1, 60, 0.0);
  h.render();
  check("a note off behind a large SysEx", h.sent.back(), "1/0:20813c00");
}

void outputMIDI2()
{
  Host h("clap");
  h.listenToLists(kMIDIProtocol_2_0);
  h.start();
  sendNote(CLAP_EVENT_NOTE_ON, 5, 0, 1, 60, 0.5);
  h.render();
  check("full resolution", h.takeSent(), "5/0:40913c00 80000000");
}

void outputLargeSysEx()
{
  Host h("clap");
  h.listen();
  h.start();
  sendSysEx(5, 20000);
  h.render();
  check("in one piece", h.takeSent(), "5/0:20000 bytes");
}

void outputLateBlock()
{
  Host h("clap");
  h.start();
  h.render();
  h.listen();
  sendMidi(1, 0xB0, 1, 1);
  h.render();
  check("set while rendering", h.takeSent(), "1/0:b00101");
  h.au.MIDIOutputEventBlock = nil;
  sendMidi(1, 0xB0, 1, 1);
  h.render();
  check("and removed", h.takeSent(), "");
}

void outputHangingNotes()
{
  Host h("clap");
  h.listen();
  h.start();
  sendNote(CLAP_EVENT_NOTE_ON, 0, 0, 1, 60, 1.0);
  h.render();
  h.sent.clear();
  [h.au reset];
  h.render();
  check("end after a reset", h.takeSent(), "0/0:813c00");

  sendNote(CLAP_EVENT_NOTE_ON, 0, 0, 1, 61, 1.0);
  h.render();
  h.sent.clear();
  h.stop();
  h.listen();  // the framework forgets the block
  h.start();
  h.render();
  check("end after a restart", h.takeSent(), "0/0:813d00");
  h.render();
  check("once", h.takeSent(), "");
}

// The host sets its blocks over and over while another thread renders.
void outputBlockRace()
{
  Host h("clap");
  h.start();
  std::atomic<bool> done{false};
  std::atomic<int> count{0};
  std::thread renderer(
      [&]
      {
        while (!done)
        {
          sendMidi(1, 0xB0, 1, 1);
          h.render();
        }
      });
  for (int i = 0; i < 2000; ++i)
  {
    @autoreleasepool
    {
      std::vector<int> captured(64, 1);
      auto *counter = &count;
      h.au.MIDIOutputEventBlock = ^OSStatus(AUEventSampleTime, uint8_t, NSInteger, const uint8_t *) {
        *counter += captured[63];
        return noErr;
      };
    }
  }
  done = true;
  renderer.join();
  check("survives", true);
}

// ------------------------------------------------------------------------ life cycle

void allocateTwice()
{
  Host h("clap");
  h.start();
  h.midi(0, {0x90, 60, 127});
  h.render();
  calls.clear();
  h.start();
  check("the plugin is deactivated in between", calls, "DA");
  h.midi(0, {0x90, 60, 127});
  check("and plays", h.render(), "0 on c0 k60 v1.00 id0");
}

// A v2 host gets the audio unit through Apple's bridge.
void bridge()
{
  received.clear();
  toSend.clear();
  [AUAudioUnit registerSubclass:[BridgedAudioUnit class]
         asComponentDescription:kDescription
                           name:@"Free Audio: MIDI test"
                        version:1];
  AudioComponent component = AudioComponentFindNext(nullptr, &kDescription);
  AudioUnit unit = nullptr;
  if (!component || AudioComponentInstanceNew(component, &unit) != noErr)
  {
    check("instantiates", false);
    return;
  }
  static std::vector<std::string> sent;
  sent.clear();
  const auto callback =
      [](void *, const AudioTimeStamp *stamp, UInt32 output, const MIDIPacketList *list)
  {
    const MIDIPacket *p = &list->packet[0];
    for (UInt32 i = 0; i < list->numPackets; ++i, p = MIDIPacketNext(p))
      sent.push_back(format("%.0f/%u:", stamp->mSampleTime + static_cast<double>(p->timeStamp), output) +
                     hex(p->data, p->length));
    return static_cast<OSStatus>(noErr);
  };
  const auto setCallback = [&]
  {
    const AUMIDIOutputCallbackStruct c = {callback, nullptr};
    return AudioUnitSetProperty(unit, kAudioUnitProperty_MIDIOutputCallback, kAudioUnitScope_Global, 0,
                                &c, sizeof(c));
  };
  AudioUnitInitialize(unit);
  check("accepts a callback after initialization", setCallback() == noErr);
  MusicDeviceMIDIEvent(unit, 0x90, 60, 127, 30);
  sendMidi(256, 0xB0, 1, 1);

  std::vector<float> audio(2 * kFrames);
  struct
  {
    AudioBufferList list;
    AudioBuffer second;
  } buffers;
  buffers.list.mNumberBuffers = 2;
  for (uint32_t c = 0; c < 2; ++c)
    (&buffers.list.mBuffers[0])[c] = {1, kFrames * 4, audio.data() + c * kFrames};
  AudioUnitRenderActionFlags flags = 0;
  AudioTimeStamp stamp = {};
  stamp.mSampleTime = 48000;
  stamp.mFlags = kAudioTimeStampSampleTimeValid;
  check("renders", AudioUnitRender(unit, &flags, &stamp, 0, kFrames, &buffers.list) == noErr);
  check("input", join(received), "30 on c0 k60 v1.00 id0");
  check("output keeps its offset", join(sent), "48256/0:b00101");
  AudioUnitUninitialize(unit);
  AudioComponentInstanceDispose(unit);
}

// The host sets another block from inside its MIDI output block, while the unit renders.
void outputReentrant()
{
  Host h("midi");
  auto *host = &h;
  int first = 0;
  auto *count = &first;
  h.au.MIDIOutputEventBlock = ^OSStatus(AUEventSampleTime, uint8_t, NSInteger, const uint8_t *) {
    ++*count;
    host->listen();
    return noErr;
  };
  h.start();
  calls.clear();
  sendMidi(3, 0x90, 60, 100);
  sendMidi(4, 0xB0, 1, 2);
  h.render();
  check("the old block gets the rest of the block", first == 2 && h.sent.empty());
  sendMidi(5, 0xB0, 1, 3);
  h.render();
  check("the new one gets the next", h.takeSent(), "5/0:b00103");
  check("the old one nothing", first == 2);
}

// The placeholder output is not what a plugin with an audio input gets its sample rate from.
void inputOnly()
{
  Host h("input-only");
  check("busses", h.au.inputBusses.count == 1 && h.au.outputBusses.count == 1);
  AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:96000 channels:2];
  check("takes the format", [h.au.inputBusses[0] setFormat:format error:nil]);
  h.start();
  check("sample rate", activeSampleRate == 96000);
}

// ------------------------------------------------------------------------ the host apps

void hostParser()
{
  free_audio::auv3_host::MIDIParser parser;
  std::vector<std::string> messages;
  const auto feed = [&](std::vector<uint8_t> packet)
  {
    messages.clear();
    parser.feed(packet.data(), packet.size(), [&](const uint8_t *m, size_t size)
                { messages.push_back(size > 32 ? format("%zu bytes", size) : hex(m, size)); });
    return join(messages);
  };
  check("a chord", feed({0x80, 60, 0, 0x80, 64, 0, 0xC1, 5, 0xF8, 0x90, 60, 1}),
        "803c00 | 804000 | c105 | f8 | 903c01");
  check("SysEx", feed({0xF0, 1, 2, 0xF7, 0x90, 60, 1}), "f00102f7 | 903c01");
  check("SysEx over three packets, first", feed({0xF0, 1, 2}), "");
  check("second, with a clock inside", feed({3, 0xF8, 4}), "f8");
  check("third", feed({5, 0xF7, 0x80, 60, 0}), "f00102030405f7 | 803c00");
  check("an unfinished SysEx", feed({0xF0, 1, 2, 0x90, 60, 1, 3, 0xF7}), "903c01");
  check("a message cut short", feed({0x90, 60}), "");

  std::vector<uint8_t> large(65535, 1);
  large.front() = 0xF0;
  large.back() = 0xF7;
  check("the longest SysEx", feed(large), "65535 bytes");
  large.insert(large.begin() + 1, 1);
  check("one that is too long", feed(large), "");
}

void hostQueue()
{
  free_audio::auv3_host::MIDIOutputQueue queue(64);
  std::vector<uint8_t> out;
  const std::vector<uint8_t> big(70, 1), thirty(30, 2);
  check("too large", !queue.push(big.data(), 70));
  check("fits", queue.push(thirty.data(), 30));
  check("does not fit any more", !queue.push(thirty.data(), 30));
  check("comes out", queue.pop(out) && out == thirty && !queue.pop(out));

  // across the end of the buffer, from another thread
  std::thread writer(
      [&]
      {
        for (uint32_t i = 0; i < 100000; ++i)
        {
          uint8_t message[20];
          const uint32_t size = 1 + i % 20;
          for (uint32_t b = 0; b < size; ++b) message[b] = static_cast<uint8_t>(i + b);
          while (!queue.push(message, size)) std::this_thread::yield();
        }
      });
  bool ok = true;
  for (uint32_t i = 0; i < 100000; ++i)
  {
    while (!queue.pop(out)) std::this_thread::yield();
    ok &= out.size() == 1 + i % 20;
    for (uint32_t b = 0; b < out.size(); ++b) ok &= out[b] == static_cast<uint8_t>(i + b);
  }
  writer.join();
  check("nothing lost or mixed up", ok);
}

// An audio unit without audio outputs gets and sends MIDI through the source node of the host apps.
void hostSourceNode()
{
  Host h("no-audio");
  check("one silent output", h.au.outputBusses.count == 1 &&
                                 h.au.outputBusses[0].format.channelCount == 2 &&
                                 [h.au.channelCapabilities isEqual:@[ @0, @2 ]]);
  h.time = 0;
  h.listen();
  h.start();
  AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000 channels:2];
  AVAudioEngine *engine = [[AVAudioEngine alloc] init];
  [engine enableManualRenderingMode:AVAudioEngineManualRenderingModeOffline
                             format:format
                  maximumFrameCount:kFrames
                              error:nil];
  AVAudioSourceNode *node = free_audio::auv3_host::makeSourceNode(h.au, 0, format);
  [engine attachNode:node];
  [engine connect:node to:engine.mainMixerNode format:format];
  check("starts", [engine startAndReturnError:nil]);
  const uint8_t controller[] = {0xB0, 1, 99};
  h.schedule(AUEventSampleTimeImmediate, 0, 3, controller);
  sendMidi(0, 0xB0, 1, 98);
  AVAudioPCMBuffer *buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:kFrames];
  check("renders", [engine renderOffline:kFrames toBuffer:buffer
                                   error:nil] == AVAudioEngineManualRenderingStatusSuccess);
  check("input", join(received), "0 midi b00163");
  check("output", h.sent.size() == 1 && h.sent[0].find(":b00162") != std::string::npos);
  float peak = 0;
  for (uint32_t i = 0; i < kFrames; ++i) peak = std::max(peak, std::fabs(buffer.floatChannelData[0][i]));
  check("silence", peak == 0);
  [engine stop];
}

const struct
{
  const char *name;
  void (*run)();
} kTests[] = {
    {"input-clap", inputCLAP},
    {"input-midi", inputMIDI},
    {"input-midi2", inputMIDI2},
    {"input-preference", inputPreference},
    {"input-retrigger", inputRetrigger},
    {"input-channel-state", inputChannelState},
    {"input-sysex", inputSysEx},
    {"input-timing", inputTiming},
    {"input-reset", inputReset},
    {"output-messages", outputMessages},
    {"output-ports", outputPorts},
    {"output-lists", outputLists},
    {"output-midi2", outputMIDI2},
    {"output-large-sysex", outputLargeSysEx},
    {"output-late-block", outputLateBlock},
    {"output-hanging-notes", outputHangingNotes},
    {"output-block-race", outputBlockRace},
    {"allocate-twice", allocateTwice},
    {"bridge", bridge},
    {"output-reentrant", outputReentrant},
    {"input-only", inputOnly},
    {"host-parser", hostParser},
    {"host-queue", hostQueue},
    {"host-source-node", hostSourceNode},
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
    @autoreleasepool
    {
      t.run();
    }
    if (failures == before) printf("  ok\n");
  }
  printf("%d checks, %d failed\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
