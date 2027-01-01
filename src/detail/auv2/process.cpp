#include "process.h"
#include "detail/shared/midi_translation.h"

#include <algorithm>
#include <cmath>
#include <cassert>
#include <cstring>

namespace Clap::AUv2
{

inline clap_beattime doubleToBeatTime(double t)
{
  return std::round(t * CLAP_BEATTIME_FACTOR);
}

inline clap_sectime doubleToSecTime(double t)
{
  return round(t * CLAP_SECTIME_FACTOR);
}

// the only event types a parameter flush may carry, per clap/ext/params.h
inline bool isParameterEvent(uint16_t type)
{
  return type == CLAP_EVENT_PARAM_VALUE || type == CLAP_EVENT_PARAM_MOD;
}

inline bool isMIDIEvent(uint16_t type)
{
  return !isParameterEvent(type) && type != CLAP_EVENT_PARAM_GESTURE_BEGIN &&
         type != CLAP_EVENT_PARAM_GESTURE_END;
}

// MusicDevice velocities are 0..127 and may be fractional. Whole numbers get the value the
// MIDI 2.0 translation rules give them (64 is the center, 127 the maximum).
inline uint16_t velocityToMIDI2(float velocity)
{
  const double v = std::clamp(static_cast<double>(velocity), 0.0, 127.0);
  return static_cast<uint16_t>(
      std::lround(v <= 64.0 ? v * 512.0 : 32768.0 + (v - 64.0) * 32767.0 / 63.0));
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
}

void ProcessAdapter::setupProcessing(ausdk::AUScope &audioInputs, ausdk::AUScope &audioOutputs,
                                     const clap_plugin_t *plugin, const clap_plugin_params_t *ext_params,
                                     Clap::IAutomation *automationInterface, ParameterTree *parameters,
                                     IMIDIOutputs *midiouts, uint32_t numMaxSamples,
                                     uint32_t preferredMIDIDialect, uint32_t supportedMIDIDialects,
                                     uint32_t clapAudioInputs, uint32_t clapAudioOutputs)
{
  _plugin = plugin;
  _ext_params = ext_params;
  _automation = automationInterface;
  _parameters = parameters;

  _supported_midi_dialects = supportedMIDIDialects;
  _preferred_midi_dialect =
      ClapWrapper::detail::shared::chooseInputDialect(preferredMIDIDialect, supportedMIDIDialects);

  _midiouts = midiouts;

  // rewrite the buffer structures
  _audioInputScope = &audioInputs;
  _audioOutputScope = &audioOutputs;

  // setup silent streaming
  if (numMaxSamples > 0)
  {
    delete[] _silent_input;
    _silent_input = new float[numMaxSamples]{};

    delete[] _silent_output;
    _silent_output = new float[numMaxSamples]{};
  }

  _numInputs = _audioInputScope->GetNumberOfElements();
  _numOutputs = _audioOutputScope->GetNumberOfElements();

  // Never hand the plugin more ports than _input_ports/_output_ports have
  // elements: the AU element counts were fixed at PostConstructor, while the
  // CLAP counts are re-queried on every (re)activation — a plugin that rescans
  // its audio ports while deactivated could otherwise make process() index past
  // the allocation, or receive a null pointer with a non-zero count.
  _clapNumInputs = std::min(clapAudioInputs, _numInputs);
  _clapNumOutputs = std::min(clapAudioOutputs, _numOutputs);

  // The plugin is handed its own declared port counts, which may be fewer than
  // the AU-scope element counts (a note-only plugin gets a placeholder silent AU
  // output bus but zero CLAP audio ports).
  _processData.audio_inputs_count = _clapNumInputs;
  delete[] _input_ports;
  _input_ports = nullptr;

  if (_numInputs > 0)
  {
    _input_ports = new clap_audio_buffer_t[_numInputs];
    for (auto i = 0U; i < _numInputs; ++i)
    {
      clap_audio_buffer_t &bus = _input_ports[i];
      auto &info = static_cast<ausdk::AUInputElement &>(*_audioInputScope->SafeGetElement(i));
      {
        bus.channel_count = info.NumberChannels();
        bus.constant_mask = 0;
        bus.latency = 0;
        bus.data64 = nullptr;
        bus.data32 = new float *[info.NumberChannels()];
      }
    }
    _processData.audio_inputs = _input_ports;
  }
  else
  {
    _processData.audio_inputs = nullptr;
  }

  _processData.audio_outputs_count = _clapNumOutputs;
  delete[] _output_ports;
  _output_ports = nullptr;

  if (_numOutputs > 0)
  {
    _output_ports = new clap_audio_buffer_t[_numOutputs];
    for (auto i = 0U; i < _numOutputs; ++i)
    {
      clap_audio_buffer_t &bus = _output_ports[i];

      auto &info = static_cast<ausdk::AUOutputElement &>(*_audioOutputScope->SafeGetElement(i));
      {
        bus.channel_count = info.NumberChannels();
        bus.constant_mask = 0;
        bus.latency = 0;
        bus.data64 = nullptr;
        bus.data32 = new float *[info.NumberChannels()];
      }
    }
    _processData.audio_outputs = _output_ports;
  }
  else
  {
    _processData.audio_outputs = nullptr;
  }

  // wire up internal structures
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
  _events.reserve(kQueueCapacity);
  _eventindices.clear();
  _eventindices.reserve(_events.capacity());
  _translatedindices.reserve(_events.capacity());
  _deferredEvents.clear();
  _deferredEvents.reserve(kQueueCapacity);
  _limit = {};
  _deferredLimit = {};
  _sysexBuffers.prepare(16, kSysExSlotBytes);

  _out_events.ctx = this;

  _gesturedParameters.reserve(8192);
}

// Which release an event is, as channel * 256 + (key or 128 + controller), or -1. These are
// the events that end something sounding, so losing one would leave a note hanging.
int ProcessAdapter::releaseSlot(const clap_multi_event_t &event)
{
  const auto controllerSlot = [](int channel, int controller, bool isUp)
  {
    const bool pedalUp = (controller == 64 || controller == 66) && isUp;
    const bool channelMode = controller >= 120 && controller != 122;
    return (pedalUp || channelMode) ? channel * 256 + 128 + controller : -1;
  };

  switch (event.header.type)
  {
    case CLAP_EVENT_NOTE_OFF:
      return (event.note.channel & 0x0F) * 256 + (event.note.key & 0x7F);
    case CLAP_EVENT_MIDI:
    {
      const int status = event.midi.data[0] & 0xF0;
      const int channel = event.midi.data[0] & 0x0F;
      const int data1 = event.midi.data[1] & 0x7F;
      const int data2 = event.midi.data[2] & 0x7F;
      if (status == 0x80 || (status == 0x90 && data2 == 0)) return channel * 256 + data1;
      if (status == 0xB0) return controllerSlot(channel, data1, data2 < 64);
      return -1;
    }
    case CLAP_EVENT_MIDI2:
    {
      const uint32_t word = event.midi2.data[0];
      if ((word >> 28) != 0x4u) return -1;
      const int channel = (word >> 16) & 0x0F;
      const int index = (word >> 8) & 0x7F;
      if (((word >> 20) & 0x0Fu) == 0x8u) return channel * 256 + index;
      if (((word >> 20) & 0x0Fu) == 0xBu)
        return controllerSlot(channel, index, event.midi2.data[1] < 0x80000000u);
      return -1;
    }
    default:
      return -1;
  }
}

// Keeps the queue bounded while the host sends MIDI but does not render. The offsets of a
// queue that long are from many blocks and say nothing about the order any more, so they are
// dropped and the events stay in the order they arrived. From then on only releases get in,
// one per key and pedal: no note is started any more, so the first one ends them all.
bool ProcessAdapter::admit(std::vector<clap_multi_event_t> &events, QueueLimit &limit,
                           clap_multi_event_t &event)
{
  if (isMIDIEvent(event.header.type))
  {
    if (!limit.full && limit.numMIDI >= kMaxQueuedMIDI)
    {
      limit.full = true;
      for (auto &e : events) e.header.time = 0;
    }
    if (limit.full)
    {
      const int slot = releaseSlot(event);
      if (slot < 0) return false;
      if (limit.released[static_cast<size_t>(slot)])
      {
        // a second note of its own id on this key: let the release that is queued end both
        if (event.header.type == CLAP_EVENT_NOTE_OFF)
        {
          const auto queued = std::find_if(events.rbegin(), events.rend(),
                                           [&event](const auto &e)
                                           {
                                             return e.header.type == CLAP_EVENT_NOTE_OFF &&
                                                    e.note.channel == event.note.channel &&
                                                    e.note.key == event.note.key;
                                           });
          if (queued != events.rend() && queued->note.note_id != event.note.note_id)
            queued->note.note_id = -1;
        }
        return false;
      }
      limit.released.set(static_cast<size_t>(slot));
    }
    ++limit.numMIDI;
  }
  if (limit.full) event.header.time = 0;
  return true;
}

void ProcessAdapter::enqueue(clap_multi_event_t event)
{
  if (_delivering)
  {
    if (admit(_deferredEvents, _deferredLimit, event)) _deferredEvents.emplace_back(event);
    return;
  }
  if (!admit(_events, _limit, event)) return;
  _eventindices.emplace_back(_events.size());
  _events.emplace_back(event);
}

void ProcessAdapter::beginDelivery()
{
  _delivering = true;
  _sysexInDelivery = _sysexBuffers.used();
}

void ProcessAdapter::endDelivery()
{
  _delivering = false;
  for (const auto &event : _deferredEvents) enqueue(event);
  _deferredEvents.clear();
  _deferredLimit = {};
}

void ProcessAdapter::settlePendingEvents()
{
  sortEventIndices();

  // bring _events itself into that order, in place: ties are resolved by position
  for (size_t i = 0; i < _events.size(); ++i)
  {
    if (_eventindices[i] == i) continue;
    const auto first = _events[i];
    size_t to = i;
    for (size_t from = _eventindices[to]; from != i; from = _eventindices[to])
    {
      _events[to] = _events[from];
      _eventindices[to] = to;
      to = from;
    }
    _events[to] = first;
    _eventindices[to] = to;
  }
  for (auto &e : _events) e.header.time = 0;
}

void ProcessAdapter::sortEventIndices()
{
  // just sorting the index
  // an item must be sorted to front of
  // if the timestamp if event[a] is earlier than
  // the timestamp of event[b].
  // if they have the same timestamp, the index must be preserved

  std::sort(_eventindices.begin(), _eventindices.end(),
            [&](size_t const &a, size_t const &b)
            {
              auto t1 = _events[a].header.time;
              auto t2 = _events[b].header.time;
              return (t1 == t2) ? (a < b) : (t1 < t2);
            });
}

// Parameter-only round trip, for when no render is running to carry the events.
// Two things are due when process() is not coming: the parameter events queued
// since the last cycle -- host automation, arriving through SetParameter -- have
// to reach the plugin, and the plugin has to be given somewhere to push its own
// output events, which in CLAP it can only do from inside process() or flush().
//
// clap_plugin_params.flush() is [main-thread] while the plugin is deactivated and
// [audio-thread] while it is active; the caller decides which of the two it is
// and serializes this against Render() accordingly.
//
// Only parameter events are legal in a flush, so the index list is narrowed to
// those. Anything else queued -- MIDI the host handed us outside a render --
// keeps its place in _events and waits for the next process() cycle.
void ProcessAdapter::flush()
{
  if (!_ext_params) return;

  _eventindices.clear();
  for (size_t i = 0; i < _events.size(); ++i)
  {
    if (isParameterEvent(_events[i].header.type)) _eventindices.emplace_back(i);
  }
  sortEventIndices();

  _ext_params->flush(_plugin, _processData.in_events, _processData.out_events);

  // What was just delivered is gone; whatever is left keeps waiting, so both the
  // queue and the index list are rebuilt over the events that remain.
  size_t kept = 0;
  for (size_t i = 0; i < _events.size(); ++i)
  {
    if (!isParameterEvent(_events[i].header.type)) _events[kept++] = _events[i];
  }
  _events.resize(kept);

  _eventindices.clear();
  for (size_t i = 0; i < kept; ++i) _eventindices.emplace_back(i);
}

void ProcessAdapter::reset()
{
  // Keep gesture boundaries so a reset cannot leave an earlier gesture open.
  _events.erase(std::remove_if(_events.begin(), _events.end(),
                               [](const auto &event)
                               {
                                 const auto type = event.header.type;
                                 return !isParameterEvent(type) &&
                                        type != CLAP_EVENT_PARAM_GESTURE_BEGIN &&
                                        type != CLAP_EVENT_PARAM_GESTURE_END;
                               }),
                _events.end());
  _eventindices.clear();
  for (size_t i = 0; i < _events.size(); ++i) _eventindices.emplace_back(i);
  _limit = {};
  _sysexBuffers.reset();
  for (auto &channel : _channels) channel.resetControllers();
}

void ProcessAdapter::addExpressionInOrder(const clap_event_header_t &at, clap_note_expression expression,
                                          int32_t note_id, int16_t channel, int16_t key, double value)
{
  // never reallocate here; only a queue that ran full can get this far
  if (_events.size() == _events.capacity()) return;

  clap_multi_event n;
  n.header.size = sizeof(clap_event_note_expression_t);
  n.header.time = at.time;
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  n.header.type = CLAP_EVENT_NOTE_EXPRESSION;
  n.header.flags = at.flags;
  n.noteexpression.expression_id = expression;
  n.noteexpression.note_id = note_id;
  n.noteexpression.port_index = 0;
  n.noteexpression.channel = channel;
  n.noteexpression.key = key;
  n.noteexpression.value = value;
  _translatedindices.emplace_back(_events.size());
  _events.emplace_back(n);
}

// Runs over the sorted events of the block, because the order in which the host queued them
// need not be the order in which they apply. Pitch bend and channel pressure are still raw
// MIDI here and are replaced by their expression; other controllers stay as they are.
void ProcessAdapter::translateControllers()
{
  _translatedindices.clear();
  for (size_t i = 0; i < _eventindices.size(); ++i)
  {
    const auto index = _eventindices[i];
    _translatedindices.emplace_back(index);

    const auto event = _events[index];
    if (event.header.type == CLAP_EVENT_NOTE_ON)
    {
      const auto &note = event.note;
      const auto &state = _channels[note.channel & 0x0F];
      if (const double tuning = state.tuning(); tuning != 0.0)
      {
        // StartNote() queues the fraction of its pitch right behind the note: one value for both
        auto *next = (i + 1 < _eventindices.size()) ? &_events[_eventindices[i + 1]] : nullptr;
        if (note.note_id >= 0 && next && next->header.type == CLAP_EVENT_NOTE_EXPRESSION &&
            next->noteexpression.expression_id == CLAP_NOTE_EXPRESSION_TUNING &&
            next->noteexpression.note_id == note.note_id)
          next->noteexpression.value += tuning;
        else
          addExpressionInOrder(event.header, CLAP_NOTE_EXPRESSION_TUNING, note.note_id, note.channel,
                               note.key, tuning);
      }
      if (state.pressure != 0)
      {
        addExpressionInOrder(event.header, CLAP_NOTE_EXPRESSION_PRESSURE, note.note_id, note.channel,
                             note.key, state.pressure / 127.0);
      }
      continue;
    }
    if (event.header.type != CLAP_EVENT_MIDI) continue;

    const int16_t channel = event.midi.data[0] & 0x0F;
    const uint8_t data1 = event.midi.data[1] & 0x7F;
    const uint8_t data2 = event.midi.data[2] & 0x7F;
    auto &state = _channels[channel];
    const auto replaceByExpression = [&](clap_note_expression expression, double value)
    {
      auto &n = _events[index];
      n.header.type = CLAP_EVENT_NOTE_EXPRESSION;
      n.header.size = sizeof(clap_event_note_expression_t);
      n.noteexpression.expression_id = expression;
      n.noteexpression.note_id = -1;
      n.noteexpression.port_index = 0;
      n.noteexpression.channel = channel;
      n.noteexpression.key = -1;  // channel-wide (wildcard key)
      n.noteexpression.value = value;
    };

    switch (event.midi.data[0] & 0xF0)
    {
      case 0xD0:
        state.pressure = data1;
        replaceByExpression(CLAP_NOTE_EXPRESSION_PRESSURE, data1 / 127.0);  // range 0..1
        break;
      case 0xE0:
        state.bend = static_cast<uint16_t>((data2 << 7) | data1);
        replaceByExpression(CLAP_NOTE_EXPRESSION_TUNING, state.tuning());  // semitones
        break;
      case 0xB0:
        switch (data1)
        {
          case 101:
            state.rpnMSB = data2;
            break;
          case 100:
            state.rpnLSB = data2;
            break;
          case 99:  // an NRPN is selected instead
          case 98:
            state.rpnMSB = state.rpnLSB = 127;
            break;
          case 6:
            if (state.rpnMSB != 0) break;
            if (state.rpnLSB == 0)
            {
              state.bendRange = data2;
            }
            else if (state.rpnLSB == 6 && (channel == 0 || channel == 15))
            {
              // MPE configuration: the zone's member channels start at +/- 48 semitones, and
              // those that are no longer in it go back to the default
              const int step = (channel == 0) ? 1 : -1;
              const int members = std::min<int>(data2, 15);
              const int changed = std::max<int>(members, state.zoneMembers);
              state.bendRange = 2.0;
              for (int m = 1; m <= changed; ++m)
                _channels[channel + m * step].bendRange = (m <= members) ? 48.0 : 2.0;
              state.zoneMembers = static_cast<uint8_t>(members);
              if (members > 0)
              {
                // the other zone keeps what this one and the two manager channels leave
                auto &other = _channels[15 - channel].zoneMembers;
                other = static_cast<uint8_t>(std::min<int>(other, std::max(0, 14 - members)));
              }
            }
            break;
          case 38:  // cents
            if (state.rpnMSB == 0 && state.rpnLSB == 0)
              state.bendRange = std::floor(state.bendRange) + data2 / 100.0;
            break;
          case 121:
            // The plugin gets the controller too, but need not know that it concerns the
            // expressions it was sent instead of pitch bend and pressure.
            if (state.tuning() != 0.0)
              addExpressionInOrder(event.header, CLAP_NOTE_EXPRESSION_TUNING, -1, channel, -1, 0.0);
            if (state.pressure != 0)
              addExpressionInOrder(event.header, CLAP_NOTE_EXPRESSION_PRESSURE, -1, channel, -1, 0.0);
            state.resetControllers();
            break;
          default:
            break;
        }
        break;
      default:
        break;
    }
  }
  _eventindices.swap(_translatedindices);
}

void ProcessAdapter::process(ProcessData &data)
{
  // CLAP requires event times within [0, frames_count); a host stamping
  // MIDIEventList packets with out-of-range timestamps (e.g. mach host time
  // instead of sample offsets) would otherwise make plugins that index their
  // buffers by event time read out of bounds — clamp into the block.
  if (data.numSamples > 0)
  {
    for (auto &e : _events)
    {
      if (e.header.time >= data.numSamples)
      {
        e.header.time = data.numSamples - 1;
      }
    }
  }
  sortEventIndices();
  if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_CLAP) translateControllers();
  _processData.frames_count = data.numSamples;
  _transport.flags = 0;

  if (data._AUtransportValid)
  {
    // TODO: transportchanged flag?
    _transport.flags |= data._isPlaying ? CLAP_TRANSPORT_IS_PLAYING : 0;
    _transport.flags |= data._isRecording ? CLAP_TRANSPORT_IS_RECORDING : 0;
    // CLAP_TRANSPORT_IS_RECORDING can not be retrieved from this data block
    _transport.flags |= data._isLooping ? CLAP_TRANSPORT_IS_LOOP_ACTIVE : 0;
    // the cycle comes from the host in beats, which clap_beattime counts in
    // CLAP_BEATTIME_FACTOR units, not in whole beats
    _transport.loop_start_beats = doubleToBeatTime(data._cycleStart);
    _transport.loop_end_beats = doubleToBeatTime(data._cycleEnd);

    _transport.song_pos_seconds = doubleToSecTime(data._currentSongPosInSeconds);
    _transport.flags |= CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
  }
  if (data._AUbeatAndTempoValid)
  {
    if (data._tempo != 0.0)
    {
      _transport.tempo = data._tempo;
      _transport.flags |= CLAP_TRANSPORT_HAS_TEMPO;
    }

    _transport.song_pos_beats = doubleToBeatTime(data._beat);
    _transport.flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE;
  }
  if (data._AUmusicalTimeValid)
  {
    _transport.flags |= CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
    _transport.tsig_denom = data._musicalDenominator;
    _transport.tsig_num = data._musicalNumerator;
    _transport.bar_start = data._currentDownBeat * CLAP_BEATTIME_FACTOR;
  }

  if (_numInputs)
  {
    for (uint32_t i = 0; i < _numInputs; ++i)
    {
      auto &m = static_cast<ausdk::AUInputElement &>(*_audioInputScope->SafeGetElement(i));
      // Silence reported by one input must not describe another input or the plugin output.
      auto inputFlags = data.flags & ~kAudioUnitRenderAction_OutputIsSilence;
      if (m.PullInput(inputFlags, data.timestamp, i, data.numSamples) == noErr)
      {
        AudioBufferList &myInBuffers = m.GetBufferList();
        auto num = myInBuffers.mNumberBuffers;
        this->_input_ports[i].channel_count = num;
        for (uint32_t j = 0; j < num; ++j)
        {
          assert(myInBuffers.mBuffers[j].mNumberChannels == 1);
          this->_input_ports[i].data32[j] = (float *)myInBuffers.mBuffers[j].mData;
        }
        // _input_ports[0].data32 = myInBuffers[0].mData;
      }
      else
      {
        for (uint32_t j = 0; j < this->_input_ports[i].channel_count; ++j)
        {
          this->_input_ports[i].data32[j] = _silent_input;
        }
      }
    }
  }
#if 0
  // older code template: remove
  // input handlling
  if ( _input_ports->channel_count() > 0)

  {
    _input_ports-
    auto* inp = *(_input_ports)(0);
    
    if ( GetInput(0)->PullInput(inFlags, inTimeStamp, 0, inFrames) == noErr )
    {
      AudioBufferList  &myInBuffers = GetInput(0)->GetBufferList();
      mInputs = (float *) myInBuffers.mBuffers[i].mData;
    }
  }
#endif
#if 1
  // output handling
  for (uint32_t i = 0; i < _numOutputs; i++)
  {
    auto &m = static_cast<ausdk::AUOutputElement &>(*_audioOutputScope->SafeGetElement(i));
    AudioBufferList &myOutBuffers = m.PrepareBuffer(data.numSamples);
    auto num = myOutBuffers.mNumberBuffers;
    this->_output_ports[i].channel_count = num;
    for (uint32_t j = 0; j < num; ++j)
    {
      assert(myOutBuffers.mBuffers[j].mNumberChannels == 1);
      this->_output_ports[i].data32[j] = (float *)myOutBuffers.mBuffers[j].mData;
      // placeholder AU output busses beyond the plugin's declared CLAP ports are
      // not written by the plugin, so emit silence rather than leaving them stale.
      if (i >= _clapNumOutputs)
      {
        std::memset(this->_output_ports[i].data32[j], 0, sizeof(float) * data.numSamples);
      }
    }
  }
#endif

  _plugin->process(_plugin, &_processData);
  processOutputEvents();

  // clean up and prepare the events for the next cycle
  _events.clear();
  _eventindices.clear();
  _limit = {};
  _sysexBuffers.releaseFirst(_sysexInDelivery);  // the rest came in meanwhile, for the next block
}

uint32_t ProcessAdapter::input_events_size(const struct clap_input_events *list)
{
  auto self = static_cast<ProcessAdapter *>(list->ctx);
  // the index list, not the event list: the two match one to one for a process()
  // cycle, but a flush narrows the indices to the parameter events and leaves the
  // rest of the queue in place.
  auto k = (uint32_t)self->_eventindices.size();
  return k;
}

// returns the pointer to an event in the list. The index accessed is not the position in the event list itself
// since all events indices were sorted by timestamp
const clap_event_header_t *ProcessAdapter::input_events_get(const struct clap_input_events *list,
                                                            uint32_t index)
{
  auto self = static_cast<ProcessAdapter *>(list->ctx);
  if (self->_eventindices.size() > index)
  {
    // we can safely return the note.header also for other event types
    // since they are at the same memory address
    auto realindex = self->_eventindices[index];
    return &(self->_events[realindex].header);
  }
  return nullptr;
}

bool ProcessAdapter::output_events_try_push(const struct clap_output_events *list,
                                            const clap_event_header_t *event)
{
  auto self = static_cast<ProcessAdapter *>(list->ctx);
  // mainly used for CLAP_EVENT_NOTE_CHOKE and CLAP_EVENT_NOTE_END
  // but also for parameter changes
  return self->enqueueOutputEvent(event);
}

// False means the event was lost for lack of room. One the wrapper has no use for is accepted.
bool ProcessAdapter::enqueueOutputEvent(const clap_event_header_t *event)
{
  // the type numbers below are those of the core event space only
  if (event->space_id != CLAP_CORE_EVENT_SPACE_ID) return true;

  switch (event->type)
  {
    case CLAP_EVENT_NOTE_END:
      return true;
      break;
    case CLAP_EVENT_NOTE_CHOKE:
    case CLAP_EVENT_NOTE_ON:
    case CLAP_EVENT_NOTE_OFF:
    case CLAP_EVENT_NOTE_EXPRESSION:
    case CLAP_EVENT_MIDI:
    case CLAP_EVENT_MIDI_SYSEX:
    case CLAP_EVENT_MIDI2:
      return _midiouts->send(*reinterpret_cast<const clap_multi_event_t *>(event));
    case CLAP_EVENT_PARAM_VALUE:
    {
      auto ev = (clap_event_param_value *)event;
      _automation->onPerformEdit(ev);
    }

      return true;
      break;
    case CLAP_EVENT_PARAM_MOD:
      return true;
      break;
    case CLAP_EVENT_PARAM_GESTURE_BEGIN:
    {
      auto ev = (clap_event_param_gesture *)event;
      auto param = _parameters->find(ev->param_id);
      if (param != _parameters->end())
      {
        _gesturedParameters.push_back(ev->param_id);
        _automation->onBeginEdit(ev->param_id);
      }
    }
      return true;

      break;
    case CLAP_EVENT_PARAM_GESTURE_END:
    {
      auto ev = (clap_event_param_gesture *)event;
      auto n = std::remove(_gesturedParameters.begin(), _gesturedParameters.end(), ev->param_id);
      if (n != _gesturedParameters.end())
      {
        _gesturedParameters.erase(n, _gesturedParameters.end());
        _automation->onEndEdit(ev->param_id);
      }
    }
      return true;
      break;

    default:
      break;
  }
  return true;
}

void ProcessAdapter::processOutputEvents()
{
}

// AudioUnitProperties.h, kMusicDeviceProperty_DualSchedulingMode: once the host
// has switched the mode on, the IsScheduled bit is set on events scheduled ahead
// from a prerecorded track and clear on events sent in response to realtime
// input. Without the mode the host makes no such distinction, so nothing is live.
bool ProcessAdapter::isLive(UInt32 inOffsetSampleFrame) const
{
  return _dualSchedulingMode.load(std::memory_order_relaxed) &&
         (inOffsetSampleFrame & kMusicDeviceSampleFrameMask_IsScheduled) == 0;
}

void ProcessAdapter::addMIDIEvent(UInt32 inStatus, UInt32 inData1, UInt32 inData2,
                                  UInt32 inOffsetSampleFrame, bool offsetHasSchedulingBit)
{
  const UInt32 strippedStatus = (inStatus & 0xf0U) >> 4;  // NOLINT
  const UInt32 channel = inStatus & 0x0fU;                // NOLINT

  auto deltaFrames = inOffsetSampleFrame & kMusicDeviceSampleFrameMask_SampleOffset;

  bool live = offsetHasSchedulingBit && isLive(inOffsetSampleFrame);

  clap_multi_event n;
  n.header.time = deltaFrames;
  // type is being set further down
  n.header.flags = 0 + (live ? CLAP_EVENT_IS_LIVE : 0);
  // n.header.size is set further down
  n.header.space_id = 0;

  switch (strippedStatus)
  {
    case 0:
    case 1:
    case 2:
    case 3:
    case 4:
    case 5:
    case 6:
    case 7:
    default:
      // no running status
      break;
    case 8:  // note off
    case 9:  // note on
    {
      // MIDI 1.0 running-status convention: a note-on with velocity 0 is a note-off
      const bool noteOn = (strippedStatus == 9) && ((inData2 & 0x7F) != 0);
      switch (_preferred_midi_dialect)
      {
        case CLAP_NOTE_DIALECT_CLAP:
          n.header.type = noteOn ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF;
          n.header.size = sizeof(clap_event_note_t);

          n.note.port_index = 0;
          n.note.note_id = -1;
          n.note.key = (inData1 & 0x7F);
          n.note.velocity = 1.f * (inData2 & 0x7F) / 127.f;
          n.note.channel = channel;
          break;
        case CLAP_NOTE_DIALECT_MIDI:
        case CLAP_NOTE_DIALECT_MIDI_MPE:
        case CLAP_NOTE_DIALECT_MIDI2:
        default:
          // A legacy MIDI1 source note maps to raw MIDI for every non-CLAP
          // dialect. (Synthesising MIDI2/UMP from a MIDI1 source, when a plugin
          // prefers MIDI2, is handled on the UMP path, not here.)
          n.header.type = CLAP_EVENT_MIDI;
          n.header.size = sizeof(clap_event_midi_t);

          n.midi.port_index = 0;
          n.midi.data[0] = inStatus;
          n.midi.data[1] = inData1;
          n.midi.data[2] = inData2;
          break;
      }
      enqueue(n);
      break;
    }
    case 0xA:  // polyphonic (per-key) pressure / aftertouch
      if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_CLAP)
      {
        // translate to a per-note pressure expression. note_id is a wildcard
        // (-1) because notes created on the MIDI input path have no id; the
        // key+channel identify the target note.
        n.header.type = CLAP_EVENT_NOTE_EXPRESSION;
        n.header.size = sizeof(clap_event_note_expression_t);

        n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_PRESSURE;
        n.noteexpression.note_id = -1;
        n.noteexpression.port_index = 0;
        n.noteexpression.channel = channel;
        n.noteexpression.key = (inData1 & 0x7F);
        n.noteexpression.value = 1.0 * (inData2 & 0x7F) / 127.0;  // range 0..1
      }
      else
      {
        n.header.type = CLAP_EVENT_MIDI;
        n.header.size = sizeof(clap_event_midi_t);

        n.midi.port_index = 0;
        n.midi.data[0] = inStatus;
        n.midi.data[1] = inData1;
        n.midi.data[2] = inData2;
      }
      enqueue(n);
      break;
    case 0xD:  // channel pressure (2 bytes)
    case 0xE:  // pitch bend
      // For the CLAP dialect process() turns these into expressions, where the order of the
      // events and with it the state of the channel is known. See translateControllers().
    case 0xB:  // control change
    case 0xC:  // program change (2 bytes)
      // CLAP has no generic typed event for the controllers and programs; forward as raw MIDI.
      n.header.type = CLAP_EVENT_MIDI;
      n.header.size = sizeof(clap_event_midi_t);

      n.midi.port_index = 0;
      n.midi.data[0] = inStatus;
      n.midi.data[1] = inData1;
      n.midi.data[2] = inData2;

      enqueue(n);
      break;
    case 0xF:  // system common and realtime
    {
      // not SysEx, which has its own entry point, and not the undefined ones
      constexpr uint16_t passedOn = 0xDD4E;  // F1-F3, F6, F8, FA-FC, FE, FF
      if ((passedOn & (1U << channel)) == 0) break;
      // A plugin that asked for CLAP events has the transport for this.
      if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_CLAP) break;
      if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_MIDI2)
      {
        const uint32_t word =
            (0x1U << 28) | ((inStatus & 0xFFU) << 16) | ((inData1 & 0x7FU) << 8) | (inData2 & 0x7FU);
        addMIDI2Event(&word, 1, deltaFrames);
        break;
      }
      n.header.type = CLAP_EVENT_MIDI;
      n.header.size = sizeof(clap_event_midi_t);

      n.midi.port_index = 0;
      n.midi.data[0] = inStatus;
      n.midi.data[1] = inData1;
      n.midi.data[2] = inData2;
      enqueue(n);
      break;
    }
  }
}

void ProcessAdapter::addMIDI2Event(const uint32_t *words, uint32_t nWords, UInt32 inOffsetSampleFrame)
{
  if (!words || nWords == 0) return;

  // no IsScheduled bit on this path (see process.h), so never CLAP_EVENT_IS_LIVE
  auto deltaFrames = inOffsetSampleFrame & kMusicDeviceSampleFrameMask_SampleOffset;

  clap_multi_event n;
  n.header.time = deltaFrames;
  n.header.type = CLAP_EVENT_MIDI2;
  n.header.size = sizeof(clap_event_midi2_t);
  n.header.flags = 0;
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;

  n.midi2.port_index = 0;
  n.midi2.data[0] = words[0];
  n.midi2.data[1] = (nWords > 1) ? words[1] : 0;
  n.midi2.data[2] = (nWords > 2) ? words[2] : 0;
  n.midi2.data[3] = (nWords > 3) ? words[3] : 0;

  enqueue(n);
}

void ProcessAdapter::addSysExEvent(const uint8_t *data, uint32_t length, UInt32 inOffsetSampleFrame)
{
  if (!data || length == 0) return;

  // no IsScheduled bit on this path (see process.h), so never CLAP_EVENT_IS_LIVE
  auto deltaFrames = inOffsetSampleFrame & kMusicDeviceSampleFrameMask_SampleOffset;

  const auto &limit = _delivering ? _deferredLimit : _limit;
  if (limit.numMIDI >= kMaxQueuedMIDI) return;
  const size_t pending = _sysexBuffers.bytesInUse();
  if (pending > 0 && pending + length > kMaxSysExBytes) return;

  // keep the payload alive until the plugin consumes it during process()
  const auto &owned = _sysexBuffers.acquire(data, length);

  clap_multi_event n;
  n.header.time = deltaFrames;
  n.header.type = CLAP_EVENT_MIDI_SYSEX;
  n.header.size = sizeof(clap_event_midi_sysex_t);
  n.header.flags = 0;
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;

  n.sysex.port_index = 0;
  n.sysex.buffer = owned.data();
  n.sysex.size = static_cast<uint32_t>(owned.size());

  enqueue(n);
}

void ProcessAdapter::startNote(int32_t note_id, int16_t channel, float pitch, float velocity,
                               UInt32 inOffsetSampleFrame)
{
  auto deltaFrames = inOffsetSampleFrame & kMusicDeviceSampleFrameMask_SampleOffset;
  bool live = isLive(inOffsetSampleFrame);
  const int16_t key = static_cast<int16_t>(note_id & 0x7F);

  clap_multi_event n;
  n.header.time = deltaFrames;
  n.header.flags = 0 + (live ? CLAP_EVENT_IS_LIVE : 0);
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;

  if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_CLAP)
  {
    n.header.type = CLAP_EVENT_NOTE_ON;
    n.header.size = sizeof(clap_event_note_t);
    n.note.port_index = 0;
    n.note.note_id = note_id;
    n.note.channel = channel;
    n.note.key = key;
    n.note.velocity = std::clamp(velocity / 127.0, 0.0, 1.0);
    enqueue(n);

    // carry the fractional part of the pitch as a per-note tuning expression
    const double frac = static_cast<double>(pitch) - static_cast<double>(key);
    if (frac != 0.0)
    {
      clap_multi_event t;
      t.header.time = deltaFrames;
      t.header.flags = n.header.flags;
      t.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
      t.header.type = CLAP_EVENT_NOTE_EXPRESSION;
      t.header.size = sizeof(clap_event_note_expression_t);
      t.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_TUNING;  // semitones
      t.noteexpression.note_id = note_id;
      t.noteexpression.port_index = 0;
      t.noteexpression.channel = channel;
      t.noteexpression.key = key;
      t.noteexpression.value = frac;
      enqueue(t);
    }
  }
  else if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_MIDI2)
  {
    n.header.type = CLAP_EVENT_MIDI2;
    n.header.size = sizeof(clap_event_midi2_t);
    n.midi2.port_index = 0;
    n.midi2.data[0] = (0x4U << 28) | (0x9U << 20) | (static_cast<uint32_t>(channel & 0x0F) << 16) |
                      (static_cast<uint32_t>(key) << 8);
    // never 0: legal here, but a note off for a plugin that translates it to MIDI 1.0
    n.midi2.data[1] = static_cast<uint32_t>(std::max<uint16_t>(1, velocityToMIDI2(velocity))) << 16;
    n.midi2.data[2] = n.midi2.data[3] = 0;
    if (pitch != static_cast<float>(key))
    {
      // attribute 3: the pitch of this note, 7 bits of semitones and 9 bits of fraction
      n.midi2.data[0] |= 0x3U;
      n.midi2.data[1] |= static_cast<uint32_t>(
          std::clamp(std::lround(static_cast<double>(pitch) * 512.0), 0L, 0xFFFFL));
    }
    enqueue(n);
  }
  else
  {
    // never 0, which would be a note off
    const float v = std::clamp(std::round(velocity), 1.f, 127.f);
    n.header.type = CLAP_EVENT_MIDI;
    n.header.size = sizeof(clap_event_midi_t);
    n.midi.port_index = 0;
    n.midi.data[0] = static_cast<uint8_t>(0x90u | (channel & 0x0F));
    n.midi.data[1] = static_cast<uint8_t>(key & 0x7F);
    n.midi.data[2] = static_cast<uint8_t>(v);
    enqueue(n);
  }
}

void ProcessAdapter::stopNote(int32_t note_id, int16_t channel, UInt32 inOffsetSampleFrame)
{
  auto deltaFrames = inOffsetSampleFrame & kMusicDeviceSampleFrameMask_SampleOffset;
  bool live = isLive(inOffsetSampleFrame);
  const int16_t key = static_cast<int16_t>(note_id & 0x7F);

  clap_multi_event n;
  n.header.time = deltaFrames;
  n.header.flags = 0 + (live ? CLAP_EVENT_IS_LIVE : 0);
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;

  if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_CLAP)
  {
    n.header.type = CLAP_EVENT_NOTE_OFF;
    n.header.size = sizeof(clap_event_note_t);
    n.note.port_index = 0;
    n.note.note_id = note_id;
    n.note.channel = channel;
    n.note.key = key;
    n.note.velocity = 0.0;
    enqueue(n);
  }
  else if (_preferred_midi_dialect == CLAP_NOTE_DIALECT_MIDI2)
  {
    n.header.type = CLAP_EVENT_MIDI2;
    n.header.size = sizeof(clap_event_midi2_t);
    n.midi2.port_index = 0;
    n.midi2.data[0] = (0x4U << 28) | (0x8U << 20) | (static_cast<uint32_t>(channel & 0x0F) << 16) |
                      (static_cast<uint32_t>(key) << 8);
    n.midi2.data[1] = n.midi2.data[2] = n.midi2.data[3] = 0;
    enqueue(n);
  }
  else
  {
    n.header.type = CLAP_EVENT_MIDI;
    n.header.size = sizeof(clap_event_midi_t);
    n.midi.port_index = 0;
    n.midi.data[0] = static_cast<uint8_t>(0x80u | (channel & 0x0F));
    n.midi.data[1] = static_cast<uint8_t>(key & 0x7F);
    n.midi.data[2] = 0;
    enqueue(n);
  }
}

void ProcessAdapter::addParameterEvent(const clap_param_info_t &info, double value,
                                       uint32_t inOffsetSampleFrame)
{
  clap_multi_event n;
  n.header.size = sizeof(n.param);
  n.header.type = CLAP_EVENT_PARAM_VALUE;
  n.header.space_id = 0;
  // AudioUnitSetParameter is among the calls whose offset carries the
  // dual-scheduling IsScheduled bit. Strip it, but derive no CLAP_EVENT_IS_LIVE:
  // AUBase::ScheduleParameter() lands in WrapAsAUV2::SetParameter() too, with an
  // offset that has no such bit, and the two cannot be told apart here.
  n.header.time = inOffsetSampleFrame & kMusicDeviceSampleFrameMask_SampleOffset;
  n.header.flags = 0;

  n.param.value = value;
  n.param.param_id = info.id;
  n.param.cookie = info.cookie;
  n.param.port_index = -1;
  n.param.key = -1;
  n.param.channel = -1;
  n.param.note_id = -1;

  enqueue(n);
}

// Moves the queued parameter events onto another adapter. This exists for one
// moment: deactivateCLAP() drops the process adapter, and anything the host set
// since the last render or flush is still sitting in it. Those values are as
// real as any other -- a host that sets a parameter and then deactivates the
// unit (a restart, a format change, a project close-and-reopen) has been told
// nothing went wrong -- so they move to the adapter the deactivated state
// flushes from rather than dying with this one.
//
// Only parameter events move. Everything else queued here belongs to a render
// that is not going to happen now, and a flush may not carry it anyway.
//
// The offsets go with the block they were offsets into, and dropping them is
// not tidiness: sortEventIndices() sorts on time first, and only breaks ties on
// the insertion index. Left as they were, an event stamped into some earlier
// block would sort *after* a value the deactivated state queues later at time
// 0 -- the stale value applied last, which is the inversion this transfer
// exists to avoid. At 0 they all tie, and the tiebreak then orders them the way
// they arrived: these first, anything queued afterwards over the top.
//
// Order follows position in _events, because flush() rebuilds _eventindices
// over it before sorting. Keeping the index list in step here is for a
// process() that never comes on the adapter these are going to.
size_t ProcessAdapter::transferPendingParametersTo(ProcessAdapter &other)
{
  if (&other == this) return 0;

  size_t moved = 0;
  size_t kept = 0;
  for (size_t i = 0; i < _events.size(); ++i)
  {
    if (isParameterEvent(_events[i].header.type))
    {
      clap_multi_event_t n = _events[i];
      n.header.time = 0;
      other.enqueue(n);
      ++moved;
    }
    else
    {
      _events[kept++] = _events[i];
    }
  }

  _events.resize(kept);
  _eventindices.clear();
  for (size_t i = 0; i < kept; ++i) _eventindices.emplace_back(i);

  return moved;
}

size_t ProcessAdapter::transferPendingEventsTo(ProcessAdapter &other)
{
  if (&other == this) return 0;

  settlePendingEvents();
  for (auto event : _events)
  {
    if (event.header.type == CLAP_EVENT_MIDI_SYSEX)
    {
      other.addSysExEvent(event.sysex.buffer, event.sysex.size, 0);
      continue;
    }
    other.enqueue(event);
  }

  const size_t moved = _events.size();
  _events.clear();
  _eventindices.clear();
  _limit = {};
  _sysexBuffers.reset();
  return moved;
}

// For a state or preset load while the host is rendering: the next render would
// deliver these after the load, over the values it set. Notes, MIDI and SysEx
// stay queued for that render. Shrinks within capacity, so no allocation.
size_t ProcessAdapter::dropPendingParameters()
{
  size_t kept = 0;
  for (size_t i = 0; i < _events.size(); ++i)
  {
    if (!isParameterEvent(_events[i].header.type)) _events[kept++] = _events[i];
  }
  const size_t dropped = _events.size() - kept;

  _events.resize(kept);
  _eventindices.clear();
  for (size_t i = 0; i < kept; ++i) _eventindices.emplace_back(i);

  return dropped;
}
}  // namespace Clap::AUv2
