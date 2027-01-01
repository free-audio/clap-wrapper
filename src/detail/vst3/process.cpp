#include "process.h"
#include <pluginterfaces/vst/ivstevents.h>
#include <pluginterfaces/vst/ivstparameterchanges.h>
#include <pluginterfaces/vst/ivstmidicontrollers.h>
#include <pluginterfaces/vst/ivstcomponent.h>

#include "parameter.h"
#include <algorithm>

#include <cmath>
#include "../clap/automation.h"

namespace Clap
{
using namespace Steinberg;

namespace
{
// 0..1 to 0..127. Rounded, because n / 127.f * 127 can be just below n.
uint8_t to7Bit(double normalized)
{
  return static_cast<uint8_t>(std::round(std::clamp(normalized, 0.0, 1.0) * 127.0));
}
}  // namespace

void ProcessAdapter::setupProcessing(const clap_plugin_t *plugin, const clap_plugin_params_t *ext_params,
                                     Vst::BusList &audioinputs, Vst::BusList &audiooutputs,
                                     uint32_t numSamples, size_t /*numEventInputs*/,
                                     size_t /*numEventOutputs*/,
                                     Steinberg::Vst::ParameterContainer &params,
                                     Steinberg::Vst::IComponentHandler *componenthandler,
                                     IAutomation *automation, std::vector<clap_id> &gesturedParameters,
                                     bool enablePolyPressure, bool supportsTuningNoteExpression,
                                     uint32_t inputDialects, uint32_t preferredInputDialect)
{
  _plugin = plugin;
  _ext_params = ext_params;
  _audioinputs = &audioinputs;
  _audiooutputs = &audiooutputs;

  parameters = &params;
  _componentHandler = componenthandler;
  _automation = automation;
  _gesturedParameters = &gesturedParameters;

  if (numSamples > 0)
  {
    _silent_input = std::make_unique<float[]>(numSamples);
    _silent_output = std::make_unique<float[]>(numSamples);
  }

  auto numInputs = (uint32_t)_audioinputs->size();
  auto numOutputs = (uint32_t)_audiooutputs->size();

  _processData.audio_inputs_count = numInputs;

  if (numInputs > 0)
  {
    _input_ports = std::make_unique<clap_audio_buffer_t[]>(numInputs);
    for (auto i = 0U; i < numInputs; ++i)
    {
      clap_audio_buffer_t &bus = _input_ports[i];
      Vst::BusInfo info;
      if (_audioinputs->at(i)->getInfo(info))
      {
        bus.channel_count = info.channelCount;
        bus.constant_mask = 0;
        bus.latency = 0;
        bus.data64 = nullptr;
        bus.data32 = nullptr;
      }
    }
    _processData.audio_inputs = _input_ports.get();
  }
  else
  {
    _input_ports = nullptr;
    _processData.audio_inputs = nullptr;
  }

  _processData.audio_outputs_count = numOutputs;

  if (numOutputs > 0)
  {
    _output_ports = std::make_unique<clap_audio_buffer_t[]>(numOutputs);
    for (auto i = 0U; i < numOutputs; ++i)
    {
      clap_audio_buffer_t &bus = _output_ports[i];
      Vst::BusInfo info;
      if (_audiooutputs->at(i)->getInfo(info))
      {
        bus.channel_count = info.channelCount;
        bus.constant_mask = 0;
        bus.latency = 0;
        bus.data64 = nullptr;
        bus.data32 = nullptr;
      }
    }
    _processData.audio_outputs = _output_ports.get();
  }
  else
  {
    _output_ports = nullptr;
    _processData.audio_outputs = nullptr;
  }

  _processData.in_events = &_in_events;
  _processData.out_events = &_out_events;

  _processData.transport = &_transport;

  _in_events.ctx = this;
  _in_events.size = input_events_size;
  _in_events.get = input_events_get;

  _out_events.ctx = this;
  _out_events.try_push = output_events_try_push;

  _events.clear();
  _events.reserve(8192);
  _eventindices.clear();
  _eventindices.reserve(_events.capacity());

  _out_events.ctx = this;

  _activeNotes.reserve(32);
  _outputNotes.reserve(256);
  for (auto &pool : _sysexOutBuffers) pool.prepare(16);

  _supportsPolyPressure = enablePolyPressure;
  _supportsTuningNoteExpression = supportsTuningNoteExpression;

  // Notes follow the preference of the port. If that is a dialect it does not support or
  // one the wrapper has no input for (MIDI 2.0), they are CLAP notes where possible, as
  // only those keep the note id and the expressions.
  const uint32_t midiDialects = inputDialects & (CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE);
  _notesAsMidi = (inputDialects & CLAP_NOTE_DIALECT_CLAP) ? (midiDialects & preferredInputDialect) != 0
                                                          : midiDialects != 0;
}

void ProcessAdapter::activateAudioBus(Steinberg::Vst::BusDirection dir, int32 index, TBool state)
{
  /*
    if (dir == Vst::kInput)
    {
      auto& map = _bogus_buffers->_in_channelmap[index];
      if (state)
        _bogus_buffers->_active_mask_in |= map._bitmap;
      else
        _bogus_buffers->_active_mask_in &= ~map._bitmap;
    }
    if (dir == Vst::kOutput)
    {
      auto& map = _bogus_buffers->_out_channelmap[index];
      if (state)
        _bogus_buffers->_active_mask_out |= map._bitmap;
      else
        _bogus_buffers->_active_mask_out &= ~map._bitmap;
    }
    */
}

inline clap_beattime doubleToBeatTime(double t)
{
  return std::round(t * CLAP_BEATTIME_FACTOR);
}

inline clap_sectime doubleToSecTime(double t)
{
  return round(t * CLAP_SECTIME_FACTOR);
}

void ProcessAdapter::flush()
{
  // minimal processing if _ext_params is existent
  if (_ext_params)
  {
    _events.clear();
    _eventindices.clear();

    // sortEventIndices(); call only if there would be any input event
    _ext_params->flush(_plugin, _processData.in_events, _processData.out_events);
  }
}

// this converts the ProcessContext data from VST to CLAP
void ProcessAdapter::process(Steinberg::Vst::ProcessData &data)
{
  // remember the ProcessData pointer during process
  _vstdata = &data;
  if (_sysexOutUsed)
  {
    _sysexOutCurrent = (_sysexOutCurrent + 1) % _sysexOutBuffers.size();
    _sysexOutBuffers[_sysexOutCurrent].reset();
    _sysexOutUsed = false;
  }
  if (_noteResetRequested.exchange(false))
  {
    _activeNotes.clear();
    _outputNotes.clear();
  }

  /// convert timing
  _transport.header = {sizeof(_transport), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_TRANSPORT, 0};

  _transport.flags = 0;
  if (_vstdata->processContext)
  {
    // converting the flags
    _transport.flags |=
        0
        // kPlaying = 1 << 1,		///< currently playing
        | ((_vstdata->processContext->state & Vst::ProcessContext::kPlaying) ? CLAP_TRANSPORT_IS_PLAYING
                                                                             : 0)
        // kRecording = 1 << 3,		///< currently recording
        | ((_vstdata->processContext->state & Vst::ProcessContext::kRecording)
               ? CLAP_TRANSPORT_IS_RECORDING
               : 0)
        // kCycleActive = 1 << 2,		///< cycle is active
        | ((_vstdata->processContext->state & Vst::ProcessContext::kCycleActive)
               ? CLAP_TRANSPORT_IS_LOOP_ACTIVE
               : 0)
        // kTempoValid = 1 << 10,	///< tempo contains valid information
        |
        ((_vstdata->processContext->state & Vst::ProcessContext::kTempoValid) ? CLAP_TRANSPORT_HAS_TEMPO
                                                                              : 0) |
        ((_vstdata->processContext->state & Vst::ProcessContext::kBarPositionValid)
             ? CLAP_TRANSPORT_HAS_BEATS_TIMELINE
             : 0) |
        ((_vstdata->processContext->state & Vst::ProcessContext::kTimeSigValid)
             ? CLAP_TRANSPORT_HAS_TIME_SIGNATURE
             : 0)

        // the rest of the flags has no meaning to CLAP
        // kSystemTimeValid = 1 << 8,		///< systemTime contains valid information
        // kContTimeValid = 1 << 17,	///< continousTimeSamples contains valid information
        //
        // kProjectTimeMusicValid = 1 << 9,///< projectTimeMusic contains valid information
        // kBarPositionValid = 1 << 11,	///< barPositionMusic contains valid information
        // kCycleValid = 1 << 12,	///< cycleStartMusic and barPositionMusic contain valid information
        //
        // kClockValid = 1 << 15		///< samplesToNextClock valid
        // kTimeSigValid = 1 << 13,	///< timeSigNumerator and timeSigDenominator contain valid information
        // kChordValid = 1 << 18,	///< chord contains valid information
        //
        // kSmpteValid = 1 << 14,	///< smpteOffset and frameRate contain valid information
        ;

    _transport.song_pos_beats = 0;

    // samplerate and projectTimeSamples are always valid
    _transport.flags |= CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;
    _transport.song_pos_seconds = doubleToSecTime(_vstdata->processContext->projectTimeSamples /
                                                  _vstdata->processContext->sampleRate);

    if ((_vstdata->processContext->state & Vst::ProcessContext::kProjectTimeMusicValid))
    {
      _transport.flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE;
      _transport.song_pos_beats = doubleToBeatTime(_vstdata->processContext->projectTimeMusic);
    }

    _transport.tempo = 120;
    _transport.tempo_inc = 0;
    if ((_vstdata->processContext->state & Vst::ProcessContext::kTempoValid))
    {
      _transport.tempo = _vstdata->processContext->tempo;
    }

    _transport.loop_start_beats = 0;
    _transport.loop_end_beats = 0;
    _transport.loop_start_seconds = 0;
    _transport.loop_end_seconds = 0;

    if ((_vstdata->processContext->state & Vst::ProcessContext::kCycleValid))
    {
      _transport.loop_start_beats = doubleToBeatTime(_vstdata->processContext->cycleStartMusic);
      _transport.loop_end_beats = doubleToBeatTime(_vstdata->processContext->cycleEndMusic);
    }

    _transport.tsig_num = 4;
    _transport.tsig_denom = 4;
    if ((_vstdata->processContext->state & Vst::ProcessContext::kTimeSigValid))
    {
      _transport.tsig_num = _vstdata->processContext->timeSigNumerator;
      _transport.tsig_denom = _vstdata->processContext->timeSigDenominator;
    }

    _transport.bar_start = 0;
    _transport.bar_number = 0;
    if ((_vstdata->processContext->state & Vst::ProcessContext::kBarPositionValid))
    {
      _transport.bar_start = _vstdata->processContext->barPositionMusic * CLAP_BEATTIME_FACTOR;
    }
    _processData.steady_time = _vstdata->processContext->projectTimeSamples;
  }

  // setting up transport
  _processData.frames_count = _vstdata->numSamples;

  // always clear
  _events.clear();
  _eventindices.clear();

  processInputEvents(_vstdata->inputEvents);

  if (_vstdata->inputParameterChanges)
  {
    auto numPevent = _vstdata->inputParameterChanges->getParameterCount();
    for (decltype(numPevent) i = 0; i < numPevent; ++i)
    {
      auto k = _vstdata->inputParameterChanges->getParameterData(i);

      // get the Vst3Parameter
      auto paramid = k->getParameterId();

      // if a parameter is currently edited by a user, we are not allowed to send this back to the CLAP.
      // this is a fundamental difference between VST3 and CLAP
      if (std::find(_gesturedParameters->begin(), _gesturedParameters->end(), paramid) !=
          _gesturedParameters->end())
      {
        continue;
      }

      auto param = (Vst3Parameter *)parameters->getParameter(paramid);
      if (param)
      {
        if (param->isPreset)
        {
          // The preset selector. Only the last point in the block matters -
          // loading three presets because a host sent three points would be
          // absurd - and the load itself must happen on the main thread, so
          // all that happens here is a request.
          auto nums = k->getPointCount();
          Vst::ParamValue value;
          int32 offset;
          if (nums > 0 && k->getPoint(nums - 1, offset, value) == kResultOk && _automation)
          {
            const auto index = static_cast<int64_t>(param->asClapValue(value) + 0.5);
            if (index >= 0) _automation->onRequestPresetLoad(static_cast<size_t>(index));
          }
          continue;
        }

        if (param->isMidi)
        {
          // every point, not only the last one: a sustain pedal can go up and down
          // within a block, and (N)RPNs repeat controllers
          const auto nums = k->getPointCount();
          for (int32 point = 0; point < nums; ++point)
          {
            Vst::ParamValue value;
            int32 offset;
            if (k->getPoint(point, offset, value) != kResultOk) continue;

            const auto time = inputTime(offset);
            const auto val = static_cast<uint16_t>(param->asClapValue(value));
            const auto low = static_cast<uint8_t>(val & 0x7F);
            switch (param->controller)
            {
              case Vst::ControllerNumbers::kAfterTouch:
                pushInputMidi(time, 0, 0xD0 | param->channel, low, 0);
                break;
              case Vst::ControllerNumbers::kPitchBend:  // LSB, MSB
                pushInputMidi(time, 0, 0xE0 | param->channel, low, (val >> 7) & 0x7F);
                break;
              case Vst::ControllerNumbers::kCtrlProgramChange:
                pushInputMidi(time, 0, 0xC0 | param->channel, low, 0);
                break;
              default:
                pushInputMidi(time, 0, 0xB0 | param->channel, param->controller, low);
                break;
            }
          }
        }
        else
        {
          const auto nums = k->getPointCount();
          for (int32 point = 0; point < nums; ++point)
          {
            Vst::ParamValue value;
            int32 offset;
            if (k->getPoint(point, offset, value) != kResultOk) continue;

            clap_multi_event_t n;
            n.param.header.type = CLAP_EVENT_PARAM_VALUE;
            n.param.header.flags = 0;
            n.param.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            n.param.header.time = inputTime(offset);
            n.param.header.size = sizeof(clap_event_param_value);
            n.param.param_id = param->id;
            n.param.cookie = param->cookie;

            // nothing note specific
            n.param.note_id = -1;  // always global
            n.param.port_index = -1;
            n.param.channel = -1;
            n.param.key = -1;

            n.param.value = param->asClapValue(value);
            pushInputEvent(n);
          }
        }
      }
    }
  }

  sortEventIndices();

  bool doProcess = true;

  if (_vstdata->numSamples > 0)
  {
    // setting the buffers
    auto inbusses = _audioinputs->size();
    for (auto i = 0U; i < inbusses; ++i)
    {
      // a host may provide fewer busses than we declared; treat a missing bus like a channel mismatch
      if (_vstdata->inputs && i < (uint32_t)_vstdata->numInputs &&
          _vstdata->inputs[i].numChannels == (Steinberg::int32)_input_ports[i].channel_count)
      {
        _input_ports[i].data32 = _vstdata->inputs[i].channelBuffers32;
      }
      else
      {
        doProcess = false;
      }
    }

    auto outbusses = _audiooutputs->size();
    for (auto i = 0U; i < outbusses; ++i)
    {
      if (_vstdata->outputs && i < (uint32_t)_vstdata->numOutputs &&
          _vstdata->outputs[i].numChannels == (Steinberg::int32)_output_ports[i].channel_count)
      {
        _output_ports[i].data32 = _vstdata->outputs[i].channelBuffers32;
      }
      else
      {
        doProcess = false;
      }
    }
    if (doProcess)
      _plugin->process(_plugin, &_processData);
    else
    {
      if (_ext_params)
      {
        _ext_params->flush(_plugin, _processData.in_events, _processData.out_events);
      }
    }
  }
  else
  {
    if (_ext_params)
    {
      _ext_params->flush(_plugin, _processData.in_events, _processData.out_events);
    }
    else
    {
      // something was now very very wrong here..
    }
  }

  processOutputParams(data);

  _vstdata = nullptr;
}

void ProcessAdapter::processOutputParams(Steinberg::Vst::ProcessData &data)
{
}

uint32_t ProcessAdapter::input_events_size(const struct clap_input_events *list)
{
  auto self = static_cast<ProcessAdapter *>(list->ctx);
  return (uint32_t)self->_events.size();
  // return self->_vstdata->inputEvents->getEventCount();
}

// returns the pointer to an event in the list. The index accessed is not the position in the event list itself
// since all events indices were sorted by timestamp
const clap_event_header_t *ProcessAdapter::input_events_get(const struct clap_input_events *list,
                                                            uint32_t index)
{
  auto self = static_cast<ProcessAdapter *>(list->ctx);
  if (self->_events.size() > index)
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

uint32_t ProcessAdapter::inputTime(Steinberg::int32 sampleOffset) const
{
  const auto last = _vstdata ? std::max<int32>(_vstdata->numSamples - 1, 0) : 0;
  return static_cast<uint32_t>(std::clamp<int32>(sampleOffset, 0, last));
}

void ProcessAdapter::pushInputEvent(const clap_multi_event_t &event)
{
  _eventindices.push_back(_events.size());
  _events.push_back(event);
}

void ProcessAdapter::pushInputMidi(uint32_t time, uint32_t flags, uint8_t status, uint8_t data1,
                                   uint8_t data2)
{
  clap_multi_event_t n;
  n.midi.header = {sizeof(clap_event_midi_t), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, flags};
  n.midi.port_index = 0;
  n.midi.data[0] = status;
  n.midi.data[1] = data1;
  n.midi.data[2] = data2;
  pushInputEvent(n);
}

void ProcessAdapter::processInputEvents(Steinberg::Vst::IEventList *eventlist)
{
  if (!eventlist) return;

  Vst::Event vstevent;
  auto numev = eventlist->getEventCount();
  for (decltype(numev) i = 0; i < numev; ++i)
  {
    if (eventlist->getEvent(i, vstevent) != kResultOk) continue;

    const auto time = inputTime(vstevent.sampleOffset);
    const uint32_t flags = (vstevent.flags & Vst::Event::kIsLive) ? CLAP_EVENT_IS_LIVE : 0;

    switch (vstevent.type)
    {
      case Vst::Event::kNoteOnEvent:
      {
        const auto &on = vstevent.noteOn;
        if (_notesAsMidi)
        {
          // velocity 0 would be a note off
          pushInputMidi(time, flags, 0x90 | (on.channel & 0x0F), on.pitch & 0x7F,
                        std::max<uint8_t>(to7Bit(on.velocity), 1));
          break;
        }

        clap_multi_event_t n;
        n.note.header = {sizeof(clap_event_note), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_NOTE_ON,
                         flags};
        n.note.note_id = on.noteId;
        n.note.port_index = 0;
        n.note.channel = on.channel;
        n.note.key = on.pitch;
        n.note.velocity = on.velocity;
        pushInputEvent(n);
        addToActiveNotes(&n.note);

        // CLAP doesn't support note-on retuning but does support note expressions so
        // convert but only if your target clap supports note expressions
        if (_supportsTuningNoteExpression && on.tuning != 0)
        {
          clap_multi_event_t t;
          t.noteexpression.header = {sizeof(clap_event_note_expression), time, CLAP_CORE_EVENT_SPACE_ID,
                                     CLAP_EVENT_NOTE_EXPRESSION, flags};
          t.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_TUNING;
          t.noteexpression.note_id = on.noteId;
          t.noteexpression.port_index = 0;
          t.noteexpression.channel = on.channel;
          t.noteexpression.key = on.pitch;
          // VST3 Tuning is float in cents. We are in semitones. So
          t.noteexpression.value = on.tuning * 0.01;
          pushInputEvent(t);
        }
        break;
      }
      case Vst::Event::kNoteOffEvent:
      {
        const auto &off = vstevent.noteOff;
        if (_notesAsMidi)
        {
          pushInputMidi(time, flags, 0x80 | (off.channel & 0x0F), off.pitch & 0x7F,
                        to7Bit(off.velocity));
          break;
        }

        clap_multi_event_t n;
        n.note.header = {sizeof(clap_event_note), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_NOTE_OFF,
                         flags};
        n.note.note_id = off.noteId;
        n.note.port_index = 0;
        n.note.channel = off.channel;
        n.note.key = off.pitch;
        n.note.velocity = off.velocity;
        pushInputEvent(n);
        releaseActiveNotes(&n.note);
        break;
      }
      case Vst::Event::kDataEvent:
      {
        if (vstevent.data.type != Vst::DataEvent::DataTypes::kMidiSysEx) break;  // no other types yet

        clap_multi_event_t n;
        n.sysex.header = {sizeof(clap_event_midi_sysex), time, CLAP_CORE_EVENT_SPACE_ID,
                          CLAP_EVENT_MIDI_SYSEX, flags};
        n.sysex.port_index = 0;
        n.sysex.buffer = vstevent.data.bytes;
        n.sysex.size = vstevent.data.size;
        pushInputEvent(n);
        break;
      }
      case Vst::Event::kPolyPressureEvent:
      {
        const auto &pp = vstevent.polyPressure;
        if (_notesAsMidi || !_supportsPolyPressure)
        {
          pushInputMidi(time, flags, 0xA0 | (pp.channel & 0x0F), pp.pitch & 0x7F, to7Bit(pp.pressure));
          break;
        }

        // The event names its key, so it does not depend on the note id. Some hosts
        // leave a 0 there while their notes have none: only pass on an id that belongs
        // to this key.
        bool knownId = false;
        if (pp.noteId != -1)
        {
          for (const auto &note : _activeNotes)
          {
            if (note.matches(pp.noteId, 0, pp.channel, pp.pitch)) knownId = true;
          }
        }

        clap_multi_event_t n;
        n.noteexpression.header = {sizeof(clap_event_note_expression), time, CLAP_CORE_EVENT_SPACE_ID,
                                   CLAP_EVENT_NOTE_EXPRESSION, flags};
        n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_PRESSURE;
        n.noteexpression.note_id = knownId ? pp.noteId : -1;
        n.noteexpression.port_index = 0;
        n.noteexpression.channel = pp.channel;
        n.noteexpression.key = pp.pitch;
        n.noteexpression.value = pp.pressure;
        pushInputEvent(n);
        break;
      }
      case Vst::Event::kNoteExpressionValueEvent:
      {
        const auto &expression = vstevent.noteExpressionValue;
        const auto *note = findActiveNote(expression.noteId);
        if (!note) break;

        clap_multi_event_t n;
        n.noteexpression.header = {sizeof(clap_event_note_expression), time, CLAP_CORE_EVENT_SPACE_ID,
                                   CLAP_EVENT_NOTE_EXPRESSION, flags};
        n.noteexpression.note_id = expression.noteId;
        n.noteexpression.port_index = note->port_index;
        n.noteexpression.channel = note->channel;
        n.noteexpression.key = note->key;
        n.noteexpression.value = expression.value;
        switch (expression.typeId)
        {
          case Vst::NoteExpressionTypeIDs::kVolumeTypeID:
            // VST3: 20 * log(4 * norm), CLAP: 20 * log(x)
            n.noteexpression.value = expression.value * 4.0;
            n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_VOLUME;
            break;
          case Vst::NoteExpressionTypeIDs::kPanTypeID:
            n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_PAN;
            break;
          case Vst::NoteExpressionTypeIDs::kTuningTypeID:
            // VST3 has a 0...1 range; clap has a -120 ... 120 range
            n.noteexpression.value = (expression.value - 0.5) * 2 * 120;
            n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_TUNING;
            break;
          case Vst::NoteExpressionTypeIDs::kVibratoTypeID:
            n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_VIBRATO;
            break;
          case Vst::NoteExpressionTypeIDs::kExpressionTypeID:
            n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_EXPRESSION;
            break;
          case Vst::NoteExpressionTypeIDs::kBrightnessTypeID:
            n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_BRIGHTNESS;
            break;
          default:
            continue;  // with the next event
        }
        pushInputEvent(n);
        break;
      }
      default:
        break;
    }
  }
}

bool ProcessAdapter::enqueueOutputEvent(const clap_event_header_t *event)
{
  // The return value tells the plugin about an overflow only. Events that VST3 cannot
  // carry are dropped, but accepted: pushing them again would not help.

  // the types below are those of the core space, another space has its own
  if (event->space_id != CLAP_CORE_EVENT_SPACE_ID) return true;

  switch (event->type)
  {
    case CLAP_EVENT_NOTE_ON:
    {
      auto nevt = reinterpret_cast<const clap_event_note *>(event);
      if (nevt->channel < 0 || nevt->key < 0) return true;  // wildcards make no sense here

      Steinberg::Vst::Event oe{};
      oe.type = Steinberg::Vst::Event::kNoteOnEvent;
      oe.noteOn.channel = nevt->channel;
      oe.noteOn.pitch = nevt->key;
      // CLAP allows velocity 0, but a host may take it for a note off
      oe.noteOn.velocity = (std::max)(static_cast<float>(nevt->velocity), 1.f / 127.f);
      oe.noteOn.noteId = nevt->note_id;
      if (!sendToHost(oe, *event)) return false;

      trackOutputNote(nevt->note_id, nevt->port_index, nevt->channel, nevt->key);
    }
      return true;
    case CLAP_EVENT_NOTE_OFF:
      return sendNoteOffToHost(*reinterpret_cast<const clap_event_note *>(event));
    case CLAP_EVENT_NOTE_END:
      removeFromActiveNotes((const clap_event_note *)(event));
      return true;
    case CLAP_EVENT_NOTE_CHOKE:
      removeFromActiveNotes((const clap_event_note *)(event));
      return sendNoteOffToHost(*reinterpret_cast<const clap_event_note *>(event));
    case CLAP_EVENT_NOTE_EXPRESSION:
      return sendPressureToHost(*reinterpret_cast<const clap_event_note_expression *>(event));
    case CLAP_EVENT_PARAM_VALUE:
    {
      auto ev = (clap_event_param_value *)event;
      auto param = (Vst3Parameter *)this->parameters->getParameter(ev->param_id & 0x7FFFFFFF);
      if (param)
      {
        auto param_id = param->getInfo().id;

        // if the parameter is marked as being edited in the UI, pass the value
        // to the queue so it can be given to the IComponentHandler
        if (std::find(_gesturedParameters->begin(), _gesturedParameters->end(), param_id) !=
            _gesturedParameters->end())
        {
          if (_automation) _automation->onPerformEdit(ev);
        }

        // it also needs to be communicated to the audio thread,otherwise the parameter jumps back to the original value
        Steinberg::int32 index = 0;
        // addParameterData() does check if there is already a queue and returns it,
        // actually, it should be called getParameterQueue()

        // the vst3 validator from the VST3 SDK does not provide always an object to output parameters, probably other hosts won't to that, too
        // therefore we are cautious.
        if (_vstdata && _vstdata->outputParameterChanges)
        {
          auto list = _vstdata->outputParameterChanges->addParameterData(param_id, index);

          // the implementation of addParameterData() in the SDK always returns a queue, but Cubase 12 (perhaps others, too)
          // sometimes don't return a queue object during the first bunch of process calls. I (df) haven't figured out, why.
          // therefore we have to check if there is an output queue at all
          if (list)
          {
            Steinberg::int32 index2 = 0;
            list->addPoint(ev->header.time, param->asVst3Value(ev->value), index2);
          }
        }
      }
    }

      return true;
      break;
    case CLAP_EVENT_PARAM_MOD:
      return true;
      break;
    case CLAP_EVENT_PARAM_GESTURE_BEGIN:
    {
      auto ev = (clap_event_param_gesture *)event;
      auto param = (Vst3Parameter *)this->parameters->getParameter(ev->param_id & 0x7FFFFFFF);
      if (param)
      {
        _gesturedParameters->push_back(param->getInfo().id);
        if (_automation) _automation->onBeginEdit(param->getInfo().id);
      }
    }
      return true;

      break;
    case CLAP_EVENT_PARAM_GESTURE_END:
    {
      auto ev = (clap_event_param_gesture *)event;
      auto param = (Vst3Parameter *)this->parameters->getParameter(ev->param_id & 0x7FFFFFFF);
      if (param)
      {
        auto n =
            std::remove(_gesturedParameters->begin(), _gesturedParameters->end(), param->getInfo().id);
        if (n != _gesturedParameters->end())
        {
          _gesturedParameters->erase(n, _gesturedParameters->end());
          if (_automation) _automation->onEndEdit(param->getInfo().id);
        }
      }
    }
      return true;
      break;

    case CLAP_EVENT_MIDI:
      return sendMidiToHost(reinterpret_cast<const clap_event_midi *>(event)->data, *event,
                            reinterpret_cast<const clap_event_midi *>(event)->port_index);
    case CLAP_EVENT_MIDI2:
    {
      auto mevt = reinterpret_cast<const clap_event_midi2 *>(event);
      uint8_t data[3] = {0, 0, 0};
      switch (mevt->data[0] >> 28)
      {
        case 0x1:  // system messages and
        case 0x2:  // MIDI 1.0 channel voice have the MIDI 1.0 bytes in them
          data[0] = (mevt->data[0] >> 16) & 0xFF;
          data[1] = (mevt->data[0] >> 8) & 0x7F;
          data[2] = mevt->data[0] & 0x7F;
          break;
        case 0x4:
          if (!ClapWrapper::detail::shared::midi2ChannelVoiceToMidi1(mevt->data, data)) return true;
          break;
        default:
          return true;
      }
      return sendMidiToHost(data, *event, mevt->port_index);
    }
    case CLAP_EVENT_MIDI_SYSEX:
    {
      auto sevt = reinterpret_cast<const clap_event_midi_sysex *>(event);
      if (!sevt->buffer || sevt->size == 0 || !_vstdata || !_vstdata->outputEvents) return true;
      Steinberg::Vst::Event oe{};
      oe.type = Steinberg::Vst::Event::kDataEvent;
      oe.data.type = Steinberg::Vst::DataEvent::kMidiSysEx;
      oe.data.size = sevt->size;
      oe.data.bytes = _sysexOutBuffers[_sysexOutCurrent].acquire(sevt->buffer, sevt->size).data();
      _sysexOutUsed = true;
      return sendToHost(oe, *event);
    }
    default:
      return true;
  }
}

bool ProcessAdapter::sendToHost(Steinberg::Vst::Event &event, const clap_event_header_t &source)
{
  if (!_vstdata || !_vstdata->outputEvents) return true;

  event.busIndex = 0;  // FIXME - multi-out midi still needs work
  const auto last = static_cast<uint32_t>(std::max<int32>(_vstdata->numSamples - 1, 0));
  event.sampleOffset = static_cast<int32>((std::min)(source.time, last));
  event.flags = (source.flags & CLAP_EVENT_IS_LIVE) ? Steinberg::Vst::Event::kIsLive : 0;
  return _vstdata->outputEvents->addEvent(event) == kResultOk;
}

// VST3 has no raw MIDI output: notes become note events, the rest legacy CC events.
bool ProcessAdapter::sendMidiToHost(const uint8_t data[3], const clap_event_header_t &source,
                                    int16_t port)
{
  const uint8_t status = data[0] & 0xF0;
  const int16_t channel = data[0] & 0x0F;
  const uint8_t d1 = data[1] & 0x7F, d2 = data[2] & 0x7F;

  Steinberg::Vst::Event oe{};
  if (status == 0x90 && d2 > 0)
  {
    oe.type = Steinberg::Vst::Event::kNoteOnEvent;
    oe.noteOn.channel = channel;
    oe.noteOn.pitch = d1;
    oe.noteOn.velocity = d2 / 127.f;
    oe.noteOn.noteId = -1;
  }
  else if (status == 0x80 || status == 0x90)
  {
    oe.type = Steinberg::Vst::Event::kNoteOffEvent;
    oe.noteOff.channel = channel;
    oe.noteOff.pitch = d1;
    oe.noteOff.velocity = status == 0x80 ? d2 / 127.f : 0.f;
    oe.noteOff.noteId = -1;
  }
  else
  {
    oe.type = Steinberg::Vst::Event::kLegacyMIDICCOutEvent;
    oe.midiCCOut.channel = static_cast<Steinberg::int8>(channel);
    switch (status)
    {
      case 0xB0:
        oe.midiCCOut.controlNumber = d1;
        oe.midiCCOut.value = d2;
        break;
      case 0xC0:
        oe.midiCCOut.controlNumber = Steinberg::Vst::kCtrlProgramChange;
        oe.midiCCOut.value = d1;
        break;
      case 0xD0:
        oe.midiCCOut.controlNumber = Steinberg::Vst::kAfterTouch;
        oe.midiCCOut.value = d1;
        break;
      case 0xE0:  // value is the LSB, value2 the MSB
        oe.midiCCOut.controlNumber = Steinberg::Vst::kPitchBend;
        oe.midiCCOut.value = d1;
        oe.midiCCOut.value2 = d2;
        break;
      case 0xA0:
        oe.midiCCOut.controlNumber = Steinberg::Vst::kCtrlPolyPressure;
        oe.midiCCOut.value = d1;
        oe.midiCCOut.value2 = d2;
        break;
      default:
        // of the system messages, only the MTC quarter frame is passed on
        if (data[0] != 0xF1) return true;
        oe.midiCCOut.channel = 0;
        oe.midiCCOut.controlNumber = Steinberg::Vst::kCtrlQuarterFrame;
        oe.midiCCOut.value = d1;
        break;
    }
  }
  if (!sendToHost(oe, source)) return false;

  if (oe.type == Steinberg::Vst::Event::kNoteOnEvent)
  {
    trackOutputNote(-1, port, channel, d1);
  }
  else if (oe.type == Steinberg::Vst::Event::kNoteOffEvent)
  {
    _outputNotes.erase(std::remove_if(_outputNotes.begin(), _outputNotes.end(), [&](const ActiveNote &n)
                                      { return n.matches(-1, port, channel, d1); }),
                       _outputNotes.end());
  }
  return true;
}

// Remembers a note the host got, for wildcards and chokes. Bounded, so that a plugin
// that never ends its notes does not make this allocate.
void ProcessAdapter::trackOutputNote(int32_t noteId, int16_t port, int16_t channel, int16_t key)
{
  if (!_vstdata || !_vstdata->outputEvents) return;
  for (const auto &n : _outputNotes)
  {
    if (n.note_id == noteId && n.port_index == port && n.channel == channel && n.key == key) return;
  }
  if (_outputNotes.size() < _outputNotes.capacity())
    _outputNotes.push_back(ActiveNote{true, false, noteId, port, channel, key, 0});
}

// A note off, or a choke, which VST3 does not have. Ends every note it matches, so that
// a wildcard reaches the host as the notes it stands for.
bool ProcessAdapter::sendNoteOffToHost(const clap_event_note &note)
{
  // nothing reaches the host in this block, so the notes are still to be ended
  if (!_vstdata || !_vstdata->outputEvents) return true;

  const bool choke = note.header.type == CLAP_EVENT_NOTE_CHOKE;

  Steinberg::Vst::Event oe{};
  oe.type = Steinberg::Vst::Event::kNoteOffEvent;
  oe.noteOff.velocity = choke ? 0.f : static_cast<float>(note.velocity);

  bool found = false;
  for (auto it = _outputNotes.begin(); it != _outputNotes.end();)
  {
    if (!it->matches(note.note_id, note.port_index, note.channel, note.key))
    {
      ++it;
      continue;
    }
    found = true;
    oe.noteOff.channel = it->channel;
    oe.noteOff.pitch = it->key;
    oe.noteOff.noteId = it->note_id;
    // what was refused stays in the list, the plugin can try again
    if (!sendToHost(oe, note.header)) return false;
    it = _outputNotes.erase(it);
  }

  // not one of ours, but it names a note: the host may know it
  if (!found && note.channel >= 0 && note.key >= 0)
  {
    oe.noteOff.channel = note.channel;
    oe.noteOff.pitch = note.key;
    oe.noteOff.noteId = note.note_id;
    return sendToHost(oe, note.header);
  }
  return true;
}

// Pressure is the one note expression a VST3 plugin can send as an event of its own.
bool ProcessAdapter::sendPressureToHost(const clap_event_note_expression &expression)
{
  if (expression.expression_id != CLAP_NOTE_EXPRESSION_PRESSURE) return true;

  auto channel = expression.channel;
  auto key = expression.key;
  if (expression.note_id != -1 && (channel < 0 || key < 0))
  {
    for (const auto &note : _outputNotes)
    {
      if (note.matches(expression.note_id, expression.port_index, channel, key))
      {
        channel = note.channel;
        key = note.key;
        break;
      }
    }
  }
  if (channel < 0) return true;
  if (key < 0)
  {
    const uint8_t data[3] = {static_cast<uint8_t>(0xD0 | (channel & 0x0F)), to7Bit(expression.value), 0};
    return sendMidiToHost(data, expression.header, expression.port_index);
  }

  Steinberg::Vst::Event oe{};
  oe.type = Steinberg::Vst::Event::kPolyPressureEvent;
  oe.polyPressure.channel = channel;
  oe.polyPressure.pitch = key;
  oe.polyPressure.pressure = static_cast<float>(std::clamp(expression.value, 0.0, 1.0));
  oe.polyPressure.noteId = expression.note_id;
  return sendToHost(oe, expression.header);
}

const ProcessAdapter::ActiveNote *ProcessAdapter::findActiveNote(int32_t noteId) const
{
  const ActiveNote *latest = nullptr;
  for (const auto &i : _activeNotes)
  {
    if (i.used && i.note_id == noteId && (!latest || i.order > latest->order)) latest = &i;
  }
  return latest;
}

// A plugin may never send NOTE_END. So a note takes the slot of an earlier one with the
// same identity, then a free one, and once the reserved ones are used up that of the
// note that was released first. The list only grows for notes that are really held.
void ProcessAdapter::addToActiveNotes(const clap_event_note *note)
{
  ActiveNote *slot = nullptr;
  ActiveNote *unused = nullptr;
  ActiveNote *oldestReleased = nullptr;
  for (auto &i : _activeNotes)
  {
    if (!i.used)
    {
      unused = &i;
    }
    else if (i.note_id == note->note_id &&
             (i.note_id != -1 || (i.channel == note->channel && i.key == note->key)))
    {
      slot = &i;
      break;
    }
    else if (i.released && (!oldestReleased || i.order < oldestReleased->order))
    {
      oldestReleased = &i;
    }
  }
  if (!slot) slot = unused;
  if (!slot && _activeNotes.size() == _activeNotes.capacity()) slot = oldestReleased;

  const ActiveNote entry{true,          false,     note->note_id,     note->port_index,
                         note->channel, note->key, ++_activeNoteOrder};
  if (slot)
    *slot = entry;
  else
    _activeNotes.push_back(entry);
}

void ProcessAdapter::releaseActiveNotes(const clap_event_note *note)
{
  for (auto &i : _activeNotes)
  {
    if (i.matches(note->note_id, note->port_index, note->channel, note->key)) i.released = true;
  }
}

void ProcessAdapter::removeFromActiveNotes(const clap_event_note *note)
{
  const auto matches = [&](const ActiveNote &i)
  { return i.matches(note->note_id, note->port_index, note->channel, note->key); };

  // A NOTE_END without an id may come from the tail of a released note while the same
  // key is held again. The released note is the one that ended then.
  const bool releasedOnly = note->header.type == CLAP_EVENT_NOTE_END && note->note_id == -1 &&
                            std::any_of(_activeNotes.begin(), _activeNotes.end(),
                                        [&](const ActiveNote &i) { return i.released && matches(i); });
  for (auto &i : _activeNotes)
  {
    if (matches(i) && (i.released || !releasedOnly)) i.used = false;
  }
}

}  // namespace Clap
