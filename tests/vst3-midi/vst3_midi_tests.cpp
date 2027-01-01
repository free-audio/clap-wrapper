/*
 * Unit tests of the VST3 wrapper's MIDI transport, in and out. A plain executable: each
 * check that fails prints where, and the exit code is non-zero if there was one.
 */

#include "detail/vst3/process.h"
#include "detail/vst3/parameter.h"

#include <pluginterfaces/vst/ivstmidicontrollers.h>
#include <pluginterfaces/vst/ivstnoteexpression.h>
#include <public.sdk/source/vst/hosting/eventlist.cpp>
#include <public.sdk/source/vst/hosting/parameterchanges.cpp>

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

// lives in wrapasvst3.cpp, which is not part of this test; the names used here are ASCII
void utf8_to_utf16l(const char *utf8string, uint16_t *target, size_t targetsize)
{
  size_t i = 0;
  for (; utf8string[i] && i + 1 < targetsize; ++i) target[i] = static_cast<uint8_t>(utf8string[i]);
  target[i] = 0;
}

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

constexpr int32 blockSize = 512;

union AnyEvent
{
  clap_event_header_t header;
  clap_event_note_t note;
  clap_event_midi_t midi;
  clap_event_midi_sysex_t sysex;
  clap_event_param_value_t param;
  clap_event_note_expression_t expression;
};

std::function<void(const clap_process_t *)> onProcess;

clap_process_status CLAP_ABI pluginProcess(const clap_plugin_t *, const clap_process_t *p)
{
  if (onProcess) onProcess(p);
  return CLAP_PROCESS_CONTINUE;
}

// a process adapter with a plugin that records what it receives
struct Fixture
{
  clap_plugin_t plugin{};
  BusList audioIn{kAudio, kInput}, audioOut{kAudio, kOutput};
  ParameterContainer parameters;
  std::vector<clap_id> gestures;
  Clap::ProcessAdapter adapter;
  std::vector<AnyEvent> received;

  explicit Fixture(uint32_t dialects = CLAP_NOTE_DIALECT_CLAP, bool polyPressure = true,
                   uint32_t preferred = CLAP_NOTE_DIALECT_CLAP)
  {
    plugin.process = pluginProcess;
    parameters.init(8);
    adapter.setupProcessing(&plugin, nullptr, audioIn, audioOut, blockSize, 1, 1, parameters, nullptr,
                            nullptr, gestures, polyPressure, true, dialects, preferred);
  }

  ParamID addController(uint8_t channel, uint8_t controller)
  {
    const auto id = static_cast<ParamID>(1000 + parameters.getParameterCount());
    parameters.addParameter(Vst3Parameter::create(0, channel, controller, id));
    return id;
  }

  void run(IEventList *in, IParameterChanges *params = nullptr, IEventList *out = nullptr)
  {
    ProcessData data;
    data.numSamples = blockSize;
    data.inputEvents = in;
    data.outputEvents = out;
    data.inputParameterChanges = params;
    adapter.process(data);
  }

  // everything the plugin gets for these events
  const std::vector<AnyEvent> &receive(IEventList *in, IParameterChanges *params = nullptr)
  {
    received.clear();
    onProcess = [this](const clap_process_t *p)
    {
      for (uint32_t i = 0; i < p->in_events->size(p->in_events); ++i)
      {
        auto *header = p->in_events->get(p->in_events, i);
        AnyEvent e{};
        std::memcpy(&e, header, header->size);
        received.push_back(e);
      }
    };
    run(in, params);
    onProcess = nullptr;
    return received;
  }

  // the plugin sends, the host's list receives
  void send(EventList &out, const std::function<void(const clap_output_events_t *)> &body)
  {
    onProcess = [&](const clap_process_t *p) { body(p->out_events); };
    run(nullptr, nullptr, &out);
    onProcess = nullptr;
  }
};

Event noteOn(int32 id, int16 channel, int16 pitch, float velocity, int32 offset = 0)
{
  Event e{};
  e.type = Event::kNoteOnEvent;
  e.sampleOffset = offset;
  e.noteOn.noteId = id;
  e.noteOn.channel = channel;
  e.noteOn.pitch = pitch;
  e.noteOn.velocity = velocity;
  return e;
}

Event noteOff(int32 id, int16 channel, int16 pitch, float velocity, int32 offset = 0)
{
  Event e{};
  e.type = Event::kNoteOffEvent;
  e.sampleOffset = offset;
  e.noteOff.noteId = id;
  e.noteOff.channel = channel;
  e.noteOff.pitch = pitch;
  e.noteOff.velocity = velocity;
  return e;
}

Event pressure(int32 id, int16 channel, int16 pitch, float value)
{
  Event e{};
  e.type = Event::kPolyPressureEvent;
  e.polyPressure.noteId = id;
  e.polyPressure.channel = channel;
  e.polyPressure.pitch = pitch;
  e.polyPressure.pressure = value;
  return e;
}

Event expression(int32 id, NoteExpressionTypeID type, double value)
{
  Event e{};
  e.type = Event::kNoteExpressionValueEvent;
  e.noteExpressionValue.noteId = id;
  e.noteExpressionValue.typeId = type;
  e.noteExpressionValue.value = value;
  return e;
}

template <typename T>
clap_event_header_t header(uint16_t type, uint32_t time = 0, uint32_t flags = 0)
{
  return {sizeof(T), time, CLAP_CORE_EVENT_SPACE_ID, type, flags};
}

bool pushNote(const clap_output_events_t *out, uint16_t type, int32_t id, int16_t channel, int16_t key,
              double velocity, uint32_t time = 0, uint32_t flags = 0, uint16_t space = 0)
{
  clap_event_note_t e{};
  e.header = header<clap_event_note_t>(type, time, flags);
  e.header.space_id = space;
  e.note_id = id;
  e.port_index = 0;
  e.channel = channel;
  e.key = key;
  e.velocity = velocity;
  return out->try_push(out, &e.header);
}

bool pushMidi(const clap_output_events_t *out, uint8_t status, uint8_t d1, uint8_t d2, uint32_t time = 0)
{
  clap_event_midi_t e{};
  e.header = header<clap_event_midi_t>(CLAP_EVENT_MIDI, time);
  e.data[0] = status;
  e.data[1] = d1;
  e.data[2] = d2;
  return out->try_push(out, &e.header);
}

bool pushSysEx(const clap_output_events_t *out, uint8_t fill, uint32_t size)
{
  const std::vector<uint8_t> bytes(size, fill);
  clap_event_midi_sysex_t e{};
  e.header = header<clap_event_midi_sysex_t>(CLAP_EVENT_MIDI_SYSEX);
  e.buffer = bytes.data();
  e.size = size;
  return out->try_push(out, &e.header);
}

bool isMidi(const AnyEvent &e, uint8_t status, uint8_t d1, uint8_t d2)
{
  return e.header.type == CLAP_EVENT_MIDI && e.midi.data[0] == status && e.midi.data[1] == d1 &&
         e.midi.data[2] == d2;
}

// ---------------------------------------------------------------------------- parameters

void testSteppedValues()
{
  for (int steps : {1, 2, 22, 49, 127, 1000})
  {
    clap_param_info_t info{};
    info.id = 1;
    info.flags = CLAP_PARAM_IS_STEPPED;
    info.min_value = -3;
    info.max_value = steps - 3;
    IPtr<Vst3Parameter> p = owned(Vst3Parameter::create(&info, nullptr));
    int wrong = 0;
    for (int n = 0; n <= steps; ++n)
    {
      if (p->asClapValue(n / static_cast<double>(steps)) != n - 3) ++wrong;
      if (p->asClapValue(static_cast<float>(n) / static_cast<float>(steps)) != n - 3) ++wrong;
      if (p->asClapValue(p->asVst3Value(n - 3)) != n - 3) ++wrong;
    }
    CHECK(wrong == 0);
    CHECK(p->asClapValue(1.5) == steps - 3);
    CHECK(p->asClapValue(-0.5) == -3);
  }

  clap_param_info_t info{};
  info.max_value = 10;
  IPtr<Vst3Parameter> p = owned(Vst3Parameter::create(&info, nullptr));
  CHECK(p->asClapValue(0.123) == 0.123 * 10);
}

void testMidiParameters()
{
  auto title = [](Vst3Parameter &p)
  {
    std::string s;
    for (auto *c = p.getInfo().title; *c; ++c) s.push_back(static_cast<char>(*c));
    return s;
  };
  IPtr<Vst3Parameter> bend = owned(Vst3Parameter::create(0, 2, kPitchBend, 1));
  CHECK(bend->asClapValue(bend->getInfo().defaultNormalizedValue) == 8192);
  CHECK(title(*bend) == "MIDI Ch 3 Pitch Bend");
  IPtr<Vst3Parameter> cc = owned(Vst3Parameter::create(0, 0, 74, 2));
  CHECK(title(*cc) == "MIDI Ch 1 CC 74");
}

// ---------------------------------------------------------------------------- input

void testControllerValues()
{
  Fixture f;
  const auto cc = f.addController(1, 64), bend = f.addController(1, kPitchBend);
  int wrong = 0;
  for (int n = 0; n < 128; ++n)
  {
    ParameterChanges changes(2);
    int32 index;
    changes.addParameterData(cc, index)->addPoint(0, n / 127.f, index);
    auto &r = f.receive(nullptr, &changes);
    if (r.size() != 1 || !isMidi(r[0], 0xB1, 64, static_cast<uint8_t>(n))) ++wrong;
  }
  CHECK(wrong == 0);
  ParameterChanges changes(2);
  int32 index;
  changes.addParameterData(bend, index)->addPoint(0, 0.5, index);
  auto &r = f.receive(nullptr, &changes);
  CHECK(r.size() == 1 && isMidi(r[0], 0xE1, 0, 64));
}

void testEveryPoint()
{
  Fixture f;
  const auto sustain = f.addController(0, 64);
  clap_param_info_t info{};
  info.id = 7;
  info.max_value = 1;
  f.parameters.addParameter(Vst3Parameter::create(&info, nullptr));

  ParameterChanges changes(2);
  int32 index;
  auto *q = changes.addParameterData(sustain, index);
  q->addPoint(10, 1.0, index);
  q->addPoint(20, 0.0, index);
  q->addPoint(30, 1.0, index);
  q = changes.addParameterData(7, index);
  q->addPoint(5, 0.25, index);
  q->addPoint(25, 0.75, index);
  EventList in(4);
  auto on = noteOn(1, 0, 60, 1.f, 15);
  in.addEvent(on);

  auto &r = f.receive(&in, &changes);
  CHECK(r.size() == 6);
  if (r.size() != 6) return;
  const uint32_t times[]{5, 10, 15, 20, 25, 30};
  for (int i = 0; i < 6; ++i) CHECK(r[i].header.time == times[i]);
  CHECK(r[0].param.value == 0.25);
  CHECK(isMidi(r[1], 0xB0, 64, 127));
  CHECK(r[2].header.type == CLAP_EVENT_NOTE_ON);
  CHECK(isMidi(r[3], 0xB0, 64, 0));
  CHECK(r[4].param.value == 0.75);
  CHECK(isMidi(r[5], 0xB0, 64, 127));
}

// at the same sample: the order of the list, then controllers after notes
void testSameSampleOrder()
{
  Fixture f;
  const auto cc = f.addController(0, 1);
  ParameterChanges changes(1);
  int32 index;
  changes.addParameterData(cc, index)->addPoint(8, 1.0, index);
  EventList in(8);
  for (auto e : {noteOff(1, 0, 60, 0, 8), noteOn(2, 0, 60, 1, 8), noteOn(3, 0, 61, 1, 2)})
    in.addEvent(e);
  auto &r = f.receive(&in, &changes);
  CHECK(r.size() == 4);
  if (r.size() != 4) return;
  CHECK(r[0].note.key == 61);
  CHECK(r[1].header.type == CLAP_EVENT_NOTE_OFF);
  CHECK(r[2].header.type == CLAP_EVENT_NOTE_ON);
  CHECK(r[3].header.type == CLAP_EVENT_MIDI);
}

void testMidiDialectNotes()
{
  for (uint32_t dialect : {CLAP_NOTE_DIALECT_MIDI, CLAP_NOTE_DIALECT_MIDI_MPE})
  {
    Fixture f(dialect);
    EventList in(8);
    for (auto e : {noteOn(1, 3, 60, 100 / 127.f), noteOn(2, 3, 61, 0.001f),
                   pressure(1, 3, 60, 70 / 127.f), noteOff(1, 3, 60, 64 / 127.f, 9)})
      in.addEvent(e);
    auto &r = f.receive(&in);
    CHECK(r.size() == 4);
    if (r.size() != 4) continue;
    CHECK(isMidi(r[0], 0x93, 60, 100));
    CHECK(isMidi(r[1], 0x93, 61, 1));
    CHECK(isMidi(r[2], 0xA3, 60, 70));
    CHECK(isMidi(r[3], 0x83, 60, 64));
    CHECK(r[3].header.time == 9);
  }
  // a port that takes both keeps CLAP notes, with their ids
  Fixture f(CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI);
  EventList in(1);
  auto on = noteOn(5, 0, 60, 1);
  in.addEvent(on);
  auto &r = f.receive(&in);
  CHECK(r.size() == 1 && r[0].header.type == CLAP_EVENT_NOTE_ON && r[0].note.note_id == 5);
}

void testPreferredDialect()
{
  constexpr uint32_t clap = CLAP_NOTE_DIALECT_CLAP, midi = CLAP_NOTE_DIALECT_MIDI,
                     mpe = CLAP_NOTE_DIALECT_MIDI_MPE, midi2 = CLAP_NOTE_DIALECT_MIDI2;
  const struct
  {
    uint32_t supported, preferred;
    bool asMidi;
  } cases[] = {
      {clap | midi, clap, false},
      {clap | midi, midi, true},
      {clap | midi | mpe, mpe, true},
      {clap | mpe, midi, false},            // prefers what it does not support
      {clap | midi | midi2, midi2, false},  // no MIDI 2.0 input in the wrapper
      {clap | midi, 0, false},
      {midi, clap, true},
      {midi | midi2, midi2, true},
  };
  for (const auto &c : cases)
  {
    Fixture f(c.supported, true, c.preferred);
    EventList in(4);
    for (auto e : {noteOn(5, 2, 60, 1.f), pressure(5, 2, 60, 1.f), noteOff(5, 2, 60, 0.f, 9)})
      in.addEvent(e);
    auto &r = f.receive(&in);
    CHECK(r.size() == 3);
    if (r.size() != 3) continue;
    if (c.asMidi)
    {
      CHECK(isMidi(r[0], 0x92, 60, 127));
      CHECK(isMidi(r[1], 0xA2, 60, 127));
      CHECK(isMidi(r[2], 0x82, 60, 0));
    }
    else
    {
      CHECK(r[0].header.type == CLAP_EVENT_NOTE_ON);
      CHECK(r[1].header.type == CLAP_EVENT_NOTE_EXPRESSION);
      CHECK(r[2].header.type == CLAP_EVENT_NOTE_OFF);
    }
  }
}

void testPolyPressure()
{
  {
    Fixture f;
    EventList in(8);
    // two notes without an id, then pressure on the second and on a key that is not held,
    // with the id 0 that the SDK's own hosts leave in the event
    for (auto e : {noteOn(-1, 2, 60, 1), noteOn(-1, 2, 64, 1), pressure(-1, 2, 64, 0.5f),
                   pressure(0, 2, 65, 0.25f)})
      in.addEvent(e);
    auto &r = f.receive(&in);
    CHECK(r.size() == 4);
    if (r.size() == 4)
    {
      CHECK(r[2].expression.expression_id == CLAP_NOTE_EXPRESSION_PRESSURE);
      CHECK(r[2].expression.key == 64 && r[2].expression.channel == 2);
      CHECK(r[2].expression.note_id == -1 && r[2].expression.value == 0.5);
      CHECK(r[3].expression.expression_id == CLAP_NOTE_EXPRESSION_PRESSURE);
      CHECK(r[3].expression.key == 65 && r[3].expression.channel == 2);
      CHECK(r[3].expression.note_id == -1 && r[3].expression.value == 0.25);
      CHECK(r[3].expression.port_index == 0);
    }
  }
  {
    Fixture f;
    EventList in(8);
    for (auto e : {noteOn(9, 0, 60, 1), pressure(9, 0, 60, 1.f)}) in.addEvent(e);
    auto &r = f.receive(&in);
    CHECK(r.size() == 2 && r[1].expression.note_id == 9);
  }
  {
    // as MIDI: every 7 bit value survives, on the event's own key
    Fixture f(CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI, false);
    int wrong = 0;
    for (int n = 0; n < 128; ++n)
    {
      EventList in(1);
      auto e = pressure(-1, 1, 72, n / 127.f);
      in.addEvent(e);
      auto &r = f.receive(&in);
      if (r.size() != 1 || !isMidi(r[0], 0xA1, 72, static_cast<uint8_t>(n))) ++wrong;
    }
    CHECK(wrong == 0);
  }
}

void testExpressions()
{
  Fixture f;
  EventList in(8);
  for (auto e : {noteOn(1, 0, 60, 1), expression(1, kVolumeTypeID, 0.25),
                 expression(1, kVolumeTypeID, 1), expression(1, kTuningTypeID, 0.5)})
    in.addEvent(e);
  auto &r = f.receive(&in);
  CHECK(r.size() == 4);
  if (r.size() != 4) return;
  CHECK(r[1].expression.value == 1.0);  // 0 dB
  CHECK(r[2].expression.value == 4.0);  // +12 dB
  CHECK(r[3].expression.value == 0.0);
}

size_t expressionsFor(Fixture &f, int32 id)
{
  EventList in(1);
  auto e = expression(id, kPanTypeID, 0.5);
  in.addEvent(e);
  return f.receive(&in).size();
}

void testActiveNotes()
{
  {
    // the same id twice, as after an id was reused: one event per expression
    Fixture f;
    EventList in(4);
    for (auto e : {noteOn(7, 0, 60, 1), noteOff(7, 0, 60, 0), noteOn(7, 0, 62, 1)}) in.addEvent(e);
    f.run(&in);
    CHECK(expressionsFor(f, 7) == 1);
    CHECK(f.received.size() == 1 && f.received[0].expression.key == 62);
  }
  {
    // NOTE_END with wildcards ends the note, NOTE_END for another key does not
    Fixture f;
    EventList in(4), out(4);
    for (auto e : {noteOn(7, 0, 60, 1), noteOn(8, 0, 64, 1)}) in.addEvent(e);
    f.run(&in);
    f.send(out, [](const clap_output_events_t *o) { pushNote(o, CLAP_EVENT_NOTE_END, -1, 0, 60, 0); });
    CHECK(expressionsFor(f, 7) == 0);
    CHECK(expressionsFor(f, 8) == 1);
  }
  {
    // the tail of a released note ends without an id while its key is held again
    Fixture f;
    EventList in(4), out(4);
    for (auto e : {noteOn(1, 0, 60, 1), noteOff(1, 0, 60, 0), noteOn(2, 0, 60, 1)}) in.addEvent(e);
    f.run(&in);
    f.send(out, [](const clap_output_events_t *o) { pushNote(o, CLAP_EVENT_NOTE_END, -1, 0, 60, 0); });
    CHECK(expressionsFor(f, 1) == 0);
    CHECK(expressionsFor(f, 2) == 1);
    f.send(out, [](const clap_output_events_t *o) { pushNote(o, CLAP_EVENT_NOTE_END, -1, 0, 60, 0); });
    CHECK(expressionsFor(f, 2) == 0);
  }
  {
    // a plugin that never sends NOTE_END: released notes make room, held ones stay
    Fixture f;
    EventList first(1);
    auto held = noteOn(1, 0, 10, 1);
    first.addEvent(held);
    f.run(&first);
    for (int32 id = 100; id < 1100; ++id)
    {
      EventList in(2);
      for (auto e : {noteOn(id, 0, 60, 1), noteOff(id, 0, 60, 0)}) in.addEvent(e);
      f.run(&in);
    }
    CHECK(expressionsFor(f, 1) == 1);
    CHECK(expressionsFor(f, 1099) == 1);
    CHECK(expressionsFor(f, 100) == 0);
    f.adapter.requestNoteReset();
    CHECK(expressionsFor(f, 1) == 0);
  }
}

void testInputOffsets()
{
  Fixture f;
  EventList in(4);
  for (auto e : {noteOn(1, 0, 60, 1, -5), noteOff(1, 0, 60, 0, blockSize + 100)}) in.addEvent(e);
  auto &r = f.receive(&in);
  CHECK(r.size() == 2);
  if (r.size() != 2) return;
  CHECK(r[0].header.type == CLAP_EVENT_NOTE_ON && r[0].header.time == 0);
  CHECK(r[1].header.type == CLAP_EVENT_NOTE_OFF && r[1].header.time == blockSize - 1);
}

// ---------------------------------------------------------------------------- output

void testOutputOverflow()
{
  Fixture f;
  EventList out(3);
  std::vector<bool> accepted;
  f.send(out,
         [&](const clap_output_events_t *o)
         {
           for (int16_t i = 0; i < 4; ++i)
             accepted.push_back(pushNote(o, CLAP_EVENT_NOTE_ON, i, 0, static_cast<int16_t>(60 + i), 1));
           accepted.push_back(pushMidi(o, 0xB0, 1, 1));
           accepted.push_back(pushSysEx(o, 1, 4));
           // not supported, but not an overflow either
           clap_event_transport_t t{};
           t.header = header<clap_event_transport_t>(CLAP_EVENT_TRANSPORT);
           accepted.push_back(o->try_push(o, &t.header));
         });
  CHECK((accepted == std::vector<bool>{true, true, true, false, false, false, true}));

  // without a list there is nothing that could overflow
  bool result = false;
  onProcess = [&](const clap_process_t *p) { result = pushMidi(p->out_events, 0x90, 60, 100); };
  f.run(nullptr);
  onProcess = nullptr;
  CHECK(result);
}

void testOutputNotes()
{
  Fixture f;
  EventList out(16);
  f.send(out,
         [](const clap_output_events_t *o)
         {
           pushNote(o, CLAP_EVENT_NOTE_ON, 1, 0, 60, 0.0, 3, CLAP_EVENT_IS_LIVE);
           pushNote(o, CLAP_EVENT_NOTE_ON, 2, 0, 64, 0.5, 9999);
           pushNote(o, CLAP_EVENT_NOTE_ON, 3, 1, 67, 1.0);
           pushNote(o, CLAP_EVENT_NOTE_ON, 4, 0, 1, 1.0, 0, 0, 77);  // another event space
           pushNote(o, CLAP_EVENT_NOTE_OFF, -1, 0, -1, 0.0);         // both notes of channel 0
           pushNote(o, CLAP_EVENT_NOTE_CHOKE, 3, -1, -1, 0.0);
           pushNote(o, CLAP_EVENT_NOTE_OFF, -1, -1, -1, 0.0);  // nothing is left
           pushNote(o, CLAP_EVENT_NOTE_OFF, 9, 0, 50, 0.0);    // unknown, but complete
         });
  CHECK(out.getEventCount() == 7);
  if (out.getEventCount() != 7) return;
  auto &a = *out.getEventByIndex(0), &b = *out.getEventByIndex(1);
  CHECK(a.noteOn.velocity > 0.f && a.noteOn.velocity <= 1.f / 127.f);
  CHECK(a.flags == Event::kIsLive && a.sampleOffset == 3);
  CHECK(b.flags == 0 && b.sampleOffset == blockSize - 1);
  const int16 keys[]{60, 64, 67, 50}, channels[]{0, 0, 1, 0};
  const int32 ids[]{1, 2, 3, 9};
  for (int i = 0; i < 4; ++i)
  {
    auto &e = *out.getEventByIndex(3 + i);
    CHECK(e.type == Event::kNoteOffEvent && e.noteOff.pitch == keys[i]);
    CHECK(e.noteOff.channel == channels[i] && e.noteOff.noteId == ids[i]);
  }
}

// notes sent as MIDI and chokes end like any other note, and only what the host got is ended
void testOutputNoteTracking()
{
  Fixture f;
  EventList out(16);
  // without a list the host never sees this note
  onProcess = [](const clap_process_t *p) { pushNote(p->out_events, CLAP_EVENT_NOTE_ON, 1, 0, 40, 1); };
  f.run(nullptr);
  onProcess = nullptr;
  f.send(out,
         [](const clap_output_events_t *o)
         {
           pushMidi(o, 0x90, 60, 100);
           pushMidi(o, 0x91, 61, 100);
           pushMidi(o, 0x92, 62, 100);
           pushMidi(o, 0x82, 62, 0);
           pushNote(o, CLAP_EVENT_NOTE_CHOKE, -1, 0, 60, 0);
           pushNote(o, CLAP_EVENT_NOTE_OFF, -1, -1, -1, 0);  // only key 61 is left
           pushNote(o, CLAP_EVENT_NOTE_CHOKE, 9, 0, 50, 0);  // unknown, but complete
           pushNote(o, CLAP_EVENT_NOTE_CHOKE, 9, 0, -1, 0);  // unknown and incomplete
         });
  CHECK(out.getEventCount() == 7);
  if (out.getEventCount() != 7) return;
  const int16 keys[]{62, 60, 61, 50}, channels[]{2, 0, 1, 0};
  for (int i = 0; i < 4; ++i)
  {
    auto &e = *out.getEventByIndex(3 + i);
    CHECK(e.type == Event::kNoteOffEvent && e.noteOff.pitch == keys[i] &&
          e.noteOff.channel == channels[i]);
  }
}

void testOutputMidi()
{
  Fixture f;
  EventList out(16);
  f.send(out,
         [](const clap_output_events_t *o)
         {
           pushMidi(o, 0xE2, 1, 64);
           pushMidi(o, 0xF1, 0x23, 0);
           pushMidi(o, 0xF8, 0, 0);  // no VST3 equivalent
           clap_event_midi2_t m{};
           m.header = header<clap_event_midi2_t>(CLAP_EVENT_MIDI2, 4);
           m.data[0] = 0x40913C00;  // MIDI 2.0 note on, channel 1, key 60
           m.data[1] = 0xFFFF0000;
           o->try_push(o, &m.header);
           m.data[0] = 0x20B24A05;  // MIDI 1.0 CC 74 = 5, channel 2, in a packet
           m.data[1] = 0;
           o->try_push(o, &m.header);
         });
  CHECK(out.getEventCount() == 4);
  if (out.getEventCount() != 4) return;
  auto &bend = *out.getEventByIndex(0), &mtc = *out.getEventByIndex(1);
  auto &note = *out.getEventByIndex(2), &cc = *out.getEventByIndex(3);
  CHECK(bend.midiCCOut.controlNumber == kPitchBend && bend.midiCCOut.value == 1 &&
        bend.midiCCOut.value2 == 64 && bend.midiCCOut.channel == 2);
  CHECK(mtc.midiCCOut.controlNumber == kCtrlQuarterFrame && mtc.midiCCOut.value == 0x23);
  CHECK(note.type == Event::kNoteOnEvent && note.noteOn.pitch == 60 && note.noteOn.channel == 1 &&
        note.noteOn.velocity == 1.f && note.sampleOffset == 4);
  CHECK(cc.midiCCOut.controlNumber == 74 && cc.midiCCOut.value == 5 && cc.midiCCOut.channel == 2);
}

void testOutputPressure()
{
  Fixture f;
  EventList out(8);
  f.send(out,
         [](const clap_output_events_t *o)
         {
           pushNote(o, CLAP_EVENT_NOTE_ON, 6, 1, 60, 1);
           clap_event_note_expression_t e{};
           e.header = header<clap_event_note_expression_t>(CLAP_EVENT_NOTE_EXPRESSION);
           e.expression_id = CLAP_NOTE_EXPRESSION_PRESSURE;
           e.value = 0.5;
           e.note_id = 6;
           e.port_index = 0;
           e.channel = 1;
           e.key = 60;
           o->try_push(o, &e.header);
           e.channel = e.key = -1;  // by id only
           o->try_push(o, &e.header);
           e.note_id = -1;
           e.channel = 3;  // the whole channel
           o->try_push(o, &e.header);
           e.expression_id = CLAP_NOTE_EXPRESSION_PAN;
           o->try_push(o, &e.header);
         });
  CHECK(out.getEventCount() == 4);
  if (out.getEventCount() != 4) return;
  for (int i : {1, 2})
  {
    auto &e = *out.getEventByIndex(i);
    CHECK(e.type == Event::kPolyPressureEvent && e.polyPressure.pitch == 60);
    CHECK(e.polyPressure.channel == 1 && e.polyPressure.noteId == 6 && e.polyPressure.pressure == 0.5f);
  }
  auto &c = *out.getEventByIndex(3);
  CHECK(c.type == Event::kLegacyMIDICCOutEvent && c.midiCCOut.controlNumber == kAfterTouch);
  CHECK(c.midiCCOut.channel == 3 && c.midiCCOut.value == 64);
}

// a payload stays readable while the following block is processed
void testSysExLifetime()
{
  Fixture f;
  EventList first(4), second(4);
  f.send(first, [](const clap_output_events_t *o) { pushSysEx(o, 0x11, 8); });
  auto &e = *first.getEventByIndex(0);
  const auto *bytes = e.data.bytes;
  f.send(second, [](const clap_output_events_t *o) { pushSysEx(o, 0x22, 5000); });
  CHECK(first.getEventCount() == 1 && second.getEventCount() == 1);
  CHECK(second.getEventByIndex(0)->data.bytes != bytes);
  CHECK(e.data.size == 8 && bytes[0] == 0x11 && bytes[7] == 0x11);
  CHECK(second.getEventByIndex(0)->data.bytes[4999] == 0x22);
}
}  // namespace

int main()
{
  testSteppedValues();
  testMidiParameters();
  testControllerValues();
  testEveryPoint();
  testSameSampleOrder();
  testMidiDialectNotes();
  testPreferredDialect();
  testPolyPressure();
  testExpressions();
  testActiveNotes();
  testInputOffsets();
  testOutputOverflow();
  testOutputNotes();
  testOutputNoteTracking();
  testOutputMidi();
  testOutputPressure();
  testSysExLifetime();
  std::printf("%d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
