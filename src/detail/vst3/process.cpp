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

void ProcessAdapter::setupProcessing(const clap_plugin_t *plugin, const clap_plugin_params_t *ext_params,
                                     Vst::BusList &audioinputs, Vst::BusList &audiooutputs,
                                     uint32_t numSamples, size_t /*numEventInputs*/,
                                     size_t /*numEventOutputs*/,
                                     Steinberg::Vst::ParameterContainer &params,
                                     Steinberg::Vst::IComponentHandler *componenthandler,
                                     IAutomation *automation, std::vector<clap_id> &gesturedParameters,
                                     bool enablePolyPressure, bool supportsTuningNoteExpression)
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
  _sysexOutBuffers.prepare(16);

  _supportsPolyPressure = enablePolyPressure;
  _supportsTuningNoteExpression = supportsTuningNoteExpression;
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
  _sysexOutBuffers.reset();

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
      if ((_vstdata->processContext->state & Vst::ProcessContext::kTempoValid) && _transport.tempo > 0)
      {
        // VST3 gives the cycle in quarter notes only; derive seconds at the current tempo
        if ((_vstdata->processContext->state & Vst::ProcessContext::kProjectTimeMusicValid))
        {
          // anchor on the playhead, so the seconds are exact at the playhead and consistent with
          // song_pos_seconds even under a tempo map
          const double song_pos_secs =
              _vstdata->processContext->projectTimeSamples / _vstdata->processContext->sampleRate;
          _transport.loop_start_seconds = doubleToSecTime(
              song_pos_secs +
              (_vstdata->processContext->cycleStartMusic - _vstdata->processContext->projectTimeMusic) * 60.0 /
                  _transport.tempo);
          _transport.loop_end_seconds = doubleToSecTime(
              song_pos_secs +
              (_vstdata->processContext->cycleEndMusic - _vstdata->processContext->projectTimeMusic) * 60.0 /
                  _transport.tempo);
        }
        else
        {
          // no music position to anchor on: assumes a constant tempo from position 0
          _transport.loop_start_seconds =
              doubleToSecTime(_vstdata->processContext->cycleStartMusic * 60.0 / _transport.tempo);
          _transport.loop_end_seconds =
              doubleToSecTime(_vstdata->processContext->cycleEndMusic * 60.0 / _transport.tempo);
        }
      }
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
          auto nums = k->getPointCount();

          Vst::ParamValue value;
          int32 offset;
          if (k->getPoint(nums - 1, offset, value) == kResultOk)
          {
            // create MIDI event
            clap_multi_event_t n;
            n.param.header.type = CLAP_EVENT_MIDI;
            n.param.header.flags = 0;
            n.param.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            n.param.header.time = offset;
            n.param.header.size = sizeof(clap_event_midi_t);
            n.midi.port_index = 0;

            switch (param->controller)
            {
              case Vst::ControllerNumbers::kAfterTouch:
                n.midi.data[0] = 0xD0 | param->channel;
                n.midi.data[1] = param->asClapValue(value);
                n.midi.data[2] = 0;
                break;
              case Vst::ControllerNumbers::kPitchBend:
              {
                auto val = (uint16_t)param->asClapValue(value);
                n.midi.data[0] = 0xE0 | param->channel;  // $Ec
                n.midi.data[1] = (val & 0x7F);           // LSB
                n.midi.data[2] = (val >> 7) & 0x7F;      // MSB
              }
              break;
              case Vst::ControllerNumbers::kCtrlProgramChange:
              {
                auto val = (uint16_t)param->asClapValue(value);
                n.midi.data[0] = 0xC0 | param->channel;  // $Cc
                n.midi.data[1] = (val & 0x7F);           // only one byte
                n.midi.data[2] = 0;
              }
              break;
              default:
                n.midi.data[0] = 0xB0 | param->channel;
                n.midi.data[1] = param->controller;
                n.midi.data[2] = param->asClapValue(value);
                break;
            }

            _eventindices.push_back(_events.size());
            _events.push_back(n);
          }
        }
        else
        {
          auto nums = k->getPointCount();

          Vst::ParamValue value;
          int32 offset;
          if (k->getPoint(nums - 1, offset, value) == kResultOk)
          {
            clap_multi_event_t n;
            n.param.header.type = CLAP_EVENT_PARAM_VALUE;
            n.param.header.flags = 0;
            n.param.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            n.param.header.time = offset;
            n.param.header.size = sizeof(clap_event_param_value);
            n.param.param_id = param->id;
            n.param.cookie = param->cookie;

            // nothing note specific
            n.param.note_id = -1;  // always global
            n.param.port_index = -1;
            n.param.channel = -1;
            n.param.key = -1;

            n.param.value = param->asClapValue(value);
            _eventindices.push_back(_events.size());
            _events.push_back(n);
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

void ProcessAdapter::processInputEvents(Steinberg::Vst::IEventList *eventlist)
{
  if (eventlist)
  {
    Vst::Event vstevent;
    auto numev = eventlist->getEventCount();
    for (decltype(numev) i = 0; i < numev; ++i)
    {
      if (eventlist->getEvent(i, vstevent) == kResultOk)
      {
        if (vstevent.type == Vst::Event::kNoteOnEvent)
        {
          clap_multi_event_t n;
          n.note.header.type = CLAP_EVENT_NOTE_ON;
          n.note.header.flags = (vstevent.flags & Vst::Event::kIsLive) ? CLAP_EVENT_IS_LIVE : 0;
          n.note.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
          n.note.header.time = vstevent.sampleOffset;
          n.note.header.size = sizeof(clap_event_note);
          n.note.channel = vstevent.noteOn.channel;
          n.note.note_id = vstevent.noteOn.noteId;
          n.note.port_index = 0;
          n.note.velocity = vstevent.noteOn.velocity;
          n.note.key = vstevent.noteOn.pitch;
          _eventindices.push_back(_events.size());
          _events.push_back(n);
          addToActiveNotes(&n.note);

          // CLAP doesn't support note-on retuning but does support note expressions so
          // convert but only if your target clap supports note expressions
          if (_supportsTuningNoteExpression && vstevent.noteOn.tuning != 0)
          {
            clap_multi_event_t n;
            n.noteexpression.header.type = CLAP_EVENT_NOTE_EXPRESSION;
            n.noteexpression.header.flags =
                (vstevent.flags & Vst::Event::kIsLive) ? CLAP_EVENT_IS_LIVE : 0;
            n.noteexpression.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            n.noteexpression.header.time = vstevent.sampleOffset;
            n.noteexpression.header.size = sizeof(clap_event_note_expression);
            n.noteexpression.note_id = vstevent.noteExpressionValue.noteId;
            n.noteexpression.port_index = 0;
            n.noteexpression.key = vstevent.noteOn.pitch;
            n.noteexpression.channel = vstevent.noteOn.channel;
            n.noteexpression.note_id = vstevent.noteOn.noteId;
            n.noteexpression.value = vstevent.noteExpressionValue.value;

            // VST3 Tuning is float in cents. We are in semitones. So
            n.noteexpression.value = vstevent.noteOn.tuning * 0.01;
            n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_TUNING;
            _eventindices.push_back(_events.size());
            _events.push_back(n);
          }
        }
        if (vstevent.type == Vst::Event::kNoteOffEvent)
        {
          clap_multi_event_t n;
          n.note.header.type = CLAP_EVENT_NOTE_OFF;
          n.note.header.flags = (vstevent.flags & Vst::Event::kIsLive) ? CLAP_EVENT_IS_LIVE : 0;
          n.note.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
          n.note.header.time = vstevent.sampleOffset;
          n.note.header.size = sizeof(clap_event_note);
          n.note.channel = vstevent.noteOff.channel;
          n.note.note_id = vstevent.noteOff.noteId;
          n.note.port_index = 0;
          n.note.velocity = vstevent.noteOff.velocity;
          n.note.key = vstevent.noteOff.pitch;
          _eventindices.push_back(_events.size());
          _events.push_back(n);
        }
        if (vstevent.type == Vst::Event::kDataEvent)
        {
          clap_multi_event_t n;
          if (vstevent.data.type == Vst::DataEvent::DataTypes::kMidiSysEx)
          {
            n.sysex.buffer = vstevent.data.bytes;
            n.sysex.size = vstevent.data.size;
            n.sysex.port_index = 0;
            n.sysex.header.type = CLAP_EVENT_MIDI_SYSEX;
            n.sysex.header.flags = vstevent.flags & Vst::Event::kIsLive ? CLAP_EVENT_IS_LIVE : 0;
            n.sysex.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            n.sysex.header.time = vstevent.sampleOffset;
            n.sysex.header.size = sizeof(n.sysex);
            _eventindices.push_back(_events.size());
            _events.push_back(n);
          }
          else
          {
            // there are no other event types yet
          }
        }
        if (_supportsPolyPressure && vstevent.type == Vst::Event::kPolyPressureEvent)
        {
          clap_multi_event_t n;
          n.noteexpression.header.type = CLAP_EVENT_NOTE_EXPRESSION;
          n.noteexpression.header.flags =
              (vstevent.flags & Vst::Event::kIsLive) ? CLAP_EVENT_IS_LIVE : 0;
          n.noteexpression.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
          n.noteexpression.header.time = vstevent.sampleOffset;
          n.noteexpression.header.size = sizeof(clap_event_note_expression);
          n.noteexpression.note_id = vstevent.polyPressure.noteId;
          for (auto &i : _activeNotes)
          {
            if (i.used && i.note_id == vstevent.polyPressure.noteId)
            {
              n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_PRESSURE;
              n.noteexpression.port_index = i.port_index;
              n.noteexpression.key = i.key;  // should be the same as vstevent.polyPressure.pitch
              n.noteexpression.channel = i.channel;
              n.noteexpression.value = vstevent.polyPressure.pressure;
            }
          }
          _eventindices.push_back(_events.size());
          _events.push_back(n);
        }
        else if (vstevent.type == Vst::Event::kPolyPressureEvent)
        {
          // Convert into midi1 polyphonic aftertouch event
          clap_multi_event n;
          n.param.header.type = CLAP_EVENT_MIDI;
          n.param.header.flags = 0;
          n.param.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
          n.param.header.time = vstevent.sampleOffset;
          n.param.header.size = sizeof(clap_event_midi_t);
          n.midi.port_index = 0;
          n.midi.data[0] = 0xA0 + vstevent.polyPressure.channel;
          int key{-1};
          for (auto &i : _activeNotes)
          {
            if (i.used && i.note_id == vstevent.polyPressure.noteId)
            {
              key = i.key;
              break;
            }
          }
          if (key >= 0)
          {
            n.midi.data[1] = key;
            n.midi.data[2] = vstevent.polyPressure.pressure * 127.0;

            _eventindices.push_back(_events.size());
            _events.push_back(n);
          }
        }
        if (vstevent.type == Vst::Event::kNoteExpressionValueEvent)
        {
          clap_multi_event_t n;
          n.noteexpression.header.type = CLAP_EVENT_NOTE_EXPRESSION;
          n.noteexpression.header.flags =
              (vstevent.flags & Vst::Event::kIsLive) ? CLAP_EVENT_IS_LIVE : 0;
          n.noteexpression.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
          n.noteexpression.header.time = vstevent.sampleOffset;
          n.noteexpression.header.size = sizeof(clap_event_note_expression);
          n.noteexpression.note_id = vstevent.noteExpressionValue.noteId;
          for (auto &i : _activeNotes)
          {
            if (i.used && i.note_id == vstevent.noteExpressionValue.noteId)
            {
              n.noteexpression.port_index = i.port_index;
              n.noteexpression.key = i.key;
              n.noteexpression.channel = i.channel;
              n.noteexpression.value = vstevent.noteExpressionValue.value;
              switch (vstevent.noteExpressionValue.typeId)
              {
                case Vst::NoteExpressionTypeIDs::kVolumeTypeID:
                  n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_VOLUME;
                  break;
                case Vst::NoteExpressionTypeIDs::kPanTypeID:
                  n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_PAN;
                  break;
                case Vst::NoteExpressionTypeIDs::kTuningTypeID:
                  // VST3 has a 0...1 range; clap has a -120 ... 120 range
                  n.noteexpression.value = (n.noteexpression.value - 0.5) * 2 * 120;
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
                  continue;
              }
              _eventindices.push_back(_events.size());
              _events.push_back(n);
            }
          }
        }
      }
    }
  }
}

bool ProcessAdapter::enqueueOutputEvent(const clap_event_header_t *event)
{
  switch (event->type)
  {
    case CLAP_EVENT_NOTE_ON:
    {
      auto nevt = reinterpret_cast<const clap_event_note *>(event);

      Steinberg::Vst::Event oe{};
      oe.type = Steinberg::Vst::Event::kNoteOnEvent;
      oe.noteOn.channel = nevt->channel;
      oe.noteOn.pitch = nevt->key;
      oe.noteOn.velocity = nevt->velocity;
      oe.noteOn.length = 0;
      oe.noteOn.tuning = 0.0f;
      oe.noteOn.noteId = nevt->note_id;
      oe.busIndex = 0;  // FIXME - multi-out midi still needs work
      oe.sampleOffset = nevt->header.time;

      if (_vstdata && _vstdata->outputEvents) _vstdata->outputEvents->addEvent(oe);
    }
      return true;
    case CLAP_EVENT_NOTE_OFF:
    {
      auto nevt = reinterpret_cast<const clap_event_note *>(event);

      Steinberg::Vst::Event oe{};
      oe.type = Steinberg::Vst::Event::kNoteOffEvent;
      oe.noteOff.channel = nevt->channel;
      oe.noteOff.pitch = nevt->key;
      oe.noteOff.velocity = nevt->velocity;
      oe.noteOn.length = 0;
      oe.noteOff.tuning = 0.0f;
      oe.noteOff.noteId = nevt->note_id;
      oe.busIndex = 0;  // FIXME - multi-out midi still needs work
      oe.sampleOffset = nevt->header.time;

      if (_vstdata && _vstdata->outputEvents) _vstdata->outputEvents->addEvent(oe);
    }
      return true;
    case CLAP_EVENT_NOTE_END:
    case CLAP_EVENT_NOTE_CHOKE:
      removeFromActiveNotes((const clap_event_note *)(event));
      return true;
      break;
    case CLAP_EVENT_NOTE_EXPRESSION:
      return true;
      break;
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
    {
      // VST3 has no raw MIDI output: notes become note events, the rest legacy CC events.
      auto mevt = reinterpret_cast<const clap_event_midi *>(event);
      const uint8_t status = mevt->data[0] & 0xF0;
      const int16_t channel = mevt->data[0] & 0x0F;
      const uint8_t d1 = mevt->data[1] & 0x7F, d2 = mevt->data[2] & 0x7F;

      Steinberg::Vst::Event oe{};
      oe.busIndex = 0;
      oe.sampleOffset = mevt->header.time;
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
          default:  // system messages have no VST3 equivalent
            return true;
        }
      }
      if (_vstdata && _vstdata->outputEvents) _vstdata->outputEvents->addEvent(oe);
    }
      return true;
    case CLAP_EVENT_MIDI_SYSEX:
    {
      auto sevt = reinterpret_cast<const clap_event_midi_sysex *>(event);
      if (!sevt->buffer || sevt->size == 0 || !_vstdata || !_vstdata->outputEvents) return true;
      Steinberg::Vst::Event oe{};
      oe.busIndex = 0;
      oe.sampleOffset = sevt->header.time;
      oe.type = Steinberg::Vst::Event::kDataEvent;
      oe.data.type = Steinberg::Vst::DataEvent::kMidiSysEx;
      oe.data.size = sevt->size;
      oe.data.bytes = _sysexOutBuffers.acquire(sevt->buffer, sevt->size).data();
      _vstdata->outputEvents->addEvent(oe);
    }
      return true;
    case CLAP_EVENT_MIDI2:
      return true;
      break;
    default:
      break;
  }
  return false;
}

void ProcessAdapter::addToActiveNotes(const clap_event_note *note)
{
  for (auto &i : _activeNotes)
  {
    if (!i.used)
    {
      i.note_id = note->note_id;
      i.port_index = note->port_index;
      i.channel = note->channel;
      i.key = note->key;
      i.used = true;
      return;
    }
  }
  _activeNotes.emplace_back(ActiveNote{true, note->note_id, note->port_index, note->channel, note->key});
}

void ProcessAdapter::removeFromActiveNotes(const clap_event_note *note)
{
  for (auto &i : _activeNotes)
  {
    if (i.used && i.port_index == note->port_index && i.channel == note->channel &&
        i.note_id == note->note_id)
    {
      i.used = false;
    }
  }
}

}  // namespace Clap
