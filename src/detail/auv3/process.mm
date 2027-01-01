#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"

#include "process.h"

#include <os/log.h>
#include <algorithm>
#include <cmath>
#include <cassert>

// static os_log_t _procLog() {
//  static os_log_t log = os_log_create("org.clap-wrapper.auv3", "process");
//  return log;
// }
#define PROCLOG(...)  // os_log(_procLog(), __VA_ARGS__)
#define PROCERR(...)  // os_log_error(_procLog(), __VA_ARGS__)

namespace Clap::AUv3
{

inline clap_beattime doubleToBeatTime(double t)
{
  return std::round(t * CLAP_BEATTIME_FACTOR);
}

inline clap_sectime doubleToSecTime(double t)
{
  return std::round(t * CLAP_SECTIME_FACTOR);
}

ProcessAdapter::~ProcessAdapter()
{
  if (_input_ports)
  {
    for (uint32_t i = 0; i < _numInputs; ++i)
    {
      delete[] _input_ports[i].data32;
    }
    delete[] _input_ports;
    _input_ports = nullptr;
  }
  if (_output_ports)
  {
    for (uint32_t i = 0; i < _numOutputs; ++i)
    {
      delete[] _output_ports[i].data32;
    }
    delete[] _output_ports;
    _output_ports = nullptr;
  }
  delete[] _silent_input;
  _silent_input = nullptr;
  delete[] _silent_output;
  _silent_output = nullptr;

  if (_inputBufferList)
  {
    free(_inputBufferList);
    _inputBufferList = nullptr;
  }
}

void ProcessAdapter::setupProcessing(uint32_t numInputBusses, const uint32_t *inputChannelCounts,
                                     uint32_t numOutputBusses, const uint32_t *outputChannelCounts,
                                     const clap_plugin_t *plugin, const clap_plugin_params_t *ext_params,
                                     Clap::IAutomation *automation, uint32_t numMaxSamples,
                                     uint32_t preferredMIDIDialect, uint32_t supportedMIDIDialects,
                                     ClapWrapper::detail::shared::MIDIOutputs *midiOutputs)
{
  _midiOutputs = midiOutputs;
  _plugin = plugin;
  _ext_params = ext_params;
  _automation = automation;
  _preferred_midi_dialect =
      ClapWrapper::detail::shared::chooseInputDialect(preferredMIDIDialect, supportedMIDIDialects);

  // Setup silent buffers
  if (numMaxSamples > 0)
  {
    delete[] _silent_input;
    _silent_input = new float[numMaxSamples];
    memset(_silent_input, 0, numMaxSamples * sizeof(float));

    delete[] _silent_output;
    _silent_output = new float[numMaxSamples];
    memset(_silent_output, 0, numMaxSamples * sizeof(float));
  }

  // Setup input ports
  _numInputs = numInputBusses;
  delete[] _input_ports;
  _input_ports = nullptr;

  if (_numInputs > 0)
  {
    _input_ports = new clap_audio_buffer_t[_numInputs];
    for (uint32_t i = 0; i < _numInputs; ++i)
    {
      auto &bus = _input_ports[i];
      bus.channel_count = inputChannelCounts[i];
      bus.constant_mask = 0;
      bus.latency = 0;
      bus.data64 = nullptr;
      bus.data32 = new float *[bus.channel_count];
      for (uint32_t j = 0; j < bus.channel_count; ++j)
      {
        bus.data32[j] = _silent_input;
      }
    }
  }

  // Setup output ports
  _numOutputs = numOutputBusses;
  delete[] _output_ports;
  _output_ports = nullptr;

  if (_numOutputs > 0)
  {
    _output_ports = new clap_audio_buffer_t[_numOutputs];
    for (uint32_t i = 0; i < _numOutputs; ++i)
    {
      auto &bus = _output_ports[i];
      bus.channel_count = outputChannelCounts[i];
      bus.constant_mask = 0;
      bus.latency = 0;
      bus.data64 = nullptr;
      bus.data32 = new float *[bus.channel_count];
      for (uint32_t j = 0; j < bus.channel_count; ++j)
      {
        bus.data32[j] = _silent_output;
      }
    }
  }

  // Allocate input buffer list for pulling input
  if (_numInputs > 0)
  {
    uint32_t maxCh = 0;
    for (uint32_t i = 0; i < _numInputs; ++i)
    {
      if (inputChannelCounts[i] > maxCh) maxCh = inputChannelCounts[i];
    }
    if (_inputBufferList) free(_inputBufferList);
    size_t ablSize = sizeof(AudioBufferList) + (maxCh > 1 ? (maxCh - 1) * sizeof(AudioBuffer) : 0);
    _inputBufferList = (AudioBufferList *)calloc(1, ablSize);
    _inputBufferListChannels = maxCh;
  }

  // Allocate output storage for multi-bus rendering, sized to the actual
  // channel count of each bus (prefix offsets index into the flat array).
  _numMaxSamples = numMaxSamples;
  _outputStorageOffset.assign(_numOutputs + 1, 0);
  for (uint32_t i = 0; i < _numOutputs; ++i)
  {
    _outputStorageOffset[i + 1] = _outputStorageOffset[i] + outputChannelCounts[i];
  }
  // without outputs: what a host gets that wants the placeholder bus in a buffer of the unit
  constexpr size_t placeholderChannels = 2;
  _outputStorage.resize(_numOutputs > 0 ? _outputStorageOffset[_numOutputs] : placeholderChannels);
  for (auto &buf : _outputStorage) buf.resize(numMaxSamples, 0.0f);
  _lastProcessedSampleTime = std::numeric_limits<double>::quiet_NaN();

  // Wire up CLAP process data
  _processData.audio_inputs = _input_ports;
  _processData.audio_inputs_count = _numInputs;
  _processData.audio_outputs = _output_ports;
  _processData.audio_outputs_count = _numOutputs;

  _processData.in_events = &_in_events;
  _processData.out_events = &_out_events;

  _transport.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  _transport.header.type = CLAP_EVENT_TRANSPORT;
  _transport.header.time = 0;
  _transport.header.size = sizeof(clap_event_transport_t);
  _processData.transport = &_transport;

  _in_events.ctx = this;
  _in_events.size = input_events_size;
  _in_events.get = input_events_get;

  _out_events.ctx = this;
  _out_events.try_push = output_events_try_push;

  _events.clear();
  _events.reserve(kEventCapacity);
  _eventindices.clear();
  _eventindices.reserve(kEventCapacity);
  _translatedindices.reserve(kEventCapacity);

  // Parameter events only. Reserved up front so enqueueOutputEvent normally never
  // allocates on the render thread. Should a plugin ever push more than 8192 of
  // them in one block, we accept the (rare, one-time) growth rather than drop
  // events — the vector never shrinks, so it amortizes to zero.
  _outevents.clear();
  _outevents.reserve(8192);
  _sysexBuffers.prepare(16, kSysExSlotBytes);

  _heldKeys.fill({});
  _nextNoteId = 0;
}

void ProcessAdapter::setTransportStateBlock(AUHostTransportStateBlock __nullable block)
{
  _transportStateBlock = block;
}

void ProcessAdapter::setMusicalContextBlock(AUHostMusicalContextBlock __nullable block)
{
  _musicalContextBlock = block;
}

void ProcessAdapter::sortEventIndices()
{
  std::sort(_eventindices.begin(), _eventindices.end(),
            [&](size_t const &a, size_t const &b)
            {
              auto t1 = _events[a].header.time;
              auto t2 = _events[b].header.time;
              return (t1 == t2) ? (a < b) : (t1 < t2);
            });
}

void ProcessAdapter::resetMIDIInput()
{
  _heldKeys.fill({});
  _channels.resetControllers();
  _sysexReassembler.reset();
  // the next render is a new one, even if the host starts again at the same time
  _lastProcessedSampleTime = std::numeric_limits<double>::quiet_NaN();
}

void ProcessAdapter::resolveNotes(AVAudioFrameCount frameCount)
{
  // Apple's AU scheduler does not guarantee arrival-order delivery for
  // events tagged AUEventSampleTimeImmediate. A very short keyboard tap
  // (press + release inside one MIDI burst) can arrive at the plugin as
  // [NOTE_OFF, NOTE_ON] at the same sample offset even though the hardware
  // sent them in the opposite order. The hosted plugin then sees the
  // NOTE_OFF first, finds no matching playing voice, drops it, then sees
  // the NOTE_ON, starts a voice — and that voice never gets a release.
  // User-visible symptom: stuck notes on fast taps.
  //
  // Fix: walk the already-sorted event list along with the keys that are
  // held. If we see a NOTE_OFF for a key that is NOT held AND the
  // immediately-following event is a same-time NOTE_ON for the same key,
  // swap the two so NOTE_ON precedes NOTE_OFF, and (when frameCount allows)
  // bump the NOTE_OFF to offset+1 so downstream consumers that don't honour
  // stable tiebreak still see the off strictly after the on.
  //
  // A legitimate retrigger [NOTE_OFF, NOTE_ON] for a key that IS held, from
  // this block or an earlier one, is left untouched.
  //
  // The note ids are given out on the same walk, as they follow from the
  // final order.
  for (size_t i = 0; i < _eventindices.size(); ++i)
  {
    auto &e = _events[_eventindices[i]];
    switch (e.header.type)
    {
      case CLAP_EVENT_NOTE_ON:
      {
        auto &key = heldKey(e.note.channel, e.note.key);
        e.note.note_id = synthesizeNoteId();
        // a second note without an off in between: the next off has to end both
        key.noteId = key.held ? -1 : e.note.note_id;
        key.held = true;
        break;
      }

      case CLAP_EVENT_NOTE_OFF:
      {
        auto &key = heldKey(e.note.channel, e.note.key);
        if (key.held)
        {
          e.note.note_id = key.noteId;
          key = {};
          break;
        }

        // Orphan off. Only reorder if the very next event is a same-time
        // NOTE_ON for the same key; that's the reordered press-release
        // pattern. Any other orphan off (spurious off, truly unmatched) is
        // left alone — the plugin will just drop it as before.
        if (i + 1 >= _eventindices.size()) break;
        const auto &next = _events[_eventindices[i + 1]];
        if (next.header.type != CLAP_EVENT_NOTE_ON || next.header.time != e.header.time ||
            next.note.channel != e.note.channel || next.note.key != e.note.key)
          break;

        std::swap(_eventindices[i], _eventindices[i + 1]);
        if (frameCount > 1 && e.header.time + 1 < frameCount)
        {
          e.header.time = e.header.time + 1;
          // The bump happens after sorting, so restore monotonicity: bubble the
          // NOTE_OFF (now at i+1) past any remaining events still at the old
          // time, otherwise the plugin would see an event at t+1 followed by
          // events at t — a violation of CLAP's sorted-input contract.
          for (size_t j = i + 1;
               j + 1 < _eventindices.size() && _events[_eventindices[j + 1]].header.time < e.header.time;
               ++j)
          {
            std::swap(_eventindices[j], _eventindices[j + 1]);
          }
        }
        // Position i is now the NOTE_ON, which has not been looked at yet.
        --i;
        break;
      }

      case CLAP_EVENT_NOTE_EXPRESSION:
        if (e.noteexpression.key >= 0)
        {
          const auto &key = heldKey(e.noteexpression.channel, e.noteexpression.key);
          e.noteexpression.note_id = key.held ? key.noteId : -1;
        }
        break;

      case CLAP_EVENT_MIDI:
        // All sound off, all notes off, and the mode changes that imply it. The notes may still
        // get their offs, which are no orphans then. Such an off ends whatever is left on the key.
        if ((e.midi.data[0] & 0xF0) == 0xB0 &&
            (e.midi.data[1] == 120 || (e.midi.data[1] >= 123 && e.midi.data[1] <= 127)))
        {
          for (int16_t key = 0; key < 128; ++key) heldKey(e.midi.data[0] & 0x0F, key).noteId = -1;
        }
        break;

      default:
        break;
    }
  }
}

void ProcessAdapter::addEvent(const clap_multi_event_t &event)
{
  _eventindices.emplace_back(_events.size());
  _events.emplace_back(event);
}

void ProcessAdapter::translateMidi1Bytes(uint8_t status, uint8_t data1, uint8_t data2,
                                         uint32_t sampleOffset)
{
  // a data byte or SysEx framing is no message, and what the message does not use may be anything
  const uint32_t size = ClapWrapper::detail::shared::midi1MessageSize(status);
  if (size == 0) return;
  data1 = (size > 1) ? (data1 & 0x7F) : 0;
  data2 = (size > 2) ? (data2 & 0x7F) : 0;

  const uint8_t command = status & 0xF0;
  const uint8_t channel = status & 0x0F;

  clap_multi_event_t n;
  memset(&n, 0, sizeof(n));
  n.header.time = sampleOffset;
  n.header.flags = 0;
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;

  if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_CLAP)
  {
    if (command == 0x90 || command == 0x80)
    {
      // MIDI 1.0: a note on with velocity 0 is a note off
      const bool noteOn = (command == 0x90 && data2 > 0);
      n.header.type = noteOn ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF;
      n.header.size = sizeof(clap_event_note_t);
      n.note.port_index = 0;
      n.note.note_id = -1;  // see resolveNotes()
      n.note.key = data1;
      n.note.velocity = data2 / 127.0;
      n.note.channel = channel;
      addEvent(n);
      return;
    }
    if (command == 0xA0)  // Poly Aftertouch → per-note PRESSURE
    {
      n.header.type = CLAP_EVENT_NOTE_EXPRESSION;
      n.header.size = sizeof(clap_event_note_expression_t);
      n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_PRESSURE;
      n.noteexpression.port_index = 0;
      n.noteexpression.channel = channel;
      n.noteexpression.key = data1;
      n.noteexpression.note_id = -1;  // see resolveNotes()
      n.noteexpression.value = data2 / 127.0;
      addEvent(n);
      return;
    }
    // Channel pressure and pitch bend become expressions once the order of the events is known.
    // See ChannelExpressions.
  }
  else if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_MIDI2)
  {
    // type 1 is a system message, type 2 a MIDI 1.0 channel voice message
    const uint32_t type = (command == 0xF0) ? 0x1u : 0x2u;
    const uint32_t word =
        (ClapWrapper::detail::shared::midi1ToUmpWord(status, data1, data2) & 0x0FFFFFFFu) | (type << 28);
    addMIDI2Event(&word, 1, sampleOffset);
    return;
  }

  // Everything CLAP has no typed event for, and every message for a plugin that prefers MIDI
  n.header.type = CLAP_EVENT_MIDI;
  n.header.size = sizeof(clap_event_midi_t);
  n.midi.port_index = 0;
  n.midi.data[0] = status;
  n.midi.data[1] = data1;
  n.midi.data[2] = data2;
  addEvent(n);
}

void ProcessAdapter::addMIDI2Event(const uint32_t *words, uint32_t numWords, uint32_t sampleOffset)
{
  clap_multi_event_t n;
  memset(&n, 0, sizeof(n));
  n.header.time = sampleOffset;
  n.header.type = CLAP_EVENT_MIDI2;
  n.header.size = sizeof(clap_event_midi2_t);
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  n.midi2.port_index = 0;
  for (uint32_t i = 0; i < numWords && i < 4; ++i) n.midi2.data[i] = words[i];
  addEvent(n);
}

void ProcessAdapter::addSysExEvent(const uint8_t *data, uint32_t size, uint32_t sampleOffset)
{
  clap_multi_event_t n;
  memset(&n, 0, sizeof(n));
  n.header.time = sampleOffset;
  n.header.type = CLAP_EVENT_MIDI_SYSEX;
  n.header.size = sizeof(clap_event_midi_sysex_t);
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  n.sysex.port_index = 0;
  n.sysex.buffer = data;
  n.sysex.size = size;
  addEvent(n);
}

void ProcessAdapter::translateEventList(const MIDIEventList &list, uint32_t sampleOffset,
                                        AVAudioFrameCount frameCount)
{
  const bool midi2 = (list.protocol == kMIDIProtocol_2_0);
  const bool wantsUMP = (_preferred_midi_dialect == CLAP_NOTE_DIALECT_MIDI2);

  // The list is scheduled for sampleOffset. Apple does not say what the time stamps inside it
  // count: take them as sample offsets, as on the output side, unless they are too large for that,
  // as host times are. It may hand over the packets one by one, each in a list of its own, so what
  // is past the end of the block goes to its last sample, which keeps them in order.
  constexpr MIDITimeStamp kMaxOffset = 1 << 20;
  uint32_t offset = sampleOffset;
  const MIDIEventPacket *packet = &list.packet[0];
  for (UInt32 p = 0; p < list.numPackets; ++p)
  {
    if (packet->timeStamp < kMaxOffset && frameCount > 0)
    {
      const auto inBlock =
          std::min<uint32_t>(sampleOffset + static_cast<uint32_t>(packet->timeStamp), frameCount - 1);
      offset = std::max(offset, inBlock);
    }

    for (UInt32 i = 0; i < packet->wordCount;)
    {
      const uint32_t *words = &packet->words[i];
      const uint32_t w0 = words[0];
      const uint32_t numWords = ClapWrapper::detail::shared::umpMessageWordCount(w0);
      if (i + numWords > packet->wordCount) break;  // truncated packet
      i += numWords;

      const uint32_t type = w0 >> 28;
      const auto status = static_cast<uint8_t>(w0 >> 16);
      switch (type)
      {
        case 0x4:  // MIDI 2.0 channel voice
          if (midi2 && wantsUMP)
          {
            addMIDI2Event(words, numWords, offset);
          }
          else
          {
            // for a plugin that prefers another dialect: the MIDI 1.0 translation, which is
            // aware of it
            uint8_t bytes[3];
            if (ClapWrapper::detail::shared::midi2ChannelVoiceToMidi1(words, bytes) > 0)
              translateMidi1Bytes(bytes[0], bytes[1], bytes[2], offset);
          }
          break;
        case 0x1:  // system common and realtime
        case 0x2:  // MIDI 1.0 channel voice
          if ((type == 0x1) == (status >= 0xF0))
            translateMidi1Bytes(status, (w0 >> 8) & 0xFF, w0 & 0xFF, offset);
          break;
        case 0x3:  // SysEx7, which may span several packets, lists and blocks
          if (const auto *message = _sysexReassembler.feed(w0, words[1]))
          {
            const auto &owned =
                _sysexBuffers.acquire(message->data(), static_cast<uint32_t>(message->size()));
            addSysExEvent(owned.data(), static_cast<uint32_t>(owned.size()), offset);
          }
          break;
        case 0x5:  // 8 bit data (SysEx8)
          if (wantsUMP) addMIDI2Event(words, numWords, offset);
          break;
        default:  // utility, flex data and stream messages are not translated
          break;
      }
    }
    packet = MIDIEventPacketNext(packet);
  }
}

void ProcessAdapter::translateAUv3Events(const AURenderEvent *head, AUEventSampleTime bufferStartTime,
                                         AVAudioFrameCount frameCount)
{
  for (const AURenderEvent *event = head; event != nullptr; event = event->head.next)
  {
    clap_multi_event_t n;
    memset(&n, 0, sizeof(n));

    // Convert AUv3 absolute sample time to CLAP buffer-relative offset.
    // Events may be scheduled at AUEventSampleTimeImmediate (0xffffffff00000000,
    // "now") PLUS an optional buffer offset in the low 32 bits — the documented
    // AU pattern for intra-buffer immediate scheduling. As int64 that whole
    // encoding range is [-2^32, -1], which COLLIDES with legitimate absolute
    // times of hosts whose render timeline is negative (pre-roll/priming).
    // Disambiguate by preferring the absolute interpretation whenever it
    // lands inside this buffer; only then decode as Immediate+offset.
    auto absTime = event->head.eventSampleTime;
    uint32_t sampleOffset = 0;
    bool resolved = false;
    if (absTime != AUEventSampleTimeImmediate)
    {
      int64_t rel = absTime - bufferStartTime;
      if (rel >= 0 && rel < (int64_t)frameCount)
      {
        sampleOffset = (uint32_t)rel;
        resolved = true;
      }
    }
    if (!resolved && (uint64_t)absTime >= (uint64_t)AUEventSampleTimeImmediate)
    {
      uint64_t off = (uint64_t)absTime - (uint64_t)AUEventSampleTimeImmediate;
      // Out-of-range offsets degrade to plain "now" (0) — a genuine
      // Immediate offset is documented to be within the buffer.
      if (off < frameCount) sampleOffset = (uint32_t)off;
    }

    switch (event->head.eventType)
    {
      case AURenderEventParameter:
      case AURenderEventParameterRamp:
      {
        // AUv3 parameter events translate to CLAP_EVENT_PARAM_VALUE only.
        // CLAP also has CLAP_EVENT_PARAM_MOD (per-event parameter modulation,
        // optionally polyphonic via note_id) — there is no AUv3 equivalent
        // and AU hosts never produce mod-shaped events. Plugins that declare
        // CLAP_PARAM_IS_MODULATABLE will only receive ordinary value events
        // here. This is a documented limitation of the AUv3 host model;
        // there is no smart way to bridge it.
        auto &pe = event->parameter;
        PROCLOG("translateEvent: param addr=%llu value=%.4f absTime=%lld offset=%u",
                (unsigned long long)pe.parameterAddress, (float)pe.value, (long long)pe.eventSampleTime,
                sampleOffset);
        n.header.size = sizeof(clap_event_param_value_t);
        n.header.type = CLAP_EVENT_PARAM_VALUE;
        n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        n.header.time = sampleOffset;
        n.header.flags = 0;

        clap_id pid = (clap_id)pe.parameterAddress;

        // Skip unknown parameter IDs — auval sends bogus IDs to test robustness
        auto cookieIt = _cookieCache.find(pid);
        if (cookieIt == _cookieCache.end()) break;

        n.param.param_id = pid;
        n.param.value = (double)pe.value;
        n.param.port_index = -1;
        n.param.key = -1;
        n.param.channel = -1;
        n.param.note_id = -1;
        n.param.cookie = cookieIt->second;

        addEvent(n);
        break;
      }

      case AURenderEventMIDI:
      {
        auto &me = event->MIDI;
        PROCLOG("translateEvent: %02x %02x %02x", (int)me.data[0], (int)me.data[1], (int)me.data[2]);
        // the bytes past its length are not part of the event
        if (me.length > 0 && me.length >= ClapWrapper::detail::shared::midi1MessageSize(me.data[0]))
          translateMidi1Bytes(me.data[0], me.data[1], me.data[2], sampleOffset);
        break;
      }

      case AURenderEventMIDISysEx:
      {
        // SysEx uses the same AUMIDIEvent struct with extended data
        auto &se = event->MIDI;
        if (se.length > 0) addSysExEvent(se.data, se.length, sampleOffset);
        break;
      }

      case AURenderEventMIDIEventList:
      {
        if (__builtin_available(macOS 12.0, iOS 15.0, *))
          translateEventList(event->MIDIEventsList.eventList, sampleOffset, frameCount);
        break;
      }

      default:
        break;
    }
  }
}

AUAudioUnitStatus ProcessAdapter::process(AudioUnitRenderActionFlags *actionFlags,
                                          const AudioTimeStamp *timestamp, AVAudioFrameCount frameCount,
                                          NSInteger outputBusNumber, AudioBufferList *outputData,
                                          const AURenderEvent *realtimeEventListHead,
                                          AURenderPullInputBlock __unsafe_unretained pullInputBlock)
{
  // Never let the plugin write past the storage sized at allocate time —
  // hosts (and auval) probing beyond maximumFramesToRender must get the
  // documented error, not a heap overrun.
  if (frameCount > _numMaxSamples)
  {
    return kAudioUnitErr_TooManyFramesToProcess;
  }

  // AUv3 calls the render block once per output bus. CLAP processes all buses
  // in a single process() call. All pulls of one render cycle share the same
  // timestamp, so we run the full CLAP process on the first bus pulled in a
  // cycle (whichever it is), storing all output. The other buses of the same
  // cycle just copy from storage.
  if (timestamp->mSampleTime == _lastProcessedSampleTime &&
      timestamp->mHostTime == _lastProcessedHostTime)
  {
    goto copyOutput;
  }
  _lastProcessedSampleTime = timestamp->mSampleTime;
  _lastProcessedHostTime = timestamp->mHostTime;

  // Clear events from previous cycle
  _events.clear();
  _eventindices.clear();
  _sysexBuffers.reset();

  // Deliver host parameter changes queued via queueParameterChange()
  // (AUParameter.setValue while rendering) at the top of this cycle.
  {
    QueuedParamChange qpc;
    while (_hostParamChanges.pop(qpc))
    {
      _hostParamChangesCount.fetch_sub(1);
      addParameterEvent(qpc.id, qpc.value, 0);
    }
  }

#if 1
  // Translate AUv3 events to CLAP events
  if (realtimeEventListHead)
  {
    AUEventSampleTime bufferStart = (AUEventSampleTime)timestamp->mSampleTime;
    translateAUv3Events(realtimeEventListHead, bufferStart, frameCount);
    PROCLOG("process: translated %zu events", _events.size());
  }
#endif
  // Sort events by timestamp (stable in arrival order for same-time ties).
  sortEventIndices();

  if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_CLAP)
  {
    resolveNotes(frameCount);
    _channels.translate(_events, _eventindices, _translatedindices);
  }

  _processData.frames_count = frameCount;

  // Setup transport
  _transport.flags = 0;
  _transport.song_pos_beats = 0;
  _transport.song_pos_seconds = 0;
  _transport.tempo = 120;
  _transport.tempo_inc = 0;
  _transport.loop_start_beats = 0;
  _transport.loop_end_beats = 0;
  _transport.loop_start_seconds = 0;
  _transport.loop_end_seconds = 0;
  _transport.bar_start = 0;
  _transport.bar_number = 0;
  _transport.tsig_num = 4;
  _transport.tsig_denom = 4;
  _processData.steady_time = (int64_t)timestamp->mSampleTime;

  if (_transportStateBlock)
  {
    AUHostTransportStateFlags transportFlags = 0;
    double currentSamplePosition = 0;
    double cycleStartBeatPosition = 0;
    double cycleEndBeatPosition = 0;

    if (_transportStateBlock(&transportFlags, &currentSamplePosition, &cycleStartBeatPosition,
                             &cycleEndBeatPosition))
    {
      if (transportFlags & AUHostTransportStateMoving) _transport.flags |= CLAP_TRANSPORT_IS_PLAYING;
      if (transportFlags & AUHostTransportStateRecording)
        _transport.flags |= CLAP_TRANSPORT_IS_RECORDING;
      if (transportFlags & AUHostTransportStateCycling)
      {
        _transport.flags |= CLAP_TRANSPORT_IS_LOOP_ACTIVE;
        _transport.loop_start_beats = doubleToBeatTime(cycleStartBeatPosition);
        _transport.loop_end_beats = doubleToBeatTime(cycleEndBeatPosition);
      }
    }
  }

  if (_musicalContextBlock)
  {
    double tempo = 0;
    double tsigNum = 0;
    NSInteger tsigDenom = 0;
    double beatPos = 0;
    NSInteger sampleOffsetToNextBeat = 0;
    double downbeatPos = 0;

    if (_musicalContextBlock(&tempo, &tsigNum, &tsigDenom, &beatPos, &sampleOffsetToNextBeat,
                             &downbeatPos))
    {
      if (tempo > 0)
      {
        _transport.tempo = tempo;
        _transport.flags |= CLAP_TRANSPORT_HAS_TEMPO;
      }
      _transport.song_pos_beats = doubleToBeatTime(beatPos);
      _transport.flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE;

      if (tsigDenom > 0)
      {
        _transport.tsig_num = (uint16_t)tsigNum;
        _transport.tsig_denom = (uint16_t)tsigDenom;
        _transport.flags |= CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
      }

      _transport.bar_start = doubleToBeatTime(downbeatPos);

      // Derive seconds position from beat position and tempo
      if (tempo > 0)
      {
        double seconds = beatPos * 60.0 / tempo;
        _transport.song_pos_seconds = doubleToSecTime(seconds);
        _transport.flags |= CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
      }
    }
  }

  // Pull input audio
  PROCLOG("process: pulling input (_numInputs=%u, pullInputBlock=%{public}s)", _numInputs,
          pullInputBlock ? "yes" : "nil");
  if (_numInputs > 0 && pullInputBlock)
  {
    for (uint32_t bus = 0; bus < _numInputs; ++bus)
    {
      uint32_t numCh = _input_ports[bus].channel_count;

      // Setup the input buffer list for this bus
      _inputBufferList->mNumberBuffers = numCh;
      for (uint32_t ch = 0; ch < numCh; ++ch)
      {
        _inputBufferList->mBuffers[ch].mNumberChannels = 1;
        _inputBufferList->mBuffers[ch].mDataByteSize = frameCount * sizeof(float);
        _inputBufferList->mBuffers[ch].mData = nullptr;  // let the host provide the buffer
      }

      AudioUnitRenderActionFlags pullFlags = 0;
      PROCLOG("process: pulling bus %u (%u ch)", bus, numCh);
      AUAudioUnitStatus status =
          pullInputBlock(&pullFlags, timestamp, frameCount, bus, _inputBufferList);
      PROCLOG("process: pull bus %u status=%d", bus, (int)status);
      if (status == noErr)
      {
        for (uint32_t ch = 0; ch < numCh && ch < _inputBufferList->mNumberBuffers; ++ch)
        {
          _input_ports[bus].data32[ch] = (float *)_inputBufferList->mBuffers[ch].mData;
        }
      }
      else
      {
        // Fill with silence on pull failure
        for (uint32_t ch = 0; ch < numCh; ++ch)
        {
          _input_ports[bus].data32[ch] = _silent_input;
        }
      }
    }
  }

  // Point all output ports to our internal storage so CLAP writes there
  for (uint32_t bus = 0; bus < _numOutputs; ++bus)
  {
    uint32_t numCh = _output_ports[bus].channel_count;
    for (uint32_t ch = 0; ch < numCh; ++ch)
    {
      _output_ports[bus].data32[ch] = _outputStorage[_outputStorageOffset[bus] + ch].data();
    }
  }

  // Process once for all buses. MIDI the plugin pushes is translated as it comes, and sent to
  // the host at the end or when a list is full.
  _midiOutputs->beginRender(*timestamp, frameCount);
  _plugin->process(_plugin, &_processData);
  _midiOutputs->endRender();

  sendParameterOutput();

copyOutput:
  // Hand the stored output to the host for this bus. A null mData is the
  // host asking the AU to provide its own buffer (auval exercises this) —
  // point it at our storage instead of skipping the channel.
  if (outputData && outputBusNumber >= 0 && outputBusNumber < (NSInteger)_numOutputs)
  {
    uint32_t outBus = (uint32_t)outputBusNumber;
    uint32_t numCh = std::min((uint32_t)outputData->mNumberBuffers, _output_ports[outBus].channel_count);
    for (uint32_t ch = 0; ch < numCh; ++ch)
    {
      auto &storage = _outputStorage[_outputStorageOffset[outBus] + ch];
      if (outputData->mBuffers[ch].mData == nullptr)
      {
        outputData->mBuffers[ch].mData = storage.data();
      }
      else
      {
        memcpy(outputData->mBuffers[ch].mData, storage.data(), frameCount * sizeof(float));
      }
      outputData->mBuffers[ch].mDataByteSize = frameCount * sizeof(float);
    }
  }
  else if (outputData && _numOutputs == 0)
  {
    for (uint32_t ch = 0; ch < outputData->mNumberBuffers; ++ch)
    {
      auto &buffer = outputData->mBuffers[ch];
      if (!buffer.mData && ch < _outputStorage.size()) buffer.mData = _outputStorage[ch].data();
      buffer.mDataByteSize = frameCount * sizeof(float);
      if (buffer.mData) memset(buffer.mData, 0, buffer.mDataByteSize);
    }
    if (actionFlags) *actionFlags |= kAudioUnitRenderAction_OutputIsSilence;
  }

  return noErr;
}

void ProcessAdapter::queueParameterChange(clap_id paramId, double value)
{
  // fixedqueue wraps silently — a wrapped ring reads back as EMPTY,
  // discarding everything. Producers are serialized, so the count check
  // is race-free against other producers; dropping the newest change on a
  // >4095-entry burst between two render cycles is the lesser evil (the
  // wrapper's value cache already holds the latest value).
  if (_hostParamChangesCount.load() >= kHostParamQueueSize - 1) return;
  _hostParamChanges.push({paramId, value});
  _hostParamChangesCount.fetch_add(1);
}

uint32_t ProcessAdapter::dropQueuedParameterChanges()
{
  uint32_t dropped = 0;
  QueuedParamChange qpc;
  while (_hostParamChanges.pop(qpc))
  {
    _hostParamChangesCount.fetch_sub(1);
    ++dropped;
  }
  return dropped;
}

// See the declaration. This is the same top-of-cycle drain process() does, minus
// the audio: a host that has allocated render resources but paused the render
// (Audio Hijack with the block switched off, REAPER with the track idle) still
// owes the plugin its parameter changes and still owes the host the plugin's,
// and CLAP allows both only inside process() or flush().
void ProcessAdapter::flush()
{
  if (!_ext_params) return;

  // Whatever the last render cycle left in the input list was delivered by
  // that cycle; only the parked host changes are pending.
  _events.clear();
  _eventindices.clear();
  {
    QueuedParamChange qpc;
    while (_hostParamChanges.pop(qpc))
    {
      _hostParamChangesCount.fetch_sub(1);
      addParameterEvent(qpc.id, qpc.value, 0);
    }
  }
  sortEventIndices();

  _ext_params->flush(_plugin, &_in_events, &_out_events);

  // MIDI and note output the plugin pushed here has no render to ride on — the
  // AU MIDI output blocks may only be called from inside the render — so
  // MIDIOutputs keeps it for the next one, if that comes soon.
  sendParameterOutput();

  _events.clear();
  _eventindices.clear();
}

void ProcessAdapter::addParameterEvent(clap_id paramId, double value, uint32_t sampleOffset)
{
  clap_multi_event_t n;
  memset(&n, 0, sizeof(n));
  n.header.size = sizeof(clap_event_param_value_t);
  n.header.type = CLAP_EVENT_PARAM_VALUE;
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  n.header.time = sampleOffset;
  n.header.flags = 0;

  n.param.value = value;
  n.param.param_id = paramId;
  n.param.cookie = nullptr;
  {
    auto it = _cookieCache.find(paramId);
    if (it != _cookieCache.end()) n.param.cookie = it->second;
  }
  n.param.port_index = -1;
  n.param.key = -1;
  n.param.channel = -1;
  n.param.note_id = -1;

  _eventindices.emplace_back(_events.size());
  _events.emplace_back(n);
}

// --- CLAP event callbacks ---

uint32_t ProcessAdapter::input_events_size(const struct clap_input_events *list)
{
  auto self = static_cast<ProcessAdapter *>(list->ctx);
  return (uint32_t)self->_events.size();
}

const clap_event_header_t *ProcessAdapter::input_events_get(const struct clap_input_events *list,
                                                            uint32_t index)
{
  auto self = static_cast<ProcessAdapter *>(list->ctx);
  if (index < self->_events.size())
  {
    auto realindex = self->_eventindices[index];
    return &(self->_events[realindex].header);
  }
  return nullptr;
}

bool ProcessAdapter::output_events_try_push(const struct clap_output_events *list,
                                            const clap_event_header_t *event)
{
  auto self = static_cast<ProcessAdapter *>(list->ctx);
  return self->enqueueOutputEvent(event);
}

// False means the event was lost for lack of room. One the wrapper has no use for is accepted.
bool ProcessAdapter::enqueueOutputEvent(const clap_event_header_t *event)
{
  // the type numbers below are those of the core event space only
  if (event->space_id != CLAP_CORE_EVENT_SPACE_ID) return true;

  switch (event->type)
  {
    case CLAP_EVENT_NOTE_ON:
    case CLAP_EVENT_NOTE_OFF:
    case CLAP_EVENT_NOTE_CHOKE:
    case CLAP_EVENT_NOTE_EXPRESSION:
    case CLAP_EVENT_MIDI:
    case CLAP_EVENT_MIDI_SYSEX:
    case CLAP_EVENT_MIDI2:
      return _midiOutputs->send(*reinterpret_cast<const clap_multi_event_t *>(event));

    case CLAP_EVENT_PARAM_VALUE:
    case CLAP_EVENT_PARAM_GESTURE_BEGIN:
    case CLAP_EVENT_PARAM_GESTURE_END:
    {
      clap_multi_event_t e;
      memset(&e, 0, sizeof(e));
      memcpy(&e, event, std::min<size_t>(event->size, sizeof(e)));
      _outevents.emplace_back(e);
      return true;
    }

    default:
      return true;
  }
}

void ProcessAdapter::sendParameterOutput()
{
  for (auto &evt : _outevents)
  {
    if (!_automation) break;
    switch (evt.header.type)
    {
      case CLAP_EVENT_PARAM_VALUE:
        _automation->onPerformEdit(&evt.param);
        break;
      case CLAP_EVENT_PARAM_GESTURE_BEGIN:
        _automation->onBeginEdit(reinterpret_cast<const clap_event_param_gesture *>(&evt)->param_id);
        break;
      case CLAP_EVENT_PARAM_GESTURE_END:
        _automation->onEndEdit(reinterpret_cast<const clap_event_param_gesture *>(&evt)->param_id);
        break;
      default:
        break;
    }
  }
  _outevents.clear();
}

int32_t ProcessAdapter::synthesizeNoteId()
{
  // Monotonic counter. clap_event_note_t::note_id is int32_t and -1 means
  // wildcard; keep the synthesized value non-negative. Wrap-around at
  // INT32_MAX is implausible (~2 billion notes per activation cycle), but
  // we reset to 0 on overflow rather than emit a negative ID.
  if (_nextNoteId < 0) _nextNoteId = 0;
  return _nextNoteId++;
}

}  // namespace Clap::AUv3

#pragma clang diagnostic pop
