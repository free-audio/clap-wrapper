// wrapper does also include process.h

#include "wrapper.h"

#include "AAX_IController.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace ClapWrapper::detail::shared;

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

  // The component may have been described without a node this instance has a port for: the plugin's
  // ports can depend on its surroundings, and Pro Tools keeps descriptions in a cache. The field
  // then points to placeholder data, which must not be called into.
  AAXProcessAdapter::MidiNodes nodes;
  if (_midi.inputNode && !_inputNodeIsPlaceholder) nodes.input = context->mInputNode;
  if (_midi.outputNode && !_outputNodeIsPlaceholder) nodes.output = context->mOutputNode;

  if (!_processing)
  {
    _processAdapter->processSilence(context, nodes);
    _steadyTime += frames;
    if (const auto lost = _processAdapter->takeLostMidi()) _lostMidi.fetch_add(lost);
    return;
  }

  // this render delivers whatever a flush would have
  _flushRequested.store(false);

  // process
  _processAdapter->process(context, nodes, _steadyTime);
  _steadyTime += frames;
  if (const auto lost = _processAdapter->takeLostMidi()) _lostMidi.fetch_add(lost);
}

void AAXProcessAdapter::processSilence(SAAX_Wrapper_AlgorithmicContext *context, const MidiNodes &nodes)
{
  silenceOutputs(context);

  const auto frames = static_cast<uint32_t>(context->mNumSamples ? *context->mNumSamples : 0);
  _events.clear();
  _eventindices.clear();
  readMidiInput(nodes.input, frames);

  _midiState->output.beginRender(nodes.output, frames);
  _midiState->output.endRender();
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
    MidiState &midiState, uint32_t placeholderInChannels, uint32_t placeholderOutChannels,
    const AAX_IController *controller)
{
  _plugin = plugin;
  _ext_param = ext_param;
  _automation = automation;
  _inqueue = &inqueue;
  _gesturedparameters = &gesturedparameters;

  _midi = midi;
  _midiState = &midiState;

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
  size_t maxMidiEvents = 0;
  if (_midi.inputNode)
  {
    maxMidiEvents = kMaxMidiEvents + kReservedForReleases;
    // ChannelExpressions adds up to two expressions to an event
    if (_midi.dialect == CLAP_NOTE_DIALECT_CLAP && !_midi.portSupportsMidi) maxMidiEvents *= 3;

    _sysexIn.assign(kMaxSysExSize, 0);
    _sysexPool.assign(kSysExPoolSize, 0);
  }
  _events.reserve(_maxParamEvents + maxMidiEvents);
  _eventindices.reserve(_maxParamEvents + maxMidiEvents);
  _translatedindices.reserve(_maxParamEvents + maxMidiEvents);

  _sysexInSize = 0;
  _sysexInActive = false;
}

void AAXProcessAdapter::process(SAAX_Wrapper_AlgorithmicContext *context, const MidiNodes &nodes,
                                int64_t steadyTime)
{
  _proc.steady_time = steadyTime;

  // transport
  auto aax_transport = context->mTransportNode ? context->mTransportNode->GetTransport() : nullptr;

  // this clears the vectors (which do not resize to smaller)
  this->_events.clear();
  this->_eventindices.clear();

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

  _proc.frames_count = *(context->mNumSamples);

  readMidiInput(nodes.input, _proc.frames_count);

  // the host's channels for this render; all others were set up once
  for (uint32_t c = 0; c < _mappedInChannels; ++c) _inputChannels[c] = context->mAudioInputs[c];
  for (uint32_t c = 0; c < _mappedOutChannels; ++c) _outputChannels[c] = context->mAudioOutputs[c];

  // a plugin may have written into an input it was given; silence stays silent
  const size_t bytes = sizeof(float) * _proc.frames_count;
  for (size_t c = _mappedInChannels; c < _inputChannels.size(); ++c) memset(_inputChannels[c], 0, bytes);

  // Outgoing MIDI is posted to the node while the plugin is inside process(): the
  // CLAP event buffers are only guaranteed valid during the call that pushes them.
  _midiState->output.beginRender(nodes.output, _proc.frames_count);
  auto status = _plugin->process(_plugin, &_proc);
  _midiState->output.endRender();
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
}

void AAXProcessAdapter::readMidiInput(AAX_IMIDINode *node, uint32_t frames)
{
  // the SysEx of the last render has been delivered; a message still being
  // put together started before this render
  _sysexPoolUsed = 0;
  _sysexInTime = 0;
  _numMidiEvents = 0;

  // a node may have no buffer for this render
  const AAX_CMidiStream *stream = node ? node->GetNodeBuffer() : nullptr;
  if (stream && stream->mBuffer)
  {
    const uint32_t last = frames > 0 ? frames - 1 : 0;
    for (uint32_t i = 0; i < stream->mBufferSize; ++i)
    {
      const AAX_CMidiPacket &packet = stream->mBuffer[i];
      // CLAP wants the events inside the block
      const uint32_t time = (std::min)(packet.mTimestamp, last);
      if (!collectSysEx(&packet, time)) addMidiMessage(time, packet.mData);
    }
  }

  sortEventIndices();
  if (_midi.dialect == CLAP_NOTE_DIALECT_CLAP && !_midi.portSupportsMidi)
    _midiState->channels.translate(_events, _eventindices, _translatedindices);
}

// One message but SysEx, in the dialect of the note port.
void AAXProcessAdapter::addMidiMessage(uint32_t time, const uint8_t *data)
{
  const uint8_t status = data[0];
  const uint32_t size = midi1MessageSize(status);
  if (size == 0) return;
  // the bytes a message does not have are 0
  const uint8_t data1 = size > 1 ? data[1] & 0x7F : 0;
  const uint8_t data2 = size > 2 ? data[2] & 0x7F : 0;
  const uint8_t command = status & 0xF0;
  const uint8_t channel = status & 0x0F;

  const bool isNoteOn = command == 0x90 && data2 != 0;
  const bool isNoteOff = command == 0x80 || (command == 0x90 && data2 == 0);
  const bool isPedalUp = command == 0xB0 && (data1 == 64 || data1 == 66) && data2 < 64;
  const bool isChannelMode = command == 0xB0 && data1 >= 120 && data1 != 122;
  const bool isRelease = isNoteOff || isPedalUp || isChannelMode;

  clap_multi_event_t n;
  // AAX documents mIsImmediate as never set, and says nothing on whether a
  // packet was played live, so no event is marked CLAP_EVENT_IS_LIVE
  n.header = {sizeof(clap_event_midi), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0};

  if (_midi.dialect == CLAP_NOTE_DIALECT_MIDI2)
  {
    n.header.size = sizeof(clap_event_midi2);
    n.header.type = CLAP_EVENT_MIDI2;
    n.midi2.port_index = _midi.portIndex;
    for (auto &word : n.midi2.data) word = 0;
    if (status >= 0xF0)  // system messages have their own type
      n.midi2.data[0] = (midi1ToUmpWord(status, data1, data2) & 0x0FFFFFFFu) | (0x1u << 28);
    else if (!_midiState->toMidi2.convert(status, data1, data2, n.midi2.data))
      return;
    pushMidiEvent(n, isRelease);
    return;
  }

  if (_midi.dialect == CLAP_NOTE_DIALECT_CLAP)
  {
    // A port without MIDI also gets "all sound off" and "all notes off" as CLAP events. The modes
    // above 123 imply the latter.
    const bool endsAll = isChannelMode && data1 != 121 && !_midi.portSupportsMidi;
    if (isNoteOn || isNoteOff || endsAll)
    {
      n.header.size = sizeof(clap_event_note);
      n.header.type = isNoteOn                  ? CLAP_EVENT_NOTE_ON
                      : endsAll && data1 == 120 ? CLAP_EVENT_NOTE_CHOKE
                                                : CLAP_EVENT_NOTE_OFF;
      n.note.note_id = -1;
      n.note.port_index = (int16_t)_midi.portIndex;
      n.note.channel = channel;
      n.note.key = endsAll ? int16_t(-1) : int16_t(data1);
      n.note.velocity = endsAll ? 0.0 : data2 / 127.0;  // CLAP's velocity is 0..1
      pushMidiEvent(n, isRelease);
      return;
    }
    if (command == 0xA0)
    {
      n.header.size = sizeof(clap_event_note_expression);
      n.header.type = CLAP_EVENT_NOTE_EXPRESSION;
      n.noteexpression.expression_id = CLAP_NOTE_EXPRESSION_PRESSURE;
      n.noteexpression.note_id = -1;
      n.noteexpression.port_index = (int16_t)_midi.portIndex;
      n.noteexpression.channel = channel;
      n.noteexpression.key = data1;
      n.noteexpression.value = data2 / 127.0;
      pushMidiEvent(n, false);
      return;
    }
    // it has the transport for the clock, and no use for the rest of them
    if (status >= 0xF0 && !_midi.portSupportsMidi) return;
  }

  // a CLAP_EVENT_MIDI is any MIDI 1.0 message of up to three bytes
  n.midi.port_index = _midi.portIndex;
  n.midi.data[0] = status;
  n.midi.data[1] = data1;
  n.midi.data[2] = data2;
  pushMidiEvent(n, isRelease);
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
  if (_events.size() >= _events.capacity()) return;
  _eventindices.push_back(_events.size());
  _events.push_back(event);
}

void AAXProcessAdapter::pushMidiEvent(const clap_multi_event_t &event, bool isRelease)
{
  if (_numMidiEvents >= kMaxMidiEvents + (isRelease ? kReservedForReleases : 0))
  {
    ++_lostMidi;
    return;
  }
  ++_numMidiEvents;
  pushEvent(event);
}

bool AAXProcessAdapter::collectSysEx(const AAX_CMidiPacket *packet, uint32_t time)
{
  // AAX sends SysEx as a run of packets: the first starts with 0xF0, the ones
  // after it with data bytes, and the last holds the 0xF7.
  const uint8_t first = packet->mData[0];
  if (first == 0xF0)
  {
    // a new message; an unfinished one before it is dropped
    _sysexInActive = true;
    _sysexInSize = 0;
    _sysexInTime = time;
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

  const uint32_t length = (std::min<uint32_t>)(packet->mLength, 4);
  for (uint32_t i = 0; i < length && _sysexInActive; ++i)
  {
    if (_sysexInSize == _sysexIn.size())
    {
      _sysexInActive = false;  // too long, dropped
      ++_lostMidi;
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
  if (_sysexInSize > _sysexPool.size() - _sysexPoolUsed)
  {
    ++_lostMidi;
    return;
  }
  uint8_t *buffer = _sysexPool.data() + _sysexPoolUsed;
  memcpy(buffer, _sysexIn.data(), _sysexInSize);
  _sysexPoolUsed += _sysexInSize;

  clap_multi_event_t n;
  n.sysex.header = {sizeof(clap_event_midi_sysex), _sysexInTime, CLAP_CORE_EVENT_SPACE_ID,
                    CLAP_EVENT_MIDI_SYSEX, 0};
  n.sysex.port_index = _midi.portIndex;
  n.sysex.buffer = buffer;
  n.sysex.size = (uint32_t)_sysexInSize;
  pushMidiEvent(n, false);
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

// False means the event was lost for lack of room. One the wrapper has no use for is accepted.
bool AAXProcessAdapter::enqueueOutputEvent(const clap_event_header_t *event)
{
  // the types below are those of the core event space only
  if (event->space_id != CLAP_CORE_EVENT_SPACE_ID) return true;

  switch (event->type)
  {
    case CLAP_EVENT_NOTE_END:  // for the host, which has no use for it
      return true;
    case CLAP_EVENT_NOTE_ON:
    case CLAP_EVENT_NOTE_OFF:
    case CLAP_EVENT_NOTE_CHOKE:
    case CLAP_EVENT_NOTE_EXPRESSION:
    case CLAP_EVENT_MIDI:
    case CLAP_EVENT_MIDI_SYSEX:
    case CLAP_EVENT_MIDI2:
      return !_midi.outputNode || _midiState->output.send(*event);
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

    default:
      break;
  }
  return true;
}

uint32_t AAXProcessAdapter::input_events_size(const struct clap_input_events *list)
{
  auto self = static_cast<AAXProcessAdapter *>(list->ctx);
  return (uint32_t)self->_eventindices.size();
}

const clap_event_header_t *AAXProcessAdapter::input_events_get(const struct clap_input_events *list,
                                                               uint32_t index)
{
  auto self = static_cast<AAXProcessAdapter *>(list->ctx);
  if (self->_eventindices.size() > index)
  {
    // we can safely return the note.header also for other event types
    // since they are at the same memory address
    auto realindex = self->_eventindices[index];
    return &(self->_events[realindex].header);
  }
  return nullptr;
}