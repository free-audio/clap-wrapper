// wrapper does also include process.h

#include "wrapper.h"

#include "AAX_IController.h"
#include "AAX_MIDIUtilities.h"

#include "../shared/midi_translation.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
// MIDI 1.0 channel-voice message length from the status byte: program change
// (0xC0) and channel pressure (0xD0) are 2 bytes, everything else 3.
uint32_t midi1CVLength(uint8_t status)
{
  const uint8_t hi = status & 0xF0;
  return (hi == 0xC0 || hi == 0xD0) ? 2 : 3;
}

// MIDI 1.0 system common and real-time message length from the status byte, 0 for the
// undefined ones and for SysEx, which comes as a message of its own.
uint32_t midi1SystemLength(uint8_t status)
{
  switch (status)
  {
    case 0xF2:  // song position pointer
      return 3;
    case 0xF1:  // MTC quarter frame
    case 0xF3:  // song select
      return 2;
    case 0xF6:  // tune request
    case 0xF8:  // timing clock
    case 0xFA:  // start
    case 0xFB:  // continue
    case 0xFC:  // stop
    case 0xFE:  // active sensing
    case 0xFF:  // system reset
      return 1;
    default:
      return 0;
  }
}

// Pro Tools only routes a fixed set of channel-voice messages out of a plug-in
// (per AAX_IMIDINode::PostMIDIPacket docs): note on/off, poly & channel pressure,
// pitch bend, program change, and bank-select (controller #0). Everything else
// (other CCs, system messages, realtime) is dropped before it reaches the node.
bool proToolsAcceptsMidi1(uint8_t status, uint8_t data1)
{
  switch (status & 0xF0)
  {
    case 0x80:  // note off
    case 0x90:  // note on
    case 0xA0:  // poly key pressure
    case 0xC0:  // program change (no bank)
    case 0xD0:  // channel pressure
    case 0xE0:  // pitch bend
      return true;
    case 0xB0:  // control change: PT only accepts bank select (CC #0)
      return data1 == 0;
    default:
      return false;
  }
}
}  // namespace

void AAX_CALLBACK AAXWrapper_AlgorithmProcessProc(
    SAAX_Wrapper_AlgorithmicContext *const inInstancesBegin[], const void *inInstancesEnd)
{
  // processing instances
  SAAX_Wrapper_AlgorithmicContext *AAX_RESTRICT instance = inInstancesBegin[0];
  for (SAAX_Wrapper_AlgorithmicContext *const *walk = inInstancesBegin; walk < inInstancesEnd; ++walk)
  {
    instance = *walk;
    SAAX_Wrapper_PrivateData *data = instance->mPrivateData;
    auto *plug = data->wrapper;

    plug->process(instance);  // passes the context to the plugin which passes it to the ProcessAdapter
  }
}

void ClapAsAAX::process(SAAX_Wrapper_AlgorithmicContext *context)
{
  // Taken for the silent path too: a restart replaces the adapter and changes
  // the processing state under this lock while Pro Tools goes on rendering.
  ClapWrapper::detail::shared::SpinLockGuard guard(_processOrFlushLock);

  if (!_processAdapter) return;

  // CLAP forbids process() on a plugin that is not processing, which is where a
  // start_processing() that returned false leaves this wrapper. Pro Tools does
  // not clear the algorithm's output buffers between renders, so hand it silence
  // rather than whatever they happened to hold. The flush request stays pending:
  // no render is going to carry those events, so onIdle() still owes them.
  // the samples of every render pass, rendered or silenced, so that a plugin can tell how
  // long it did not process
  const int64_t frames = context->mNumSamples ? *context->mNumSamples : 0;
  if (!_processing)
  {
    _processAdapter->silenceOutputs(context);
    _steadyTime += frames;
    return;
  }

  // this render delivers whatever a flush would have
  _flushRequested.store(false);

  // process
  _processAdapter->process(context, _steadyTime);
  _steadyTime += frames;
}

void AAXProcessAdapter::silenceOutputs(SAAX_Wrapper_AlgorithmicContext *context)
{
  if (!context->mAudioOutputs || !context->mNumSamples) return;
  const size_t bytes = sizeof(float) * (size_t)*(context->mNumSamples);

  // Every channel of the output stem, and no more: that is all the host's
  // array holds, whatever ports the plugin has. A pure-MIDI CLAP has no ports
  // at all but still sits on a placeholder stem.
  const uint32_t channels = std::max<uint32_t>(_hostOutChannels, _placeholderOutChannels);
  for (uint32_t c = 0; c < channels; ++c)
  {
    if (context->mAudioOutputs[c]) memset(context->mAudioOutputs[c], 0, bytes);
  }
}

inline clap_beattime doubleToBeatTime(double t)
{
  return std::round(t * CLAP_BEATTIME_FACTOR);
}

inline clap_sectime doubleToSecTime(double t)
{
  return std::round(t * CLAP_SECTIME_FACTOR);
}

AAXProcessAdapter::~AAXProcessAdapter()
{
  delete[] _input_ports;
  delete[] _output_ports;
}

void AAXProcessAdapter::setupProcessing(
    const clap_plugin_t *plugin, double samplerate, const clap_plugin_params_t *ext_param,
    const clap_plugin_audio_ports *ext_audio, Clap::IAutomation *automation,
    std::vector<clap_id> &gesturedparameters, ParamChangeQueue &inqueue, const MidiSetup &midi,
    uint32_t placeholderInChannels, uint32_t placeholderOutChannels, const AAX_IController *controller)
{
  _plugin = plugin;
  _ext_param = ext_param;
  _automation = automation;
  _inqueue = &inqueue;
  _gesturedparameters = &gesturedparameters;

  _midi = midi;

  _placeholderInChannels = placeholderInChannels;
  _placeholderOutChannels = placeholderOutChannels;

  // other needed references like buffers, MIDINodes etc. are passed
  // via the SAAX_Wrapper_AlgorithmicContext to the process function
  // prepare the proc member

  // setup common transport. Set everything to zero and initialize header
  memset(&_transport, 0, sizeof(_transport));
  _transport.header = {
      sizeof(clap_event_transport_t), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_TRANSPORT,
      0  // flags
  };
  // what a plugin finds until the host tells otherwise
  _transport.tempo = 120;
  _transport.tsig_num = 4;
  _transport.tsig_denom = 4;

  // setting up event communication structures
  _in_events = {this, input_events_size, input_events_get};

  _out_events = {this, output_events_try_push};

  // a plugin without the audio-ports extension has no audio ports
  uint32_t numinputs = ext_audio ? ext_audio->count(_plugin, true) : 0;
  uint32_t numoutputs = ext_audio ? ext_audio->count(_plugin, false) : 0;

  LOGDETAIL(fmt::format("setting up audio for '{}' with {} inputs and {} outputs", _plugin->desc->name,
                        numinputs, numoutputs));

  // TODO: adapt to number of ports
  _input_ports = nullptr;
  if (numinputs > 0)
  {
    _input_ports = new clap_audio_buffer_t[numinputs];  // for each input bus
  }
  _output_ports = nullptr;
  if (numoutputs > 0)
  {
    _output_ports = new clap_audio_buffer_t[numoutputs];  // for each output bus
  }

  for (uint32_t i = 0; i < numinputs; ++i)
  {
    clap_audio_port_info_t info;
    if (ext_audio->get(_plugin, i, true, &info))
    {
      _input_ports[i] = {nullptr, nullptr, info.channel_count, 0, 0};
      LOGDETAIL(fmt::format("    IN port {} with {} channels", i, info.channel_count));
    }
    else
    {
      LOGDETAIL(fmt::format("input port info for port {} can not be requested", i));
      _input_ports[i] = {nullptr, nullptr, 0, 0, 0};
    }
  }
  for (uint32_t i = 0; i < numoutputs; ++i)
  {
    clap_audio_port_info_t info;
    if (ext_audio->get(_plugin, i, false, &info))
    {
      _output_ports[i] = {nullptr, nullptr, info.channel_count, 0, 0};
      LOGDETAIL(fmt::format("    OUT port {} with {} channels", i, info.channel_count));
    }
    else
    {
      LOGDETAIL(fmt::format("input port info for port {} can not be requested", i));
      _output_ports[i] = {nullptr, nullptr, 0, 0, 0};
    }
  }

  // The host's channels go to the main ports only, at most as many as its
  // stems have: the component declares no side-chain or aux stems, so the
  // host's arrays end there.
  AAX_EStemFormat stemIn = AAX_eStemFormat_None, stemOut = AAX_eStemFormat_None;
  if (controller)
  {
    controller->GetInputStemFormat(&stemIn);
    controller->GetOutputStemFormat(&stemOut);
  }
  const uint32_t hostInChannels = AAX_STEM_FORMAT_CHANNEL_COUNT(stemIn);
  _hostOutChannels = AAX_STEM_FORMAT_CHANNEL_COUNT(stemOut);
  _mappedInChannels =
      numinputs > 0 ? std::min<uint32_t>(_input_ports[0].channel_count, hostInChannels) : 0;
  _mappedOutChannels =
      numoutputs > 0 ? std::min<uint32_t>(_output_ports[0].channel_count, _hostOutChannels) : 0;

  uint32_t totalIn = 0, totalOut = 0;
  for (uint32_t i = 0; i < numinputs; ++i) totalIn += _input_ports[i].channel_count;
  for (uint32_t i = 0; i < numoutputs; ++i) totalOut += _output_ports[i].channel_count;

  // every other channel gets a buffer of its own, so a plugin writing into one
  // cannot leak into another
  const size_t block = gAAXMaxBlockSizeInSamples;
  _silentInputs.assign((totalIn - _mappedInChannels) * block, 0.f);
  _scratchOutputs.assign((totalOut - _mappedOutChannels) * block, 0.f);
  _inputChannels.assign(totalIn, nullptr);
  _outputChannels.assign(totalOut, nullptr);
  for (uint32_t c = _mappedInChannels; c < totalIn; ++c)
  {
    _inputChannels[c] = _silentInputs.data() + (c - _mappedInChannels) * block;
  }
  for (uint32_t c = _mappedOutChannels; c < totalOut; ++c)
  {
    _outputChannels[c] = _scratchOutputs.data() + (c - _mappedOutChannels) * block;
  }

  uint32_t offset = 0;
  for (uint32_t i = 0; i < numinputs; ++i)
  {
    _input_ports[i].data32 = _inputChannels.data() + offset;
    offset += _input_ports[i].channel_count;
  }
  offset = 0;
  for (uint32_t i = 0; i < numoutputs; ++i)
  {
    _output_ports[i].data32 = _outputChannels.data() + offset;
    offset += _output_ports[i].channel_count;
  }

  // setup process structure
  _proc.steady_time = 0;  // every render sets it
  _proc.frames_count =
      gAAXMaxBlockSizeInSamples;           // AAX usually uses 1024, may update during the process call
  _proc.transport = &_transport;           // point to transport field (updated during process call)
  _proc.audio_inputs_count = numinputs;    // TODO: update configuration accordingly
  _proc.audio_outputs_count = numoutputs;  // TODO: update configuration accordingly
  _proc.audio_inputs = _input_ports;
  _proc.audio_outputs = _output_ports;
  _proc.in_events = &_in_events;
  _proc.out_events = &_out_events;

  _samplerate = samplerate;

  // A render hands over the host's queued parameter changes and its MIDI. The
  // queue is sized from the parameter count (four changes each, rounded up to
  // a power of two), so twice that covers it; changes beyond what is reserved
  // wait for the next render. process() and flush() never allocate.
  _maxParamEvents = ext_param ? (size_t)ext_param->count(plugin) * 8 : 0;
  _maxEvents = _maxParamEvents + kMaxMidiEvents;
  _events.reserve(_maxEvents);
  _eventindices.reserve(_maxEvents);

  _sysexIn.assign(kMaxSysExSize, 0);
  _sysexPool.assign(kSysExPoolSize, 0);
  _sysexInSize = 0;
  _sysexInActive = false;
}

void AAXProcessAdapter::process(SAAX_Wrapper_AlgorithmicContext *context, int64_t steadyTime)
{
  _proc.steady_time = steadyTime;

  // transport
  auto aax_transport = context->mTransportNode ? context->mTransportNode->GetTransport() : nullptr;

  // capture the MIDI output node for this cycle. enqueueOutputEvent() posts to
  // it directly while the plugin is inside _plugin->process() (the CLAP event
  // buffers are only guaranteed valid during that call). Reset afterwards.
  // Without a registered node the field holds placeholder private data.
  _outputNode = _midi.outputNode ? context->mOutputNode : nullptr;

  // this clears the vectors (which do not resize to smaller)
  this->_events.clear();
  this->_eventindices.clear();

  // the SysEx of the last render has been delivered; a message still being
  // put together started before this render
  _sysexPoolUsed = 0;
  _sysexInTime = 0;

  // check transport: built anew every render, flagging only what the host answered
  _transport.flags = 0;
  _transport.song_pos_beats = 0;
  _transport.song_pos_seconds = 0;
  _transport.loop_start_beats = 0;
  _transport.loop_end_beats = 0;
  _transport.loop_start_seconds = 0;
  _transport.loop_end_seconds = 0;
  _transport.bar_start = 0;
  _transport.bar_number = 0;
  if (aax_transport)
  {
    double tempo = 0;
    if (aax_transport->GetCurrentTempo(&tempo) == AAX_SUCCESS && tempo > 0)
    {
      _transport.tempo = tempo;
      _transport.flags |= CLAP_TRANSPORT_HAS_TEMPO;
    }

    bool playing = false;
    if (aax_transport->IsTransportPlaying(&playing) == AAX_SUCCESS && playing)
      _transport.flags |= CLAP_TRANSPORT_IS_PLAYING;

    int32_t numerator = 0, denominator = 0;
    if (aax_transport->GetCurrentMeter(&numerator, &denominator) == AAX_SUCCESS && numerator > 0 &&
        denominator > 0)
    {
      _transport.tsig_num = (uint16_t)numerator;
      _transport.tsig_denom = (uint16_t)denominator;
      _transport.flags |= CLAP_TRANSPORT_HAS_TIME_SIGNATURE;
    }

    // AAX ticks are 1/960000 of a quarter note, the beat of the CLAP timeline
    constexpr double ticksPerQuarter = 960000.0;
    int64_t ticks = 0;
    const bool hasTicks = aax_transport->GetCurrentTickPosition(&ticks) == AAX_SUCCESS;
    if (hasTicks)
    {
      _transport.song_pos_beats = doubleToBeatTime((double)ticks / ticksPerQuarter);
      _transport.flags |= CLAP_TRANSPORT_HAS_BEATS_TIMELINE;
    }

    // the sample location is only known during playback
    int64_t samplelocation = 0;
    if (aax_transport->GetCurrentNativeSampleLocation(&samplelocation) == AAX_SUCCESS)
    {
      _transport.song_pos_seconds = doubleToSecTime((double)samplelocation / _samplerate);
      _transport.flags |= CLAP_TRANSPORT_HAS_SECONDS_TIMELINE;

      // How far into its bar the position is: beats count in units of the
      // meter's denominator, display ticks at 960 per quarter note.
      int32_t bars = 0, beats = 0;
      int64_t displayticks = 0;
      if (hasTicks && (_transport.flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE) &&
          aax_transport->GetBarBeatPosition(&bars, &beats, &displayticks, samplelocation) == AAX_SUCCESS)
      {
        const double intoBar = (beats - 1) * 4.0 / denominator + (double)displayticks / 960.0;
        _transport.bar_start = doubleToBeatTime((double)ticks / ticksPerQuarter - intoBar);
        _transport.bar_number = bars - 1;  // AAX counts bars from 1
      }
    }

    bool looping = false;
    int64_t loopstart = 0, loopend = 0;
    if (aax_transport->GetCurrentLoopPosition(&looping, &loopstart, &loopend) == AAX_SUCCESS)
    {
      if (looping) _transport.flags |= CLAP_TRANSPORT_IS_LOOP_ACTIVE;
      // in ticks like the position; seconds would need the tempo map
      _transport.loop_start_beats = doubleToBeatTime((double)loopstart / ticksPerQuarter);
      _transport.loop_end_beats = doubleToBeatTime((double)loopend / ticksPerQuarter);
    }
  }

  // check inserted automation events, we do this before the MIDI notes, so param changes are already applied
  // to NOTE_ONs
  drainParameterQueue();

  // check MIDI IN; a node may have no buffer for this render
  auto midiInputStream =
      (_midi.inputNode && context->mInputNode) ? context->mInputNode->GetNodeBuffer() : nullptr;
  if (midiInputStream)
  {
    const AAX_CMidiPacket *midiInPacketPtr = midiInputStream->mBuffer;
    auto numevents = midiInputStream->mBufferSize;

    clap_multi_event_t n;  // re-using the event
    n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    // AAX documents mIsImmediate as never set, and says nothing on whether a
    // packet was played live, so no event is marked CLAP_EVENT_IS_LIVE
    n.header.flags = 0;

    while ((0 < numevents) && (NULL != midiInPacketPtr))
    {
      // this is the same for all packets
      n.header.time = midiInPacketPtr->mTimestamp;
      const uint8_t status = midiInPacketPtr->mData[0];

      if (collectSysEx(midiInPacketPtr))
      {
        // part of a SysEx message, handed on once complete
      }
      else if ((AAX::IsNoteOn(midiInPacketPtr) || AAX::IsNoteOff(midiInPacketPtr)) &&
               !_midi.preferMidiDialect)
      {
        n.note.header.type = static_cast<uint16_t>(AAX::IsNoteOn(midiInPacketPtr) ? CLAP_EVENT_NOTE_ON
                                                                                  : CLAP_EVENT_NOTE_OFF);
        n.note.header.size = sizeof(clap_event_note);
        n.note.channel = status & 0x0F;
        n.note.note_id = -1;
        n.note.port_index = (int16_t)_midi.portIndex;
        n.note.velocity = midiInPacketPtr->mData[2] / 127.0;  // CLAP's velocity is 0..1
        n.note.key = midiInPacketPtr->mData[1];
        pushEvent(n);
      }
      else if (status >= 0x80 && status < 0xF0)
      {
        n.midi.header.type = CLAP_EVENT_MIDI;
        n.midi.header.size = sizeof(clap_event_midi);
        n.midi.port_index = _midi.portIndex;
        n.midi.data[0] = status;
        n.midi.data[1] = midiInPacketPtr->mData[1];
        // program change and channel pressure have no second data byte
        n.midi.data[2] = midi1CVLength(status) > 2 ? midiInPacketPtr->mData[2] : 0;

        pushEvent(n);
      }
      else if (const uint32_t length = midi1SystemLength(status))
      {
        // a CLAP_EVENT_MIDI is any MIDI 1.0 message of up to three bytes; unused ones are 0
        n.midi.header.type = CLAP_EVENT_MIDI;
        n.midi.header.size = sizeof(clap_event_midi);
        n.midi.port_index = _midi.portIndex;
        n.midi.data[0] = status;
        n.midi.data[1] = length > 1 ? midiInPacketPtr->mData[1] : 0;
        n.midi.data[2] = length > 2 ? midiInPacketPtr->mData[2] : 0;

        pushEvent(n);
      }

      ++midiInPacketPtr;
      --numevents;
    }
  }

  _proc.frames_count = *(context->mNumSamples);

  // the host's channels for this render; all others were set up once
  for (uint32_t c = 0; c < _mappedInChannels; ++c) _inputChannels[c] = context->mAudioInputs[c];
  for (uint32_t c = 0; c < _mappedOutChannels; ++c) _outputChannels[c] = context->mAudioOutputs[c];

  // a plugin may have written into an input it was given; silence stays silent
  const size_t bytes = sizeof(float) * _proc.frames_count;
  for (size_t c = _mappedInChannels; c < _inputChannels.size(); ++c) memset(_inputChannels[c], 0, bytes);

  // sort all indices
  sortEventIndices();

  auto status = _plugin->process(_plugin, &_proc);
  switch (status)
  {
    case CLAP_PROCESS_ERROR:
      // erase the output buffers on error - signal error how?
      silenceOutputs(context);
      break;

      // Processing succeeded, keep processing.
    case CLAP_PROCESS_CONTINUE:
      // Processing succeeded, keep processing if the output is not quiet.
    case CLAP_PROCESS_CONTINUE_IF_NOT_QUIET:
      // Rely upon the plugin's tail to determine if the plugin should continue to process.
      // see clap_plugin_tail
    case CLAP_PROCESS_TAIL:
      // Processing succeeded, but no more processing is required,
      // until the next event or variation in audio input.
    case CLAP_PROCESS_SLEEP:
      break;
  }

  // Output channels of the stem beyond the plugin's main port: nothing wrote
  // them, and the host does not clear its buffers between renders.
  if (_placeholderOutChannels == 0 && context->mAudioOutputs)
  {
    for (uint32_t c = _mappedOutChannels; c < _hostOutChannels; ++c)
    {
      if (context->mAudioOutputs[c]) memset(context->mAudioOutputs[c], 0, bytes);
    }
  }

  // Placeholder-stem passthrough: for a pure-MIDI CLAP the component still
  // carries an AAX audio bus but the CLAP has no audio ports, so it never wrote
  // the output. Copy the AAX input straight to the output (silence if there is
  // no matching input channel) so the MIDI-effect insert is audio-transparent,
  // matching the AAX SDK's DemoMIDI_Transpose.
  if (_placeholderOutChannels > 0)
  {
    const int32_t numSamples = *(context->mNumSamples);
    for (uint32_t ch = 0; ch < _placeholderOutChannels; ++ch)
    {
      float *out = context->mAudioOutputs ? context->mAudioOutputs[ch] : nullptr;
      if (!out) continue;
      if (ch < _placeholderInChannels && context->mAudioInputs && context->mAudioInputs[ch])
        memcpy(out, context->mAudioInputs[ch], sizeof(float) * (size_t)numSamples);
      else
        memset(out, 0, sizeof(float) * (size_t)numSamples);
    }
  }

  // Outgoing MIDI was already posted to _outputNode from enqueueOutputEvent()
  // during _plugin->process(). Drop the node so it can never be used stale.
  _outputNode = nullptr;
}

void AAXProcessAdapter::drainParameterQueue()
{
  clap_multi_event_t n;  // re-using the event, initializing everything we don't need twice
  n.header = {sizeof(clap_event_param_value), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
  // AAX can not distinct between all of this, so set all to wildcard
  n.param.note_id = -1;
  n.param.port_index = -1;
  n.param.channel = -1;
  n.param.key = -1;

  // what does not fit stays queued for the next render or flush
  ParamChange c;
  while (_events.size() < _maxParamEvents && _inqueue->pop(c))
  {
    n.param.param_id = c.paramID;
    n.param.value = c.value;
    n.param.cookie = c.cookie;

    pushEvent(n);
  }
}

void AAXProcessAdapter::pushEvent(const clap_multi_event_t &event)
{
  // never past what setupProcessing() reserved: no allocation on the audio thread
  if (_events.size() >= _maxEvents) return;
  _eventindices.push_back(_events.size());
  _events.push_back(event);
}

bool AAXProcessAdapter::collectSysEx(const AAX_CMidiPacket *packet)
{
  // AAX sends SysEx as a run of packets: the first starts with 0xF0, the ones
  // after it with data bytes, and the last holds the 0xF7.
  const uint8_t first = packet->mData[0];
  if (first == 0xF0)
  {
    // a new message; an unfinished one before it is dropped
    _sysexInActive = true;
    _sysexInSize = 0;
    _sysexInTime = packet->mTimestamp;
  }
  else if (first < 0x80 || first == 0xF7)
  {
    // the rest of a message, or of one already dropped
    if (!_sysexInActive) return true;
  }
  else
  {
    // any other status but a real-time one ends a message unfinished
    if (first < 0xF8) _sysexInActive = false;
    return false;
  }

  const uint32_t length = std::min<uint32_t>(packet->mLength, 4);
  for (uint32_t i = 0; i < length && _sysexInActive; ++i)
  {
    if (_sysexInSize == _sysexIn.size())
    {
      _sysexInActive = false;  // too long, dropped
      break;
    }
    _sysexIn[_sysexInSize++] = packet->mData[i];
    if (packet->mData[i] == 0xF7)
    {
      _sysexInActive = false;
      emitSysEx();
    }
  }
  return true;
}

void AAXProcessAdapter::emitSysEx()
{
  // the pool holds the messages of this render; with no room left, dropped
  if (_sysexInSize > _sysexPool.size() - _sysexPoolUsed) return;
  uint8_t *buffer = _sysexPool.data() + _sysexPoolUsed;
  memcpy(buffer, _sysexIn.data(), _sysexInSize);
  _sysexPoolUsed += _sysexInSize;

  clap_multi_event_t n;
  n.sysex.header = {sizeof(clap_event_midi_sysex), _sysexInTime, CLAP_CORE_EVENT_SPACE_ID,
                    CLAP_EVENT_MIDI_SYSEX, 0};
  n.sysex.port_index = _midi.portIndex;
  n.sysex.buffer = buffer;
  n.sysex.size = (uint32_t)_sysexInSize;
  pushEvent(n);
}

void AAXProcessAdapter::flush()
{
  if (!_ext_param) return;

  // The last render's events have been delivered already. What the plugin is
  // owed is the host's parameter changes since then: while Pro Tools pauses a
  // plugin (Dynamic Plug-In Processing), only a flush hands them over.
  _events.clear();
  _eventindices.clear();
  drainParameterQueue();

  _ext_param->flush(_plugin, &_in_events, &_out_events);
}

void AAXProcessAdapter::sortEventIndices()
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

bool AAXProcessAdapter::output_events_try_push(const clap_output_events *list,
                                               const clap_event_header_t *event)
{
  auto self = static_cast<AAXProcessAdapter *>(list->ctx);
  // mainly used for CLAP_EVENT_NOTE_CHOKE and CLAP_EVENT_NOTE_END
  // but also for parameter changes
  return self->enqueueOutputEvent(event);
}

bool AAXProcessAdapter::enqueueOutputEvent(const clap_event_header_t *event)
{
  switch (event->type)
  {
    case CLAP_EVENT_NOTE_ON:
    {
      auto nevt = reinterpret_cast<const clap_event_note *>(event);
      uint8_t bytes[3] = {(uint8_t)(0x90 | (nevt->channel & 0x0F)), (uint8_t)(nevt->key & 0x7F),
                          (uint8_t)(std::lround(nevt->velocity * 127.0) & 0x7F)};
      postMIDI1(nevt->header.time, bytes, 3);
    }
      return true;
    case CLAP_EVENT_NOTE_OFF:
    {
      auto nevt = reinterpret_cast<const clap_event_note *>(event);
      uint8_t bytes[3] = {(uint8_t)(0x80 | (nevt->channel & 0x0F)), (uint8_t)(nevt->key & 0x7F),
                          (uint8_t)(std::lround(nevt->velocity * 127.0) & 0x7F)};
      postMIDI1(nevt->header.time, bytes, 3);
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
      _automation->onBeginEdit(ev->param_id);
    }
      return true;

      break;
    case CLAP_EVENT_PARAM_GESTURE_END:
    {
      auto ev = (clap_event_param_gesture *)event;
      _automation->onEndEdit(ev->param_id);
    }
      return true;
      break;

    case CLAP_EVENT_MIDI:
    {
      auto mevt = reinterpret_cast<const clap_event_midi *>(event);
      postMIDI1(mevt->header.time, mevt->data, midi1CVLength(mevt->data[0]));
    }
      return true;
      break;
    case CLAP_EVENT_MIDI_SYSEX:
    {
      auto sevt = reinterpret_cast<const clap_event_midi_sysex *>(event);
      postSysEx(sevt->header.time, sevt->buffer, sevt->size);
    }
      return true;
      break;
    case CLAP_EVENT_MIDI2:
    {
      // AAX is a MIDI 1.0 wire, so down-convert. Only channel-voice UMP
      // messages have a MIDI 1.0 equivalent: MT 0x4 (MIDI 2.0 CV) via the
      // shared kernel, MT 0x2 (a MIDI 1.0 CV already wrapped in a UMP) by
      // unpacking the three bytes. SysEx7 (MT 0x3) and utility messages are
      // dropped (Pro Tools would not route them anyway).
      auto m2evt = reinterpret_cast<const clap_event_midi2 *>(event);
      const uint32_t messageType = (m2evt->data[0] >> 28) & 0xFu;
      if (messageType == 0x4u)
      {
        uint8_t out[3];
        int n = ClapWrapper::detail::shared::midi2ChannelVoiceToMidi1(m2evt->data, out);
        if (n > 0) postMIDI1(m2evt->header.time, out, (uint32_t)n);
      }
      else if (messageType == 0x2u)
      {
        const uint8_t status = (uint8_t)((m2evt->data[0] >> 16) & 0xFFu);
        uint8_t out[3] = {status, (uint8_t)((m2evt->data[0] >> 8) & 0xFFu),
                          (uint8_t)(m2evt->data[0] & 0xFFu)};
        postMIDI1(m2evt->header.time, out, midi1CVLength(status));
      }
    }
      return true;
      break;
    default:
      break;
  }
  return false;
}

void AAXProcessAdapter::addToActiveNotes(const clap_event_note *note)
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

void AAXProcessAdapter::removeFromActiveNotes(const clap_event_note *note)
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

void AAXProcessAdapter::postMIDI1(uint32_t timestamp, const uint8_t *bytes, uint32_t length)
{
  // No output node when the plugin declares no MIDI out (the descriptor
  // installs a private-data placeholder instead) or outside a process() call.
  if (!_outputNode || length == 0) return;
  if (length > 4) length = 4;  // AAX_CMidiPacket carries at most 4 bytes

  // Drop anything Pro Tools won't route out of a plug-in.
  if (!proToolsAcceptsMidi1(bytes[0], length > 1 ? bytes[1] : 0)) return;

  AAX_CMidiPacket packet;
  packet.mTimestamp = timestamp;
  packet.mLength = length;
  packet.mIsImmediate = false;
  for (uint32_t i = 0; i < 4; ++i) packet.mData[i] = (i < length) ? bytes[i] : 0;

  _outputNode->PostMIDIPacket(&packet);
}

void AAXProcessAdapter::postSysEx(uint32_t timestamp, const uint8_t *data, uint32_t size)
{
  // AAX carries SysEx as a series of AAX_CMidiPackets of up to 4 bytes each,
  // sharing one timestamp; the host reassembles them. The 0xF0/0xF7 framing is
  // kept intact. Note: Pro Tools does not list SysEx among the MIDI messages it
  // routes out of a plug-in, so this is best-effort for hosts that do.
  if (!_outputNode || !data || size == 0) return;

  for (uint32_t offset = 0; offset < size; offset += 4)
  {
    const uint32_t chunk = std::min<uint32_t>(4, size - offset);
    AAX_CMidiPacket packet;
    packet.mTimestamp = timestamp;
    packet.mLength = chunk;
    packet.mIsImmediate = false;
    for (uint32_t i = 0; i < 4; ++i) packet.mData[i] = (i < chunk) ? data[offset + i] : 0;
    _outputNode->PostMIDIPacket(&packet);
  }
}

uint32_t AAXProcessAdapter::input_events_size(const struct clap_input_events *list)
{
  auto self = static_cast<AAXProcessAdapter *>(list->ctx);
  return (uint32_t)self->_events.size();
}

const clap_event_header_t *AAXProcessAdapter::input_events_get(const struct clap_input_events *list,
                                                               uint32_t index)
{
  auto self = static_cast<AAXProcessAdapter *>(list->ctx);
  if (self->_events.size() > index)
  {
    // we can safely return the note.header also for other event types
    // since they are at the same memory address
    auto realindex = self->_eventindices[index];
    return &(self->_events[realindex].header);
  }
  return nullptr;
}