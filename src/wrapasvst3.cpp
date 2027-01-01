#include "wrapasvst3.h"
#include <algorithm>
#include <pluginterfaces/base/ibstream.h>
#include <pluginterfaces/base/ustring.h>
#include <pluginterfaces/vst/ivstevents.h>
#include <pluginterfaces/vst/ivstnoteexpression.h>
#include <pluginterfaces/vst/ivstchannelcontextinfo.h>
#include <public.sdk/source/vst/utility/stringconvert.h>

// With 3.8.0 fstring is no longer up to snuff for wextra gcc so...
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wextra"
#endif

#include <base/source/fstring.h>

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#include "detail/vst3/state.h"
#include "detail/vst3/process.h"
#include "detail/vst3/parameter.h"
#include "detail/vst3/channelmap.h"
#include "detail/clap/fsutil.h"
#include <cstring>
#include <locale>
#include <sstream>

#if VST_VERSION < 0x030800  // aka 3.8.anything
namespace stringconv = VST3::StringConvert;
#else
namespace stringconv = Steinberg::Vst::StringConvert;
#endif

// we need this lock free since we can request a gui resize from any thread in CLAP
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "compiler must ensure that std::atomic<uint32_t> is lock free");

#if WIN
#include <tchar.h>
#define S16(x) reinterpret_cast<const Steinberg::Vst::TChar *>(_T(x))
#endif
#if MAC
#define S16(x) u##x
#endif
#if LIN
#define S16(x) u##x
#endif

DEF_CLASS_IID(ARA::IPlugInEntryPoint)
DEF_CLASS_IID(ARA::IPlugInEntryPoint2)
DEF_CLASS_IID(Presonus::IGainReductionInfo)

#if 0
--- 8< ---
struct ClapHostExtensions
{
  static inline ClapAsVst3* self(const clap_host_t* host)
  {
    return static_cast<ClapAsVst3*>(host->host_data);
  }
  static void mark_dirty(const clap_host_t* host)
  {
    self(host)->mark_dirty();
  }
  const clap_host_state_t _state = {mark_dirty};
};
#endif

void utf8_to_utf16l(const char *utf8string, uint16_t *target, size_t targetsize)
{
  uint32_t codepoint = 0;
  size_t targetpos = 0;

  auto src = reinterpret_cast<const uint8_t *>(utf8string);
  size_t pos = 0;
  while (src[pos] && (targetpos < (targetsize - 2)))
  {
    auto byte = src[pos];

    if ((byte & 0b10000000) == 0b00000000)
    {
      codepoint = byte;
      pos += 1;
    }
    else
    {
      if (((byte & 0b11100000) == 0b11000000) && src[pos + 1])
      {
        codepoint = byte & 0b00011111;
        codepoint = (codepoint << 6) | ((src[pos + 1]) & 0b00111111);
        pos += 2;
      }
      else if (((byte & 0b11110000) == 0b11100000) && src[pos + 1] && src[pos + 2])
      {
        codepoint = byte & 0b00001111;
        codepoint = (codepoint << 6) | ((src[pos + 1] & 0b00111111));
        codepoint = (codepoint << 6) | ((src[pos + 2] & 0b00111111));
        pos += 3;
      }
      else if (((byte & 0b11111000) == 0b11110000) && src[pos + 1] && src[pos + 2] && src[pos + 3])
      {
        codepoint = byte & 0b00000111;
        codepoint = (codepoint << 6) | ((src[pos + 1] & 0b00111111));
        codepoint = (codepoint << 6) | ((src[pos + 2] & 0b00111111));
        codepoint = (codepoint << 6) | ((src[pos + 3] & 0b00111111));
        pos += 4;
      }
      else
      {
        // invalid UTF-8 sequence
        target[targetpos] = 0;
        return;
      }
    }
    {
      if (codepoint >= 0xD800 && codepoint <= 0xDFFF)
      {
        target[targetpos] = 0;
        return;
        // throw conversion_error("illegal UTF-32 codepoint (surrogat area)");
      }
      if (codepoint <= 0xFFFF)
      {
        target[targetpos++] = codepoint;
      }
      else
      {
        if (codepoint <= 0x10FFFF && (targetpos < (targetsize - 3)))
        {
          codepoint -= 0x10000;
          uint16_t highsurr = static_cast<uint16_t>((codepoint >> 10) + 0xD800);
          uint16_t lowsurr = static_cast<uint16_t>((codepoint & 0x3FF) + 0xDC00);
          target[targetpos++] = highsurr;
          target[targetpos++] = lowsurr;
        }
        else
        {
          target[targetpos] = 0;
          return;
        }
      }
    }
  }
  target[targetpos] = 0;
}

tresult PLUGIN_API ClapAsVst3::initialize(FUnknown *context)
{
  auto result = super::initialize(context);
  // IPluginBase::initialize documents the context as mandatory, but a host that passes
  // null should not take the plugin down with it
  if (context) context->queryInterface(Vst::IHostApplication::iid, (void **)&vst3HostApplication);
  if (result == kResultOk)
  {
    if (!_plugin)
    {
      Steinberg::Vst::String128 res;
      if (vst3HostApplication && kResultOk == vst3HostApplication->getName(res))
        underlying_hostname = stringconv::convert(res);
      _plugin = Clap::Plugin::createInstance(*_library, _libraryIndex, this);
    }
    result = (_plugin && _plugin->initialize()) ? kResultOk : kResultFalse;
    // Clap::Plugin::initialize() sets parameters up only for a CLAP with a params extension,
    // but the IMidiMapping parameters and the preset list are built there too.
    if (result == kResultOk && !_plugin->_ext._params) setupParameters(_plugin->_plugin, nullptr);
  }

  return result;
}

tresult PLUGIN_API ClapAsVst3::terminate()
{
  vst3HostApplication.reset();

  // Before anything else: the index lives in a module-wide cache and its
  // crawl thread holds our callback. Leaving it registered past here would let
  // it call into a half-terminated wrapper.
  if (_presetIndex && _presetIndexToken)
  {
    _presetIndex->removeCompletionListener(_presetIndexToken);
    _presetIndexToken = 0;
  }
  _presetIndex.reset();

  if (_plugin)
  {
    _os_attached.off();  // ensure we are detached
    if (_active)
    {
      // HOST has misbehaved
      _plugin->deactivate();
    }
    _plugin->terminate();
    _plugin.reset();
  }

  return super::terminate();
}

tresult PLUGIN_API ClapAsVst3::setActive(TBool state)
{
  if (state)
  {
    if (_active) return kResultFalse;

    for (auto i = 0U; i < audioInputs.size(); ++i)
    {
      _plugin->setBusActivation(true, i, audioInputs[i]->isActive());
    }

    for (auto i = 0U; i < audioOutputs.size(); ++i)
    {
      _plugin->setBusActivation(false, i, audioOutputs[i]->isActive());
    }

    // Save any latency update the plug-in asks for during activate().
    _activating = true;
    const bool activated = _plugin->activate();
    _activating = false;

    // Clear the flag for next time, even if activation failed.
    const bool pluginRequestedLatencyUpdate = _latencyUpdateRequested;
    _latencyUpdateRequested = false;
    if (!activated) return kResultFalse;

    _gesturedparameters.reserve(8192);

    _active = true;
    _processAdapter = new Clap::ProcessAdapter();
    _processAdapter->setupProcessing(
        _plugin->_plugin, _plugin->_ext._params, this->audioInputs, this->audioOutputs,
        this->_largestBlocksize, this->eventInputs.size(), this->eventOutputs.size(), parameters,
        componentHandler, this, _gesturedparameters,
        _expressionmap & clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_PRESSURE,
        _expressionmap & clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_TUNING, _inputDialects,
        _preferredInputDialect);

    // the freshly created ProcessAdapter needs the current bus activation states
    updateAudioBusses();

    const auto previousLatency = _lastKnownLatency;
    const bool checkLatency = _missedLatencyRequest || pluginRequestedLatencyUpdate;
    const auto currentLatency = getLatencySamples();

    // Keep the last tail across restarts so we only report each change once.
    if (!_lastNotifiedTailSamples) _lastNotifiedTailSamples = getTailSamples();

    _os_attached.on();
    // Only report latency change if value actually changed to avoid infinite restart loops in old Cubase
    if (checkLatency && currentLatency != previousLatency) latency_changed();
  }
  if (!state)
  {
    _os_attached.off();

    if (_active)
    {
      _plugin->deactivate();
    }
    _active = false;
    // Drop tail requests from the activation that just ended.
    _tailUpdateRequested = false;
    delete _processAdapter;
    _processAdapter = nullptr;

    // if the plugin didn't emit GESTURE_END for parameters still being edited,
    // end those edits towards the host now - otherwise the stale ids would
    // suppress host parameter changes after reactivation
    for (auto id : _gesturedparameters)
    {
      onEndEdit(id);
    }
    _gesturedparameters.clear();
  }
  return super::setActive(state);
}

// Write silence into the host's output buffers. Used on the paths where CLAP
// forbids process() - an inactive plugin, or one whose start_processing()
// returned false. The host does not have to clear the buffers it hands us and
// not every host honours the kResultFalse out of setProcessing(), so leaving
// them untouched would repeat whatever the last rendered block left behind.
static void silenceOutputBuffers(Steinberg::Vst::ProcessData &data)
{
  if (data.symbolicSampleSize != Steinberg::Vst::kSample32) return;
  if (data.numSamples <= 0 || !data.outputs) return;

  for (Steinberg::int32 bus = 0; bus < data.numOutputs; ++bus)
  {
    auto &out = data.outputs[bus];
    if (!out.channelBuffers32) continue;

    for (Steinberg::int32 ch = 0; ch < out.numChannels; ++ch)
    {
      if (out.channelBuffers32[ch])
        memset(out.channelBuffers32[ch], 0, sizeof(float) * (size_t)data.numSamples);
    }
    out.silenceFlags = (out.numChannels >= 64) ? ~Steinberg::uint64(0)
                                               : ((Steinberg::uint64(1) << out.numChannels) - 1);
  }
}

tresult PLUGIN_API ClapAsVst3::process(Vst::ProcessData &data)
{
  if (!_active || !_processing)
  {
    silenceOutputBuffers(data);
    return kNotInitialized;
  }

  ClapWrapper::detail::shared::SpinLockGuard spinLock(_processOrFlushLock);

  auto thisFn = _plugin->AlwaysAudioThread();

  // FIXME: At this transition we probably need to be careful that we aren't in a flush
  _processEverCalled = true;
  this->_processAdapter->process(data);
  return kResultOk;
}

tresult PLUGIN_API ClapAsVst3::canProcessSampleSize(int32 symbolicSampleSize)
{
  if (symbolicSampleSize != Steinberg::Vst::kSample32)
  {
    return kResultFalse;
  }
  return kResultOk;
}

tresult PLUGIN_API ClapAsVst3::setState(IBStream *state)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  auto raise = _plugin->AlwaysMainThread();
  // a plugin may request a value rescan from within load(), which syncs the values for us
  _paramValuesSyncedDuringLoad = false;

  auto result =
      (_plugin->load(CLAPVST3StreamAdapter(state)) ? Steinberg::kResultOk : Steinberg::kResultFalse);

  // if the state was loaded correctly, values must be updated
  if (result == kResultOk && !_paramValuesSyncedDuringLoad)
  {
    syncParameterValuesFromClap();
  }

  // A project load is not a program change, and the preset selector must not
  // be allowed to undo one. A host that restores a project restores the state
  // and goes on sending the selector its own value - Cubase sends a program
  // list parameter in every process block - so the value that arrives next
  // names the preset the state was *saved from*, not a preset to load. Loading
  // it would replace everything the state just restored with the untouched
  // preset it started life as, which is the whole project's worth of edits.
  //
  // Two things stand in the way of that, because the request and the load are
  // on different threads and the state can arrive between them:
  //
  //   - a request the audio thread queued from a block that ran BEFORE the
  //     state did. onIdle() acts on it without looking at the state that has
  //     landed in the meantime, so it has to be dropped here.
  //   - the -1 in _presetIndexInEffect, which makes the next arrival look like
  //     a change to something new. preset_loaded() will have replaced it
  //     already if the state named a preset, but a rig that never came from
  //     the preset list - dropped in, or edited from the plugin's own default
  //     - names none, and leaves nothing for the guard to work with.
  //
  // Only when there is a restored state to protect. A load that failed leaves
  // the plug-in holding whatever it held before, and the host's selector is
  // then the better authority rather than the worse one.
  if (result == kResultOk)
  {
    // One store drops a request the audio thread queued before the state and
    // arms the adopt. It has to be one store: process() takes no lock, so a
    // request published between a separate drop and arm would survive both and
    // be loaded over the state just restored. \see onRequestPresetLoad().
    //
    // Reading the selector parameter here instead does not work, and it is
    // worth writing down why, because it looks like it should: at this point
    // the parameter still holds createPresetSelector's default of 0. The
    // host replays a program list parameter AFTER the component state, the
    // selector's value is not in the state chunk, and syncParameterValuesFromClap
    // cannot fill it either - the selector's id is a tag this wrapper invented
    // and no CLAP plug-in owns, so get_value fails for it. Seeding from it
    // therefore seeds 0 whatever the project said, which both misses every
    // preset except index 0 and makes index 0 itself unreachable for the life
    // of the instance.
    _presetLoadRequest.store(kAdoptNextPresetValue);
  }

  return result;
}

void ClapAsVst3::syncParameterValuesFromClap()
{
  if (!_plugin->_ext._params) return;

  auto len = parameters.getParameterCount();
  for (decltype(len) i = 0; i < len; ++i)
  {
    auto p = static_cast<Vst3Parameter *>(parameters.getParameterByIndex(i));
    if (p->isWrapperOwned()) continue;
    double val;
    if (_plugin->_ext._params->get_value(_plugin->_plugin, p->id, &val))
    {
      auto newval = p->asVst3Value(val);
      if (p->getNormalized() != newval)
      {
        p->setNormalized(newval);
      }
    }
  }
}

tresult PLUGIN_API ClapAsVst3::getState(IBStream *state)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  return (_plugin->save(CLAPVST3StreamAdapter(state)) ? Steinberg::kResultOk : Steinberg::kResultFalse);
}

uint32 PLUGIN_API ClapAsVst3::getLatencySamples()
{
  if (!_plugin->_ext._latency)
  {
    return 0;
  }
  if (!_active)
  {
    _missedLatencyRequest = true;
    return _lastKnownLatency;
  }

  _missedLatencyRequest = false;
  _lastKnownLatency = _plugin->_ext._latency->get(_plugin->_plugin);
  return _lastKnownLatency;
}

uint32 PLUGIN_API ClapAsVst3::getTailSamples()
{
  // options would be kNoTail, number of samples or kInfiniteTail
  if (this->_active)
  {
    if (this->_plugin->_ext._tail)
    {
      auto tailsize = this->_plugin->_ext._tail->get(_plugin->_plugin);

      // Any value greater or equal to INT32_MAX implies infinite tail.
      if (tailsize >= INT32_MAX) return Vst::kInfiniteTail;
      return tailsize;
    }
  }
  return super::getTailSamples();
}

tresult PLUGIN_API ClapAsVst3::setupProcessing(Vst::ProcessSetup &newSetup)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  if (newSetup.symbolicSampleSize != Vst::kSample32)
  {
    return kResultFalse;
  }
  if (_plugin->_ext._render)
  {
    if (_plugin->_ext._render->has_hard_realtime_requirement(_plugin->_plugin) &&
        newSetup.processMode != Vst::kRealtime)
    {
      return kResultFalse;
    }
    clap_plugin_render_mode new_render_mode = CLAP_RENDER_REALTIME;
    if (newSetup.processMode == Vst::kOffline)
    {
      new_render_mode = CLAP_RENDER_OFFLINE;
    }
    // handling Vst::kPrefetch as Vst::kRealTime

    _plugin->_ext._render->set(_plugin->_plugin, new_render_mode);
  }
  _plugin->setSampleRate(newSetup.sampleRate);

  // maxSamplesPerBlock is a MAXIMUM, not a fixed block size, so it cannot be
  // the minimum as well. VST3 lets a host call process() with any
  // numSamples up to that bound, and hosts do: Cubase/Nuendo declare the
  // ASIO-Guard block here and then render monitored tracks on the much
  // smaller realtime block, and anticipative-FX schemes elsewhere do the
  // same. ProcessAdapter::process() passes numSamples straight through as
  // clap_process.frames_count.
  //
  // Declaring min == max told every wrapped plugin the opposite, and CLAP
  // plugins are entitled to believe it: min_frames_count == max_frames_count
  // is the contract's way of saying "every call carries exactly this many
  // frames", which is what a plugin with a fixed internal render quantum
  // uses to skip its input FIFO and run with zero added latency. Such a
  // plugin then renders a whole quantum for a call that carries less than
  // one, reading and writing past both the input and the output buffers the
  // host owns. Reported as a wrapped guitar-amp plugin sounding wrong at 32
  // and 64 sample buffers while 128 and 256 were fine -- those two happened
  // to be whole multiples of its quantum.
  //
  // The load-bearing half is that min != max. VST3 states no minimum at all,
  // so 32 is a practical floor rather than a guaranteed one: it is the
  // smallest block hosts actually render, audio device buffers bottoming out
  // there, and the AUv2 wrapper makes the same kind of call with 16. Clamped,
  // because a declared minimum above the maximum would be a worse claim than
  // the one being fixed.
  const auto minSampleFrames = (newSetup.maxSamplesPerBlock >= 32) ? 32 : 1;
  _plugin->setBlockSizes(minSampleFrames, newSetup.maxSamplesPerBlock);

  _largestBlocksize = newSetup.maxSamplesPerBlock;

  return kResultOk;
}
tresult PLUGIN_API ClapAsVst3::setProcessing(TBool state)
{
  std::lock_guard x(_processingLock);
  tresult result = kResultOk;

  if (state)
  {
    if (!_processing)
    {
      // Latch the flag on the plugin's answer, not ahead of it. CLAP is explicit
      // that a false return means processing did not start: process() must not be
      // called, and the stop_processing() that setProcessing(false) pairs with it
      // must not happen either. Setting it first also made a refusal permanent -
      // the host's next setProcessing(true) found _processing already true and
      // never asked the plugin again, so a transiently refused start stayed
      // refused until the next deactivate/activate cycle.
      _processing = _plugin->start_processing();

      result = (_processing ? Steinberg::kResultOk : Steinberg::kResultFalse);
    }
  }
  else
  {
    if (_processing)
    {
      _processing = false;
      _plugin->stop_processing();

      // VST3 has no specific reset - but it should happen when setprocessing is being called
      // https://steinbergmedia.github.io/vst3_dev_portal/pages/Technical+Documentation/Workflow+Diagrams/Audio+Processor+Call+Sequence.html
      _plugin->reset();
      if (_processAdapter) _processAdapter->requestNoteReset();

      _processEverCalled = false;
    }
  }
  return result;
}

tresult PLUGIN_API ClapAsVst3::setBusArrangements(Vst::SpeakerArrangement *inputs, int32 numIns,
                                                  Vst::SpeakerArrangement *outputs, int32 numOuts)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  if (!_plugin->_ext._audioports)
  {
    return kResultFalse;
  }

  if (numIns < 0 || numOuts < 0)
  {
    return kInvalidArgument;
  }

  auto raise = _plugin->AlwaysMainThread();

  // if we have configurable-audio-ports, ask the plugin to set the requested arrangement
  if (_plugin->_ext._configurable_audio_ports)
  {
    const auto inputCount = static_cast<size_t>(numIns);
    const auto numPorts = inputCount + static_cast<size_t>(numOuts);

    // the channel maps and ambisonic configurations outlive the requests pointing at them,
    // and both vectors are sized once here so that filling them cannot move their contents
    std::vector<std::vector<uint8_t>> channelMaps(numPorts);
    std::vector<clap_ambisonic_config_t> ambisonicConfigs(numPorts);

    std::vector<clap_audio_port_configuration_request_t> requests;
    requests.reserve(numPorts);

    // the same requests without the described layouts, which is all the wrapper was able
    // to say before: used when the plugin turns the described set down
    std::vector<clap_audio_port_configuration_request_t> undescribed;
    undescribed.reserve(numPorts);

    bool describesLayout = false;

    for (size_t i = 0; i < numPorts; ++i)
    {
      clap_audio_port_configuration_request_t request{};

      request.is_input = i < inputCount;
      const auto portIndex = request.is_input ? i : i - inputCount;
      request.port_index = static_cast<uint32_t>(portIndex);
      auto arrangement = request.is_input ? inputs[portIndex] : outputs[portIndex];
      request.channel_count = static_cast<uint32_t>(Vst::SpeakerArr::getChannelCount(arrangement));
      request.port_type = nullptr;
      request.port_details = nullptr;

      if (arrangement == Vst::SpeakerArr::kMono)
      {
        request.port_type = CLAP_PORT_MONO;
      }
      else if (arrangement == Vst::SpeakerArr::kStereo)
      {
        request.port_type = CLAP_PORT_STEREO;
      }

      // everything the wrapper was able to say before: mono, stereo, or nothing but the
      // channel count
      undescribed.push_back(request);

      if (!request.port_type)
      {
        if (Clap::Vst3Channels::ambisonicConfigFromArrangement(arrangement, ambisonicConfigs[i]))
        {
          request.port_type = CLAP_PORT_AMBISONIC;
          request.port_details = &ambisonicConfigs[i];
          describesLayout = true;
        }
        else if (Clap::Vst3Channels::channelMapFromArrangement(arrangement, channelMaps[i]))
        {
          // the channel count alone cannot tell 7.1 Cine from 7.1 Music from 5.1.2, nor
          // say which channel carries the LFE, so send the positions the host asked for
          request.port_type = CLAP_PORT_SURROUND;
          request.port_details = channelMaps[i].data();
          describesLayout = true;
        }
      }

      requests.push_back(request);
    }

    auto apply = [this](const std::vector<clap_audio_port_configuration_request_t> &set)
    {
      return _plugin->_ext._configurable_audio_ports->apply_configuration(
          _plugin->_plugin, set.data(), static_cast<uint32_t>(set.size()));
    };

    // a plugin that does not know CLAP_PORT_SURROUND may refuse the described set; the
    // channel counts on their own are still worth asking for, as they always were
    if (apply(requests) || (describesLayout && apply(undescribed)))
    {
      setupAudioBusses(_plugin->_plugin, _plugin->_ext._audioports);
      return super::setBusArrangements(inputs, numIns, outputs, numOuts);
    }
  }

  // otherwise we just make sure that the requested arrangements matches the current layout
  {
    int32_t inc = _plugin->_ext._audioports->count(_plugin->_plugin, true);
    int32_t ouc = _plugin->_ext._audioports->count(_plugin->_plugin, false);
    if (inc != numIns || ouc != numOuts) return kResultFalse;

    for (int i = 0; i < numIns; ++i)
    {
      clap_audio_port_info_t info;
      _plugin->_ext._audioports->get(_plugin->_plugin, i, true, &info);
      if (static_cast<uint32_t>(Vst::SpeakerArr::getChannelCount(inputs[i])) != info.channel_count)
        return kResultFalse;
    }

    for (int i = 0; i < numOuts; ++i)
    {
      clap_audio_port_info_t info;
      _plugin->_ext._audioports->get(_plugin->_plugin, i, false, &info);
      if (static_cast<uint32_t>(Vst::SpeakerArr::getChannelCount(outputs[i])) != info.channel_count)
        return kResultFalse;
    }
  }

  return super::setBusArrangements(inputs, numIns, outputs, numOuts);
}

tresult PLUGIN_API ClapAsVst3::getBusArrangement(Vst::BusDirection dir, int32 index,
                                                 Vst::SpeakerArrangement &arr)
{
  return super::getBusArrangement(dir, index, arr);
}

tresult PLUGIN_API ClapAsVst3::setComponentState(IBStream * /*state*/)
{
  // this should satisfy Hosts that want to be satisfied
  return kResultOk;
}

IPlugView *PLUGIN_API ClapAsVst3::createView(FIDString /*name*/)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  if (_plugin->_ext._gui)
  {
    clearContextMenu();
    if (_wrappedview == nullptr)
    {
      _wrappedview = new WrappedView(
          _plugin->_plugin, _plugin->_ext._gui, [this]() { clearContextMenu(); },
          [this](bool everCreated)
          {
            if (everCreated)
            {
#if LIN
              // the host calls the destructor, the wrapper just removes its pointer
              detachTimers(_wrappedview->getRunLoop());
              detachPosixFD(_wrappedview->getRunLoop());
              _iRunLoop = nullptr;

              // the editor is going away, and with it the only main thread the
              // host was ever going to hand us -- wake the helper back up
              os::idleSourceChanged();
#endif

              clearContextMenu();
            }
            this->_wrappedview = nullptr;
          },
          [this]()
          {

#if LIN
            if (auto *const runLoop = _wrappedview->getRunLoop())
            {
              attachTimers(runLoop);
              attachPosixFD(runLoop);
            }
            else if (_iRunLoop)
            {
              // the host took the frame back but kept the view: unregister
              // while the old run loop is still alive, then hand the idle back
              // to the helper thread
              detachTimers(_iRunLoop);
              detachPosixFD(_iRunLoop);
              _iRunLoop = nullptr;
              os::idleSourceChanged();
            }
#else
            (void)this;  // silence warning on non-linux
#endif
          });
    }
    return _wrappedview;
  }
  return nullptr;
}

tresult PLUGIN_API ClapAsVst3::getParamStringByValue(Vst::ParamID id, Vst::ParamValue valueNormalized,
                                                     Vst::String128 string)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  auto param = (Vst3Parameter *)this->getParameterObject(id);
  if (!param) return kResultFalse;  // the plugin may have removed it
  auto val = param->asClapValue(valueNormalized);

  if (param->getInfo().flags & Vst::ParameterInfo::kIsProgramChange)
  {
    std::string program("Program ");
    // MIDI programs count from 1, as in the program list of the channel's unit
    program.append(std::to_string((int)val + (param->isMidi ? 1 : 0)));
    UString wrapper(&string[0], str16BufferSize(Steinberg::Vst::String128));

    wrapper.assign(program.c_str(), (Steinberg::int32)(program.size() + 1));
    return kResultOk;
  }

  if (param->isWrapperOwned())
  {
    auto r = std::to_string((int)val);

    // usually we try to avoid UString assignment, but here it is okay.
    UString wrapper(&string[0], str16BufferSize(Steinberg::Vst::String128));

    wrapper.assign(r.c_str(), (Steinberg::int32)(r.size() + 1));

    return kResultOk;
  }

  char outbuf[128];
  memset(outbuf, 0, sizeof(outbuf));

  auto raise = _plugin->AlwaysMainThread();
  if (this->_plugin->_ext._params->value_to_text(_plugin->_plugin, param->id, val, outbuf, 127))
  {
    utf8_to_utf16l(outbuf, (uint16_t *)&string[0], str16BufferSize(Steinberg::Vst::String128));

    return kResultOk;
  }
  return super::getParamStringByValue(id, valueNormalized, string);
}

tresult PLUGIN_API ClapAsVst3::getParamValueByString(Vst::ParamID id, Vst::TChar *string,
                                                     Vst::ParamValue &valueNormalized)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  auto param = (Vst3Parameter *)this->getParameterObject(id);
  if (!param) return kResultFalse;  // the plugin may have removed it
  Steinberg::String m(string);
  char inbuf[128];
  m.copyTo8(inbuf, 0, 128);
  double out = 0.;
  if (param->isWrapperOwned())
  {
    return Steinberg::kResultFalse;
  }
  auto raise = _plugin->AlwaysMainThread();
  if (this->_plugin->_ext._params->text_to_value(_plugin->_plugin, param->id, inbuf, &out))
  {
    valueNormalized = param->asVst3Value(out);
    return kResultOk;
  }
  return Steinberg::kResultFalse;
}

tresult PLUGIN_API ClapAsVst3::activateBus(Vst::MediaType type, Vst::BusDirection dir, int32 index,
                                           TBool state)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  return super::activateBus(type, dir, index, state);
}

tresult PLUGIN_API ClapAsVst3::setIoMode(Vst::IoMode mode)
{
#if 0  // disabled for now
  // since there is always the override in setupProcessing, setting the mode here
  // does not make much sense - even for a VST3
  // so for now this stays kUnimplemented until we find a proper use case

  auto rext = _plugin->_ext._render;

  if (rext)
  {
    auto mainthread = _plugin->AlwaysMainThread();

    bool realtime_only = rext->has_hard_realtime_requirement(_plugin->_plugin);
    switch (mode)
    {
      case Vst::kOfflineProcessing:
        if (realtime_only) return kResultFalse;
        return (rext->set(_plugin->_plugin, CLAP_RENDER_OFFLINE)) ? kResultOk : kResultFalse;
        break;
      case Vst::kSimple:
      case Vst::kAdvanced:
        // both does not make any difference
        return (rext->set(_plugin->_plugin, CLAP_RENDER_REALTIME)) ? kResultOk : kResultFalse;
        break;
      default:
        return kNotImplemented;
    }
  }
#endif
  return super::setIoMode(mode);
}

//-----------------------------------------------------------------------------

tresult PLUGIN_API ClapAsVst3::setComponentHandler(Vst::IComponentHandler *handler)
{
  // [main-thread] -- must not run while the Linux helper thread is inside this
  // plug-in's idle. \see _mainThreadLock
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  componentHandler3.reset();

  // the base class extracts IComponentHandler and IComponentHandler2
  auto result = super::setComponentHandler(handler);
  // but for context menus IComponentHandler3 is needed, so it is being retrieved here.
  if (componentHandler && result == kResultOk)
  {
    this->componentHandler->queryInterface(Vst::IComponentHandler3::iid, (void **)&componentHandler3);
  }

  return result;
}

//-----------------------------------------------------------------------------

tresult PLUGIN_API ClapAsVst3::getMidiControllerAssignment(int32 busIndex, int16 channel,
                                                           Vst::CtrlNumber midiControllerNumber,
                                                           Vst::ParamID &id /*out*/)
{
  // The first event bus only. A host may ask for channels the plugin did not declare,
  // and those have no parameters.
  if (busIndex != 0 || channel < 0 || channel >= _numMidiChannels) return kResultFalse;
  if (midiControllerNumber < 0 || midiControllerNumber >= Vst::kCountCtrlNumber) return kResultFalse;

  id = _IMidiMappingIDs[channel][midiControllerNumber];
  return kResultTrue;
}

//----from IPrefetchableSupport--------------------------------
// A plugin with a hard realtime requirement, such as one driving external hardware,
// cannot be processed ahead of playback; ASIO-Guard in Cubase would otherwise do so.
tresult PLUGIN_API ClapAsVst3::getPrefetchableSupport(Vst::PrefetchableSupport &prefetchable)
{
  // [UI-thread]
  std::lock_guard<std::recursive_mutex> mainThreadGuard(_mainThreadLock);
  if (!_plugin || !_plugin->_ext._render)
  {
    return kNotImplemented;
  }
  prefetchable = _plugin->_ext._render->has_hard_realtime_requirement(_plugin->_plugin)
                     ? Vst::kIsNeverPrefetchable
                     : Vst::kIsYetPrefetchable;
  return kResultOk;
}

//----from IInfoListener--------------------------------------
tresult PLUGIN_API ClapAsVst3::setChannelContextInfos(Vst::IAttributeList *list /*in*/)
{
  if (!_plugin->_ext._trackinfo) return kResultFalse;
  if (!_trackInfo) _trackInfo = std::make_unique<clap_track_info_t>();
  _trackInfo->flags = 0;

  int64_t color = 0;
  if (list->getInt(Vst::ChannelContext::kChannelColorKey, color) == kResultOk)
  {
    _trackInfo->flags |= CLAP_TRACK_INFO_HAS_TRACK_COLOR;
    _trackInfo->color = clap_color{
        Vst::ChannelContext::GetAlpha((uint32_t)color), Vst::ChannelContext::GetRed((uint32_t)color),
        Vst::ChannelContext::GetGreen((uint32_t)color), Vst::ChannelContext::GetBlue((uint32_t)color)};
  }

  Steinberg::Vst::TChar name[CLAP_NAME_SIZE];
  if (list->getString(Vst::ChannelContext::kChannelNameKey, name, sizeof(name)) == kResultOk)
  {
    _trackInfo->flags |= CLAP_TRACK_INFO_HAS_TRACK_NAME;
    Steinberg::String(name, CLAP_NAME_SIZE).copyTo8(_trackInfo->name, 0, CLAP_NAME_SIZE);
  }

  _plugin->_ext._trackinfo->changed(_plugin->_plugin);
  return kResultOk;
}

#if 1
//----from INoteExpressionController-------------------------
/** Returns number of supported note change types for event bus index and channel. */
int32 ClapAsVst3::getNoteExpressionCount(int32 busIndex, int16 channel)
{
  if (busIndex == 0 && channel >= 0 && channel < _numMidiChannels)
  {
    return _noteExpressions.getNoteExpressionCount();
  }
  return 0;
}

/** Returns note change type info. */
tresult ClapAsVst3::getNoteExpressionInfo(int32 busIndex, int16 channel, int32 noteExpressionIndex,
                                          Vst::NoteExpressionTypeInfo &info /*out*/)
{
  if (busIndex == 0 && channel >= 0 && channel < _numMidiChannels)
  {
    return _noteExpressions.getNoteExpressionInfo(noteExpressionIndex, info);
  }
  return Steinberg::kResultFalse;
}

/** Gets a user readable representation of the normalized note change value. */
tresult ClapAsVst3::getNoteExpressionStringByValue(int32 /*busIndex*/, int16 /*channel*/,
                                                   Vst::NoteExpressionTypeID id,
                                                   Vst::NoteExpressionValue valueNormalized /*in*/,
                                                   Vst::String128 string /*out*/)
{
  return _noteExpressions.getNoteExpressionStringByValue(id, valueNormalized, string);
}

/** Converts the user readable representation to the normalized note change value. */
tresult ClapAsVst3::getNoteExpressionValueByString(int32 /*busIndex*/, int16 /*channel*/,
                                                   Vst::NoteExpressionTypeID id,
                                                   const Vst::TChar *string /*in*/,
                                                   Vst::NoteExpressionValue &valueNormalized /*out*/)
{
  return _noteExpressions.getNoteExpressionValueByString(id, string, valueNormalized);
}

#endif

tresult ClapAsVst3::getUnitByBus(Vst::MediaType type, Vst::BusDirection dir, int32 busIndex,
                                 int32 channel, Vst::UnitID &unitId /*out*/)
{
  if (type == Vst::MediaTypes::kEvent && dir == Vst::BusDirections::kInput)
  {
    if (busIndex == 0)
    {
      if ((channel >= 0) && (channel < (Steinberg::int32)_MIDIUnits.size()))
      {
        unitId = _MIDIUnits[channel];
        return kResultTrue;
      }
    }
  }
  return kResultFalse;
}

tresult ClapAsVst3::executeMenuItem(int32 tag)
{
  return kResultOk;
}

ARAFactoryPtr PLUGIN_API ClapAsVst3::getFactory()
{
  LOGDETAIL("-> ARA::IPlugInEntryPoint::getFactory");
  if (_plugin && _plugin->_ext._ara)
  {
    return _plugin->_ext._ara->get_factory(_plugin->_plugin);
  }
  return nullptr;
}

ARAPlugInExtensionInstancePtr PLUGIN_API
ClapAsVst3::bindToDocumentController(ARADocumentControllerRef documentControllerRef)
{
  LOGDETAIL("-> ARA::IPlugInEntryPoint::bindToDocumentController (deprecated, ARA 1 host)");
  // ARA 1 hosts use every instance as playback renderer, edit renderer and editor view,
  // so this is bindToDocumentControllerWithRoles() with those three roles (see aravst3.h)
  constexpr ARAPlugInInstanceRoleFlags allRoles =
      kARAPlaybackRendererRole | kARAEditorRendererRole | kARAEditorViewRole;
  return bindToDocumentControllerWithRoles(documentControllerRef, allRoles, allRoles);
}

ARAPlugInExtensionInstancePtr PLUGIN_API ClapAsVst3::bindToDocumentControllerWithRoles(
    ARADocumentControllerRef documentControllerRef, ARAPlugInInstanceRoleFlags knownRoles,
    ARAPlugInInstanceRoleFlags assignedRoles)
{
  LOGDETAIL("-> ARA::IPlugInEntryPoint2::bindToDocumentControllerWithRoles");
  if (_plugin && _plugin->_ext._ara)
  {
    return _plugin->_ext._ara->bind_to_document_controller(_plugin->_plugin, documentControllerRef,
                                                           knownRoles, assignedRoles);
  }
  return nullptr;
}

// The last resort, for a port that says nothing about its layout: guess from the channel
// count. Every count that is shared by more than one layout is a guess that can be wrong -
// which is why a port that does say something (see speakerArrangementFor) is asked first.
static Vst::SpeakerArrangement speakerArrFromChannelCount(uint32_t channel_count)
{
  switch (channel_count)
  {
    case 0:
      return Vst::SpeakerArr::kEmpty;
    case 1:
      return Vst::SpeakerArr::kMono;
    case 2:
      return Vst::SpeakerArr::kStereo;
    case 5:
      return Vst::SpeakerArr::k50;
    case 6:
      return Vst::SpeakerArr::k51;
    case 7:
      return Vst::SpeakerArr::k70Cine;
    case 8:
      return Vst::SpeakerArr::k71Cine;
    default:
      // a SpeakerArrangement can hold at most 64 channels
      if (channel_count > 64)
      {
        return Vst::SpeakerArr::kEmpty;
      }
      if (channel_count == 64)
      {
        return ~Vst::SpeakerArrangement{0};
      }
      // bitmask with channel_count bits set
      return (Vst::SpeakerArrangement{1} << channel_count) - 1;
  }
}

Vst::SpeakerArrangement ClapAsVst3::speakerArrangementFor(uint32_t index,
                                                          const clap_audio_port_info_t *info,
                                                          bool is_input)
{
  const auto *port_type = info->port_type;

  if (port_type && info->channel_count > 0)
  {
    if (!strcmp(port_type, CLAP_PORT_MONO) && info->channel_count == 1)
    {
      return Vst::SpeakerArr::kMono;
    }
    if (!strcmp(port_type, CLAP_PORT_STEREO) && info->channel_count == 2)
    {
      return Vst::SpeakerArr::kStereo;
    }

    // a plugin that implements clap.surround states its own channel map, which is the only
    // way the host can be told which channel is the centre, the LFE or a height channel
    if (!strcmp(port_type, CLAP_PORT_SURROUND) && _plugin->_ext._surround)
    {
      std::vector<uint8_t> map(info->channel_count);
      auto mapped = _plugin->_ext._surround->get_channel_map(_plugin->_plugin, is_input, index,
                                                             map.data(), info->channel_count);
      if (mapped == info->channel_count)
      {
        auto arr = Clap::Vst3Channels::arrangementFromChannelMap(map.data(), mapped);
        if (arr != Vst::SpeakerArr::kEmpty)
        {
          return arr;
        }
        LOGINFO(
            "[clap-wrapper] the channel map of {} port {} has no VST3 arrangement, falling back to "
            "the channel count",
            is_input ? "input" : "output", index);
      }
    }

    if (!strcmp(port_type, CLAP_PORT_AMBISONIC) && _plugin->_ext._ambisonic)
    {
      clap_ambisonic_config_t config{};
      if (_plugin->_ext._ambisonic->get_config(_plugin->_plugin, is_input, index, &config))
      {
        auto arr = Clap::Vst3Channels::arrangementFromAmbisonicConfig(config, info->channel_count);
        if (arr != Vst::SpeakerArr::kEmpty)
        {
          return arr;
        }
      }
    }
  }

  // no port type, a type this wrapper cannot express, or a plugin that does not back its
  // port type with the matching extension: the channel count is all that is left
  return speakerArrFromChannelCount(info->channel_count);
}

void ClapAsVst3::addAudioBusFrom(uint32_t index, const clap_audio_port_info_t *info, bool is_input)
{
  auto spk = speakerArrangementFor(index, info, is_input);

  auto bustype = Vst::BusTypes::kMain;  // actually, everything is main, except
  if (is_input && !(info->flags & CLAP_AUDIO_PORT_IS_MAIN))
  {
    // only inputs can be sidechains, everything that is not the MAIN bus is a sidechain
    bustype = Vst::BusTypes::kAux;
  }

  // bool supports64bit = (info->flags & CLAP_AUDIO_PORT_SUPPORTS_64BITS);
  Steinberg::char16 name16[256];
  // str8tostr16 writes to position n to terminate, so don't overflow

  // Steinberg::str8ToStr16(&name16[0], info->name, 255);
  utf8_to_utf16l(info->name, (uint16_t *)name16, 255);
  if (is_input)
  {
    addAudioInput(name16, spk, bustype, Vst::BusInfo::kDefaultActive);
  }
  else
  {
    addAudioOutput(name16, spk, bustype, Vst::BusInfo::kDefaultActive);
  }
}

void ClapAsVst3::addMIDIBusFrom(const clap_note_port_info_t *info, uint32_t index, bool is_input)
{
  // Input can be handed over as CLAP notes or as MIDI 1.0. Output is taken from MIDI 2.0
  // as well, reduced to what VST3 has.
  uint32_t usable = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE;
  if (!is_input) usable |= CLAP_NOTE_DIALECT_MIDI2;

  if (info->supported_dialects & usable)
  {
    uint32_t numchannels = maxMidiChannels;
    if (_vst3specifics)
    {
      numchannels =
          (std::min)(_vst3specifics->getNumMIDIChannels(_plugin->_plugin, index), maxMidiChannels);
    }

    Steinberg::char16 name16[256];
    // str8tostr16 writes to position n to terminate, so don't overflow
    // Steinberg::str8ToStr16(&name16[0], info->name, 255);
    utf8_to_utf16l(info->name, (uint16_t *)name16, 255);
    if (is_input)
    {
      addEventInput(name16, numchannels, Vst::BusTypes::kMain, Vst::BusInfo::kDefaultActive);
    }
    else
    {
      addEventOutput(name16, numchannels, Vst::BusTypes::kMain, Vst::BusInfo::kDefaultActive);
    }
  }
}

void ClapAsVst3::updateAudioBusses()
{
  for (auto i = 0U; i < audioInputs.size(); ++i)
  {
    _processAdapter->activateAudioBus(Vst::kInput, i, audioInputs[i]->isActive());
  }
  for (auto i = 0U; i < audioOutputs.size(); ++i)
  {
    _processAdapter->activateAudioBus(Vst::kOutput, i, audioOutputs[i]->isActive());
  }
}

static std::vector<std::string> split(const std::string &s, char delimiter)
{
  std::vector<std::string> tokens;
  std::string token;
  std::istringstream tokenStream(s);
  while (std::getline(tokenStream, token, delimiter))
  {
    tokens.push_back(token);
  }
  return tokens;
}

Vst::UnitID ClapAsVst3::getOrCreateUnitInfo(const char *modulename)
{
  // lookup the modulename fast and return the unitID
  auto loc = _moduleToUnit.find(modulename);
  if (loc != _moduleToUnit.end())
  {
    return loc->second;
  }

  // a leading `/`is wrong
  while (modulename[0] == '/')
  {
    modulename++;
  }

  // the module name is not yet present as unit, so
  // we will ensure that it is being created one by one
  auto path = split(modulename, '/');
  std::string curpath;
  Vst::UnitID id = Vst::kRootUnitId;  // there is already a root element
  size_t i = 0;
  while (path.size() > i)
  {
    loc = _moduleToUnit.find(path[i]);
    if (loc != _moduleToUnit.end())
    {
      if (!curpath.empty())
      {
        curpath.append("/");
      }
      curpath.append(path[i]);
      id = loc->second;
      ++i;
    }
    else
    {
      Steinberg::Vst::String128 name;
      std::string u8name(path[i]);
      if (stringconv::convert(u8name, name))
      {
        auto newid = static_cast<Steinberg::int32>(units.size());
        auto *newunit = new Vst::Unit(name, newid, id);  // a new unit without a program list
        addUnit(newunit);
        _moduleToUnit[u8name] = newid;
        id = newid;
      }
      ++i;
    }
  }
  return id;
}

// Clap::IHost

void ClapAsVst3::setupWrapperSpecifics(const clap_plugin_t *plugin)
{
  _useIMidiMapping = checkMIDIDialectSupport();

  _vst3specifics = (clap_plugin_as_vst3_t *)plugin->get_extension(plugin, CLAP_PLUGIN_AS_VST3);
  if (_vst3specifics)
  {
    _numMidiChannels = static_cast<uint8_t>(
        (std::min)(_vst3specifics->getNumMIDIChannels(_plugin->_plugin, 0), maxMidiChannels));
    _expressionmap = _vst3specifics->supportedNoteExpressions(_plugin->_plugin);
  }
}

bool ClapAsVst3::checkMIDIDialectSupport()
{
  // check if the plugin supports noteports and if one of the note ports supports MIDI dialect
  // MPE is plain MIDI 1.0 as well, with a meaning to its channels
  if (auto noteports = _plugin->_ext._noteports; noteports)
  {
    auto numMIDIInputs = noteports->count(_plugin->_plugin, true);
    for (uint32_t i = 0; i < numMIDIInputs; ++i)
    {
      clap_note_port_info_t info;
      if (noteports->get(_plugin->_plugin, i, true, &info))
      {
        if (info.supported_dialects & (CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE))
        {
          return true;
        }
      }
    }
  }

  return false;
}

void ClapAsVst3::setupAudioBusses(const clap_plugin_t *plugin,
                                  const clap_plugin_audio_ports_t *audioports)
{
  if (!audioports) return;

  // removeAudioBusses() destroys the bus objects and with them the activation
  // states the host has set via activateBus - freshly created busses are
  // always inactive. Remember the states so busses that persist across the
  // rebuild (by index) keep them.
  std::vector<bool> inputsActive, outputsActive;
  inputsActive.reserve(audioInputs.size());
  outputsActive.reserve(audioOutputs.size());
  for (auto i = 0U; i < audioInputs.size(); ++i)
  {
    inputsActive.push_back(audioInputs[i]->isActive());
  }
  for (auto i = 0U; i < audioOutputs.size(); ++i)
  {
    outputsActive.push_back(audioOutputs[i]->isActive());
  }

  removeAudioBusses();

  auto numAudioInputs = audioports->count(plugin, true);
  auto numAudioOutputs = audioports->count(plugin, false);

  fprintf(stderr, "\tAUDIO in: %d, out: %d\n", (int)numAudioInputs, (int)numAudioOutputs);

  for (decltype(numAudioInputs) i = 0; i < numAudioInputs; ++i)
  {
    clap_audio_port_info_t info;
    if (audioports->get(plugin, i, true, &info))
    {
      addAudioBusFrom(static_cast<uint32_t>(i), &info, true);
    }
  }
  for (decltype(numAudioOutputs) i = 0; i < numAudioOutputs; ++i)
  {
    clap_audio_port_info_t info;
    if (audioports->get(plugin, i, false, &info))
    {
      addAudioBusFrom(static_cast<uint32_t>(i), &info, false);
    }
  }

  for (auto i = 0U; i < audioInputs.size() && i < inputsActive.size(); ++i)
  {
    audioInputs[i]->setActive(inputsActive[i]);
  }
  for (auto i = 0U; i < audioOutputs.size() && i < outputsActive.size(); ++i)
  {
    audioOutputs[i]->setActive(outputsActive[i]);
  }
}

void ClapAsVst3::setupMIDIBusses(const clap_plugin_t *plugin, const clap_plugin_note_ports_t *noteports)
{
  if (!noteports) return;
  auto numMIDIInPorts = noteports->count(plugin, true);
  auto numMIDIOutPorts = noteports->count(plugin, false);

  // fprintf(stderr, "\tMIDI in: %d, out: %d\n", (int)numMIDIInPorts, (int)numMIDIOutPorts);

  std::vector<clap_note_port_info_t> inputs;
  std::vector<clap_note_port_info_t> outputs;

  inputs.resize(numMIDIInPorts);
  outputs.resize(numMIDIOutPorts);

  for (decltype(numMIDIInPorts) i = 0; i < numMIDIInPorts; ++i)
  {
    clap_note_port_info_t info;
    if (noteports->get(plugin, i, true, &info))
    {
      // all input goes to the first port, so that is the one that decides
      if (i == 0)
      {
        _inputDialects = info.supported_dialects;
        _preferredInputDialect = info.preferred_dialect;
      }
      addMIDIBusFrom(&info, i, true);
    }
  }
  for (decltype(numMIDIOutPorts) i = 0; i < numMIDIOutPorts; ++i)
  {
    clap_note_port_info_t info;
    if (noteports->get(plugin, i, false, &info))
    {
      addMIDIBusFrom(&info, i, false);
    }
  }
}

// params may be null: a CLAP without parameters still gets the IMidiMapping parameters,
// note expressions and presets.
void ClapAsVst3::setupParameters(const clap_plugin_t *plugin, const clap_plugin_params_t *params)
{
  // clear the units, they will be rebuild during the parameter conversion
  _moduleToUnit.clear();
  units.clear();

  // so are the program lists and the note expressions: this runs again for a rescan
  for (const auto &list : programLists)
  {
    if (list) list->removeDependent(this);
  }
  programLists.clear();
  programIndexMap.clear();
  _noteExpressions.removeAll();

  {
    Vst::UnitInfo rootInfo;
    rootInfo.id = Vst::kRootUnitId;
    rootInfo.parentUnitId = Vst::kNoParentUnitId;
    rootInfo.programListId = Vst::kNoProgramListId;
    stringconv::convert(std::string("Root"), rootInfo.name);

    auto rootUnit = new Vst::Unit(rootInfo);
    addUnit(rootUnit);
  }

  auto numparams = params ? params->count(plugin) : 0;
  parameters.removeAll();
  this->parameters.init(numparams);
  for (decltype(numparams) i = 0; i < numparams; ++i)
  {
    clap_param_info info;
    if (params->get_info(plugin, i, &info))
    {
      auto p = Vst3Parameter::create(
          &info, [&](const char *modstring) { return this->getOrCreateUnitInfo(modstring); });
      // auto p = Vst3Parameter::create(&info,nullptr);
      p->param_index_for_clap_get_info = i;
      parameters.addParameter(p);
    }
  }

  if (_useIMidiMapping)
  {
    // find free tags for IMidiMapping
    Vst::ParamID x = 0xb00000;
    _IMidiMappingEasy = true;
    _MIDIUnits.clear();

    for (uint8_t channel = 0; channel < _numMidiChannels; channel++)
    {
      // the unit for that channel
      Vst::UnitInfo midiUnitInfo;

      midiUnitInfo.id = (decltype(midiUnitInfo.id))units.size();
      midiUnitInfo.parentUnitId = 0;  // parented in the root unit
      midiUnitInfo.programListId = Vst::kNoProgramListId;

      auto name = fmt::format("MIDI Channel {}", channel + 1);

      stringconv::convert(name, midiUnitInfo.name);

      for (int i = 0; i < Vst::ControllerNumbers::kCountCtrlNumber; ++i)
      {
        while (parameters.getParameter(x))
        {
          // if this happens there is a index clash between the parameter ids
          // and the ones reserved for the IMidiMapping
          _IMidiMappingEasy = false;
          x++;
        }
        auto p = Vst3Parameter::create(0, channel, i, x);
        p->setUnitID(midiUnitInfo.id);
        parameters.addParameter(p);
        _IMidiMappingIDs[channel][i] = x++;
      }
      // if (false)
      {
        // program change parameter
        while (parameters.getParameter(x))
        {
          // if this happens there is a index clash between the parameter ids
          // and the ones reserved for the IMidiMapping
          _IMidiMappingEasy = false;
          x++;
        }
        auto p = Vst3Parameter::create(0, channel, Vst::ControllerNumbers::kCtrlProgramChange, x);

        p->setUnitID(midiUnitInfo.id);
        _MIDIUnits.emplace_back(midiUnitInfo.id);

        parameters.addParameter(p);

        auto programlist = new Steinberg::Vst::ProgramList(STR16("Program Changes"), x, midiUnitInfo.id);
        for (int pc = 0; pc < 128; ++pc)
        {
          auto programname = fmt::format("Program {}", pc + 1);

          programlist->addProgram(stringconv::convert(programname).c_str());
        }
        this->addProgramList(programlist);

        auto newUnit = new Vst::Unit(midiUnitInfo);

        addUnit(newUnit);

        // the programlist ID is actually the parameter ID
        newUnit->setProgramListID(x);

        //_IMidiMappingIDs[channel][Vst::ControllerNumbers::kCtrlProgramChange] = x++;
        x++;
      }
    }
  }

  // setting up noteexpression
  // no units: the SDK writes them over the short title, even if they are empty

  if (_expressionmap & clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_VOLUME)
    _noteExpressions.addNoteExpressionType(
        new Vst::NoteExpressionType(Vst::NoteExpressionTypeIDs::kVolumeTypeID, S16("Volume"), S16("Vol"),
                                    nullptr, 0, 0.25 /* 0 dB */, 0., 1., 0, 0));
  if (_expressionmap & clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_PAN)

    _noteExpressions.addNoteExpressionType(new Vst::NoteExpressionType(
        Vst::NoteExpressionTypeIDs::kPanTypeID, S16("Panorama"), S16("Pan"), nullptr, 0, nullptr, 0));

  if (_expressionmap & clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_TUNING)
    _noteExpressions.addNoteExpressionType(new Vst::NoteExpressionType(
        Vst::NoteExpressionTypeIDs::kTuningTypeID, S16("Tuning"), S16("Tun"), nullptr, 0, nullptr, 0));

  if (_expressionmap & clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_VIBRATO)
    _noteExpressions.addNoteExpressionType(
        new Vst::NoteExpressionType(Vst::NoteExpressionTypeIDs::kVibratoTypeID, S16("Vibrato"),
                                    S16("Vibr"), nullptr, 0, nullptr, 0));

  if (_expressionmap & clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_EXPRESSION)
    _noteExpressions.addNoteExpressionType(
        new Vst::NoteExpressionType(Vst::NoteExpressionTypeIDs::kExpressionTypeID, S16("Expression"),
                                    S16("Expr"), nullptr, 0, nullptr, 0));

  if (_expressionmap & clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_BRIGHTNESS)
    _noteExpressions.addNoteExpressionType(
        new Vst::NoteExpressionType(Vst::NoteExpressionTypeIDs::kBrightnessTypeID, S16("Brightness"),
                                    S16("Brit"), nullptr, 0, nullptr, 0));

  // PRESSURE is handled by IMidiMapping (-> Polypressure)

  setupPresets();
}

// ----------------------------------------------------------------------------
// clap.preset-load, published to the host as a VST3 program list
// ----------------------------------------------------------------------------
void ClapAsVst3::setupPresets()
{
  _presetParamId = Vst::kNoParamId;
  _presetUnitId = Vst::kRootUnitId;

  // setupParameters() can run more than once, and the index is shared and
  // long-lived - drop any listener from a previous pass rather than stack one.
  if (_presetIndex && _presetIndexToken)
  {
    _presetIndex->removeCompletionListener(_presetIndexToken);
    _presetIndexToken = 0;
  }

  // No point offering a list the plugin could not load from.
  if (!_plugin || !_plugin->supportsPresetLoad()) return;

  // Shared per module: the crawl is expensive and its result is identical for
  // every instance of the same plugin.
  if (!_presetIndex)
  {
    const auto *descriptor = _library->plugins[_libraryIndex];
    _presetIndex = Clap::PresetIndex::forPlugin(_library, descriptor->id ? descriptor->id : "");
  }
  if (!_presetIndex) return;  // the plugin has no preset-discovery factory

  // A free tag, away from both the CLAP parameter ids and the block the
  // IMidiMapping parameters reserve at 0xb00000.
  Vst::ParamID id = 0xc00000;
  while (parameters.getParameter(id)) ++id;

  // Created whatever the crawl has found, and never waited for: the parameter
  // count must not change once the component is active (the process adapter
  // holds a raw pointer into the container), so onIdle() grows it in place.
  // Only a completed crawl is published; a mid-crawl size is a fragment.
  const auto presetCount = _presetIndex->isComplete() ? _presetIndex->size() : 0;

  auto *selector = Vst3Parameter::createPresetSelector(id, (int32_t)presetCount);

  // The program list goes on the ROOT unit, and the selector with it. Not a
  // unit of its own: a host reads the root unit's programListId to find "the
  // plugin's programs" - that is what the SDK's mda sample does
  // (mdaBaseController.cpp: uinfo.id = kRootUnitId; uinfo.programListId =
  // kPresetParam) and what againcontroller.cpp means by "create root only if
  // you want to use the programListId". Hung off a child unit instead, the
  // list validates perfectly and Cubase shows nothing.
  selector->setUnitID(Vst::kRootUnitId);
  parameters.addParameter(selector);

  // units[0] is the root unit setupParameters() created just above. Setting
  // the id on the Unit object rather than rebuilding it is how the
  // IMidiMapping block already does it (newUnit->setProgramListID).
  if (!units.empty()) units.at(0)->setProgramListID((Vst::ProgramListID)id);

  _presetParamId = id;
  _presetUnitId = Vst::kRootUnitId;

  // The crawl may already be done - addCompletionListener() calls straight
  // back in that case, which is why _presetParamId is set before this.
  _presetIndexToken = _presetIndex->addCompletionListener([this]() { onPresetIndexComplete(); });
}

Vst3Parameter *ClapAsVst3::presetSelector() const
{
  if (_presetParamId == Vst::kNoParamId) return nullptr;
  return static_cast<Vst3Parameter *>(parameters.getParameter(_presetParamId));
}

void ClapAsVst3::onPresetIndexComplete()
{
  // Called from the index's crawl thread. Nothing that talks to the host may
  // happen here; onIdle() picks this up on the main thread.
  _presetListChanged.store(true);
}

void ClapAsVst3::onRequestPresetLoad(size_t presetIndex)
{
  // Audio thread. Record and return - see the member's comment on coalescing.
  //
  // A value equal to the one already in effect is not a request: the
  // parameter stream carries the selector's value, not its edges, and acting
  // on every arrival makes loading a preset a permanent state of reloading it
  // (\see _presetIndexInEffect).
  // Neither is the first value to arrive after a state load, whatever it says.
  // The state is the newer fact about what the plug-in holds; the selector is
  // a label on where that content started, and a host restoring a project
  // hands back the label it stored with it. Obeying that reloads the preset
  // over everything the project just restored. So adopt the value as the one
  // in effect and load nothing - an actual move by the user still names
  // something else, and is still obeyed. \see setState().
  //
  // The cost, stated plainly: on a host that sends this parameter only when it
  // changes rather than in every process block, nothing arrives to be adopted
  // until the user picks a preset, and that first pick is spent on the adopt.
  // A second pick loads. That is the lesser of the two - the alternative
  // reloads the saved preset over every restored project, on every host that
  // streams, every time.
  //
  // Decide and publish in one compare-exchange: setState() can arm at any
  // moment here, and a failed exchange re-decides against the armed value.
  const auto requested = static_cast<int64_t>(presetIndex);
  auto current = _presetLoadRequest.load();
  for (;;)
  {
    if (current == kAdoptNextPresetValue)
    {
      if (!_presetLoadRequest.compare_exchange_weak(current, kNoPresetRequest)) continue;
      _presetIndexInEffect.store(requested, std::memory_order_relaxed);
      return;
    }

    if (requested == _presetIndexInEffect.load(std::memory_order_relaxed))
    {
      return;
    }

    // `current` is kNoPresetRequest or an earlier request this one coalesces.
    if (_presetLoadRequest.compare_exchange_weak(current, requested)) return;
  }
}

void ClapAsVst3::preset_loaded(uint32_t locationKind, const char *location, const char *loadKey)
{
  // The plugin loaded a preset - the one onIdle() asked for, or one of its own
  // accord (its own UI, most likely). Move the selector so the host's program
  // display follows, but only if the preset is one this wrapper actually
  // indexed - a plugin can load from places we never crawled, and there is no
  // slot to point at for those.
  if (!_presetIndex || _presetParamId == Vst::kNoParamId) return;

  size_t index = 0;
  if (!_presetIndex->indexOf(locationKind, location, loadKey, index)) return;

  auto *param = presetSelector();
  if (!param) return;

  _presetIndexInEffect.store(static_cast<int64_t>(index), std::memory_order_relaxed);

  // The index is from the live list, which can be ahead of what the selector
  // publishes; an index past stepCount normalizes above 1.0. onIdle() moves the
  // selector to _presetIndexInEffect once the list has grown to include it.
  if (index >= static_cast<size_t>(param->presetCount())) return;

  moveSelectorTo(*param, index);
}

void ClapAsVst3::moveSelectorTo(Vst3Parameter &param, size_t index)
{
  // [main-thread] index must be within what the selector publishes.
  const auto normalized = param.asVst3Value(static_cast<double>(index));
  if (param.getNormalized() == normalized)
  {
    // Already where the host put it, which is the usual case: this is the
    // confirmation of a load the host itself asked for. Reporting it as an
    // edit is what a host hands back as a fresh program change.
    return;
  }

  param.setNormalized(normalized);
  if (componentHandler)
  {
    // Bracketed, like any value a plugin originates: an unbracketed
    // performEdit() is a change a host cannot attribute to a gesture, and the
    // ones that record it leave the parameter latched in touch mode.
    componentHandler->beginEdit(_presetParamId);
    componentHandler->performEdit(_presetParamId, normalized);
    componentHandler->endEdit(_presetParamId);
  }
}

void ClapAsVst3::preset_load_error(uint32_t /*locationKind*/, const char * /*location*/,
                                   const char * /*loadKey*/, int32_t /*osError*/, const char *msg)
{
  // VST3 has no channel for this. Log it so it is at least discoverable; the
  // plugin has already been told, and it is the one with a UI to say so in.
  if (_plugin) _plugin->log(CLAP_LOG_WARNING, msg ? msg : "preset load failed");
}

Steinberg::int32 PLUGIN_API ClapAsVst3::getProgramListCount()
{
  return super::getProgramListCount() + (_presetParamId != Vst::kNoParamId ? 1 : 0);
}

Steinberg::tresult PLUGIN_API ClapAsVst3::getProgramListInfo(Steinberg::int32 listIndex,
                                                             Vst::ProgramListInfo &info)
{
  const auto inherited = super::getProgramListCount();
  if (listIndex < inherited) return super::getProgramListInfo(listIndex, info);

  if (_presetParamId == Vst::kNoParamId || listIndex != inherited) return Steinberg::kResultFalse;

  info.id = (Vst::ProgramListID)_presetParamId;
  // The slots the host will show: the selector's own stepCount+1, not the live
  // index size. If the list were the longer of the two, picking a program past
  // stepCount clamps to 1.0 and silently loads the wrong preset.
  auto *selector = presetSelector();
  info.programCount = selector ? selector->presetCount() : 0;
  stringconv::convert(std::string("Presets"), info.name);
  return Steinberg::kResultOk;
}

Steinberg::tresult PLUGIN_API ClapAsVst3::getProgramName(Vst::ProgramListID listId,
                                                         Steinberg::int32 programIndex,
                                                         Vst::String128 name)
{
  if (!isPresetProgramList(listId)) return super::getProgramName(listId, programIndex, name);

  // Bounded by what getProgramListInfo() published: mid-crawl the index knows
  // names for slots the host has not been told exist.
  auto *selector = presetSelector();
  if (!selector || programIndex < 0 || programIndex >= selector->presetCount())
    return Steinberg::kResultFalse;

  Clap::PresetEntry entry;
  if (!_presetIndex || !_presetIndex->presetAt((size_t)programIndex, entry))
    return Steinberg::kResultFalse;

  stringconv::convert(entry.displayName(), name);
  return Steinberg::kResultOk;
}

void ClapAsVst3::rebuildParameters()
{
  std::map<std::pair<uint8_t, uint8_t>, Vst::ParamValue> midiValues;
  const auto count = parameters.getParameterCount();
  for (int32 i = 0; i < count; ++i)
  {
    auto *p = static_cast<Vst3Parameter *>(parameters.getParameterByIndex(i));
    if (p->isMidi) midiValues[{p->channel, p->controller}] = p->getNormalized();
  }

  // The preset in effect, or where the selector stands if that is not known. Left at 0,
  // a host that streams the selector's value would load the first preset.
  auto preset = _presetIndexInEffect.load(std::memory_order_relaxed);
  if (auto *selector = presetSelector(); selector && preset < 0)
  {
    preset = static_cast<int64_t>(selector->asClapValue(selector->getNormalized()));
  }

  setupParameters(_plugin->_plugin, _plugin->_ext._params);

  const auto newCount = parameters.getParameterCount();
  for (int32 i = 0; i < newCount; ++i)
  {
    auto *p = static_cast<Vst3Parameter *>(parameters.getParameterByIndex(i));
    if (!p->isMidi) continue;
    if (auto it = midiValues.find({p->channel, p->controller}); it != midiValues.end())
    {
      p->setNormalized(it->second);
    }
  }
  if (auto *selector = presetSelector(); selector && preset >= 0 && preset < selector->presetCount())
  {
    selector->setNormalized(selector->asVst3Value(static_cast<double>(preset)));
  }

  // the unit the host had selected may be gone
  const auto selected = std::find_if(units.begin(), units.end(),
                                     [this](const auto &u) { return u->getID() == selectedUnit; });
  if (selected == units.end()) selectedUnit = Vst::kRootUnitId;
}

void ClapAsVst3::param_rescan(clap_param_rescan_flags flags)
{
  // A plugin may ask for a rescan from its own init(), which runs inside
  // Clap::Plugin::createInstance - before _plugin has been assigned. There is
  // nothing to rescan yet: initialize() sets the parameters up as soon as
  // createInstance returns.
  if (!_plugin) return;

  auto vstflags = 0u;
  if (flags & CLAP_PARAM_RESCAN_ALL)
  {
    rebuildParameters();
    // Everything the host knows about the parameters is void. The note expressions are
    // rebuilt too, but never differ: what the plugin supports is asked only once.
    vstflags |= Vst::RestartFlags::kParamValuesChanged | Vst::RestartFlags::kParamTitlesChanged |
                Vst::RestartFlags::kMidiCCAssignmentChanged;
  }

  vstflags |=
      ((flags & CLAP_PARAM_RESCAN_VALUES) ? (uint32_t)Vst::RestartFlags::kParamValuesChanged : 0u);
  vstflags |= ((flags & CLAP_PARAM_RESCAN_INFO)
                   ? Vst::RestartFlags::kParamValuesChanged | Vst::RestartFlags::kParamTitlesChanged
                   : 0u);

  if (vstflags == 0) return;

  // every path from here on syncs the values, which ::setState relies on -
  // keep this assignment below the early-out above
  _paramValuesSyncedDuringLoad = true;

  // update parameter values in our own tree
  syncParameterValuesFromClap();

  if ((flags & CLAP_PARAM_RESCAN_INFO) && _plugin->_ext._params)
  {
    // In this case, the name and module can also change.
    // For now, don't rebuild the unit tree with modules but
    // do rescan the name
    auto len = parameters.getParameterCount();
    for (decltype(len) i = 0; i < len; ++i)
    {
      auto p = static_cast<Vst3Parameter *>(parameters.getParameterByIndex(i));
      // The selector's index is left at 0, so get_info would otherwise rename
      // the host's program control after parameter 0.
      if (p->isWrapperOwned()) continue;
      clap_param_info_t info;
      if (_plugin->_ext._params->get_info(_plugin->_plugin, p->param_index_for_clap_get_info, &info) &&
          info.id == p->id)
      {
        str8ToStr16(p->getInfo().title, info.name, str16BufferSize(p->getInfo().title));
      }
    }
  }

  // a plugin can request a rescan from within state load(), which a host may
  // call before it hands us the component handler
  if (!this->componentHandler) return;
  this->componentHandler->restartComponent(vstflags);

  if (flags & CLAP_PARAM_RESCAN_ALL)
  {
    // units and program lists were rebuilt along with the parameters
    if (auto unitHandler = Steinberg::FUnknownPtr<Vst::IUnitHandler>(componentHandler))
    {
      const auto numLists = getProgramListCount();
      for (int32 i = 0; i < numLists; ++i)
      {
        Vst::ProgramListInfo info;
        // -1: every program in the list
        if (getProgramListInfo(i, info) == kResultOk) unitHandler->notifyProgramListChange(info.id, -1);
      }
    }
    if (auto unitHandler2 = Steinberg::FUnknownPtr<Vst::IUnitHandler2>(componentHandler))
    {
      unitHandler2->notifyUnitByBusChange();
    }
  }
}

void ClapAsVst3::param_clear(clap_id param, clap_param_clear_flags flags)
{
  // VST3 can't drop only the automations or the modulations of a parameter
  if (!_plugin || !(flags & CLAP_PARAM_CLEAR_ALL)) return;

  // The process adapter uses the container on the audio thread. CLAP requires a
  // CLAP_PARAM_RESCAN_ALL on the deactivated plugin to follow, which removes it then.
  if (_active) return;

  const Vst::ParamID vst3id = param & 0x7FFFFFFF;
  auto *removed = static_cast<Vst3Parameter *>(parameters.getParameter(vst3id));
  if (!removed || removed->isWrapperOwned()) return;

  // ParameterContainer::removeParameter() does not correct the positions it keeps for the
  // ids behind the removed one, so add the remaining parameters anew.
  std::vector<Steinberg::IPtr<Vst::Parameter>> remaining;
  const auto count = parameters.getParameterCount();
  remaining.reserve(count);
  for (int32 i = 0; i < count; ++i)
  {
    auto *p = parameters.getParameterByIndex(i);
    if (p != removed) remaining.emplace_back(p);
  }
  parameters.removeAll();
  for (auto &p : remaining)
  {
    parameters.addParameter(p.take());
  }

  // an edit still open on it would never end
  const auto gesture = std::find(_gesturedparameters.begin(), _gesturedparameters.end(), vst3id);
  if (gesture != _gesturedparameters.end())
  {
    _gesturedparameters.erase(gesture);
    onEndEdit(vst3id);
  }

  // the host hears about it with the rescan
}

// request_flush requests a defered call to flush if there is no processing
void ClapAsVst3::param_request_flush()
{
  _requestedFlush = true;
}

bool ClapAsVst3::gui_can_resize()
{
  // the plugin asks if the host can do a resize
  return (componentHandler2 != nullptr);
}

bool ClapAsVst3::gui_request_resize(uint32_t width, uint32_t height)
{
  // UIs with 65kx65k resolution are not supported
  if ((width > 0xffff) || (height > 0xffff)) return false;

  if (_main_thread_id != std::this_thread::get_id())
  {
    uint32_t newSize = ((width & 0xffff) << 16) | (height & 0xffff);
    _gui_resize_request.store(newSize);
    return true;
  }

  if (_wrappedview)
    return _wrappedview->request_resize(width, height);
  else
    return false;
}

bool ClapAsVst3::gui_request_show()
{
  if (componentHandler2) return (componentHandler2->requestOpenEditor() == kResultOk);
  return false;
}

bool ClapAsVst3::gui_request_hide()
{
  return false;
}

void ClapAsVst3::latency_changed()
{
  if (_activating)
  {
    _latencyUpdateRequested = true;
    return;
  }

  // The plug-in can call back before the host sets the component handler.
  if (this->componentHandler)
    this->componentHandler->restartComponent(Vst::RestartFlags::kLatencyChanged);
}

void ClapAsVst3::tail_changed()
{
  // Callbacks inside activate() go through the latency check there.
  if (_activating)
  {
    latency_changed();
    return;
  }

  // Check for a tail change on the UI thread.
  _tailUpdateRequested = true;
}

void ClapAsVst3::mark_dirty()
{
  if (componentHandler2) componentHandler2->setDirty(true);
}

void ClapAsVst3::request_process()
{
  // Nothing VST3 can do with this. IComponentHandler has no "start pulling me"
  // and the host alone decides when process() runs, so there is no honest
  // wake here -- and no flush fallback either: onIdle() only runs while the
  // component is active (os::attach lives in setActive), and while it is
  // active the parameter flush belongs to the audio thread.
}

void ClapAsVst3::request_callback()
{
  _requestUICallback = true;
}

void ClapAsVst3::restartPlugin()
{
  _requestRestart = true;
}

void ClapAsVst3::onBeginEdit(clap_id id)
{
  // receive beginEdit and pass it to the internal queue
  _queueToUI.push(beginEvent(id));
}
void ClapAsVst3::onPerformEdit(const clap_event_param_value_t *value)
{
  // receive a value change and pass it to the internal queue
  _queueToUI.push(valueEvent(value));
}
void ClapAsVst3::onEndEdit(clap_id id)
{
  _queueToUI.push(endEvent(id));
}

// track-info
bool ClapAsVst3::track_info_get(clap_track_info_t *info)
{
  if (_trackInfo)
  {
    *info = *_trackInfo;
    return true;
  }

  return false;
}

// ext-timer
bool ClapAsVst3::register_timer(uint32_t period_ms, clap_id *timer_id)
{
  // restrict the timer to 30ms
  if (period_ms < 30)
  {
    period_ms = 30;
  }

  auto l = _timersObjects.size();
  for (decltype(l) i = 0; i < l; ++i)
  {
    auto &to = _timersObjects[i];
    if (to.period == 0)
    {
      // reuse timer object. Lets choose not to use 0 as a timer id, just
      // to make debugging a bit clearer
      to.timer_id = static_cast<clap_id>(i + 1000);
      to.period = period_ms;
      to.nexttick = os::getTickInMS() + period_ms;
      // pass the id to the plugin
      *timer_id = to.timer_id;
#if LIN
      // The host's run loop holds a raw pointer to a registered handler, so it
      // has to be unregistered before it is released.
      if (auto *const runLoop = _iRunLoop.load(); to.handler && runLoop)
      {
        runLoop->unregisterTimer(to.handler.get());
      }
      to.handler.reset();
      attachTimers(_iRunLoop);
#endif
      return true;
    }
  }
  // create a new timer object
  auto newid = (clap_id)(l + 1000);
  TimerObject f{period_ms, os::getTickInMS() + period_ms, newid};
  *timer_id = newid;
  _timersObjects.push_back(f);
#if LIN
  attachTimers(_iRunLoop);
#endif

  return true;
}
bool ClapAsVst3::unregister_timer(clap_id timer_id)
{
  for (auto &to : _timersObjects)
  {
    if (to.timer_id == timer_id)
    {
      to.period = 0;
      to.nexttick = 0;
#if LIN
      if (auto *const runLoop = _iRunLoop.load(); to.handler && runLoop)
      {
        runLoop->unregisterTimer(to.handler.get());
      }
      to.handler.reset();
#endif
      return true;
    }
  }
  return false;
}

const char *ClapAsVst3::host_get_name()
{
  if (!underlying_hostname.empty()) wrapper_hostname = underlying_hostname + " (CLAP-as-VST3)";
  return wrapper_hostname.c_str();
}

void ClapAsVst3::onIdle()
{
  if (!_plugin || !_plugin->_plugin) return;

  // On the run loop path this is the host's own main thread and the lock is
  // uncontended. On the Linux helper thread it is not, so take it with
  // try_lock: the helper holds a module-wide lock while it idles, and blocking
  // here would stall every other instance behind whichever one the host is
  // currently inside. Anything skipped is picked up on the next tick.
  std::unique_lock<std::recursive_mutex> mainThreadGuard(_mainThreadLock, std::try_to_lock);
  if (!mainThreadGuard.owns_lock()) return;

#if LIN
  // Check the real thread before setting the CLAP thread override.
  const bool onHostThread = _plugin->is_main_thread();
#endif
  // Makes clap_host_thread_check::is_main_thread() answer true for the
  // duration. The lock above is what earns that answer rather than merely
  // asserting it: while it is held, the thread the host calls the main thread
  // cannot be in here as well.
  auto mainThreadOverride = _plugin->AlwaysMainThread();

  // A preset the host asked for on the audio thread, and a preset list that
  // filled in on the crawl thread. Both have to happen here: from_location()
  // is [main-thread], and so is notifyProgramListChange().
  //
  // Take only an actual request: a plain exchange would also take the
  // kAdoptNextPresetValue setState() left there and disarm the adopt.
  auto requested = _presetLoadRequest.load();
  while (requested >= 0 && !_presetLoadRequest.compare_exchange_weak(requested, kNoPresetRequest))
  {
  }
  if (requested >= 0)
  {
    Clap::PresetEntry entry;
    // Clamp against what the selector publishes - the range asClapValue()
    // decoded against; a host may still replay a value from an older stepCount.
    auto *selector = presetSelector();
    const auto count = selector ? (size_t)selector->presetCount() : 0;
    if (count > 0 && _presetIndex)
    {
      const auto index = std::min<size_t>((size_t)requested, count - 1);

      // Tested again here, and not only where the request was made: the two
      // are on different threads, and a state load can land between them and
      // say that this preset is already what the plugin holds. Loading it
      // again would put the untouched preset over the restored state.
      // \see setState().
      if (static_cast<int64_t>(index) != _presetIndexInEffect.load(std::memory_order_relaxed))
      {
        // In effect from here on, whatever the load makes of it: the host is
        // sending this value, and a preset that cannot be loaded has to be
        // attempted once rather than once per block. A load that succeeds
        // confirms the same index through preset_loaded().
        _presetIndexInEffect.store(static_cast<int64_t>(index), std::memory_order_relaxed);

        if (_presetIndex->presetAt(index, entry))
        {
          _plugin->loadPresetFromLocation(entry.locationKind,
                                          entry.location.empty() ? nullptr : entry.location.c_str(),
                                          entry.loadKey.empty() ? nullptr : entry.loadKey.c_str());
        }
      }
    }
  }

  if (_presetListChanged.exchange(false))
  {
    // Grow the existing selector in place; never rebuild the parameters here -
    // that destroys Parameter objects the process adapter is dereferencing on
    // the audio thread. kParamTitlesChanged is the SDK's channel for this.
    auto *selector = presetSelector();
    if (selector && _presetIndex && _presetIndex->isComplete() &&
        (Steinberg::int32)_presetIndex->size() != selector->presetCount())
    {
      // The size test is not just an optimisation: with the shared index already
      // complete there is nothing to tell the host, and a restart is not free.
      const auto presetCount = _presetIndex->size();
      {
        // process() decodes the selector against stepCount and min/max_value on
        // the audio thread, so exclude it for the field writes and nothing else.
        ClapWrapper::detail::shared::SpinLockGuard growLock(_processOrFlushLock);
        selector->resizePresetSelector((int32_t)presetCount);
      }

      // Both, in this order: the parameter info, then the list it selects from.
      if (componentHandler)
        componentHandler->restartComponent(Vst::RestartFlags::kParamTitlesChanged |
                                           Vst::RestartFlags::kParamValuesChanged);
      if (auto unitHandler = Steinberg::FUnknownPtr<Vst::IUnitHandler>(componentHandler))
      {
        // -1: every program in the list changed, not one of them.
        unitHandler->notifyProgramListChange((Vst::ProgramListID)_presetParamId, -1);
      }

      // Cubase sends the selector's value in every process block, so a preset the
      // plug-in loaded mid-crawl must be caught up to or preset 0 wins over it.
      const auto inEffect = _presetIndexInEffect.load(std::memory_order_relaxed);
      if (inEffect >= 0 && inEffect < static_cast<int64_t>(presetCount))
      {
        moveSelectorTo(*selector, static_cast<size_t>(inEffect));
      }
    }
  }

  // handling queued events
  queueEvent n;
  while (_queueToUI.pop(n))
  {
    switch (n._type)
    {
      case queueEvent::type_t::editstart:
        beginEdit(n._data._id);
        break;
      case queueEvent::type_t::editvalue:
      {
        auto param = (Vst3Parameter *)(parameters.getParameter(n._data._value.param_id & 0x7FFFFFFF));
        auto v = n._data._value.value;
        // it may have been removed since the value was queued
        if (param) performEdit(param->getInfo().id, param->asVst3Value(v));
      }
      break;
      case queueEvent::type_t::editend:
        endEdit(n._data._id);
        break;
    }
  }

  if (_requestedFlush)
  {
    // Lock against ::process with a spin lock
    ClapWrapper::detail::shared::SpinLockGuard everLock(_processOrFlushLock);
    // Lock against setProcess with a mutex
    std::lock_guard lock(_processingLock);

    _requestedFlush = false;
    if (!_processing || !_processEverCalled)
    {
      // setup a ProcessAdapter just for flush with no audio
      Clap::ProcessAdapter pa;
      pa.setupProcessing(_plugin->_plugin, _plugin->_ext._params, audioInputs, audioOutputs, 0, 0, 0,
                         this->parameters, componentHandler, this, _gesturedparameters, false, false,
                         _inputDialects, _preferredInputDialect);
      auto thisFn = _plugin->AlwaysAudioThread();  // just to pacify the clap-helper

      pa.flush();
    }
  }

  if (_requestUICallback)
  {
    _requestUICallback = false;
    _plugin->_plugin->on_main_thread(_plugin->_plugin);
  }

  if (_requestRestart)
  {
    _requestRestart = false;
    if (componentHandler)
      componentHandler->restartComponent(Vst::RestartFlags::kIoChanged |
                                         Vst::RestartFlags::kLatencyChanged);
  }

  if (_wrappedview)
  {
    if (auto const size = _gui_resize_request.exchange(_gui_invalid_size); size != _gui_invalid_size)
    {
      auto w = (size >> 16) & 0xffff;
      auto h = (size & 0xffff);
      _wrappedview->request_resize(w, h);
    }
  }

#if LIN
  // With a run loop the timers are registered on it directly and fire as
  // ITimerHandlers. Without one this idle belongs to the helper thread, and
  // driving them here is what makes clap timers work with no editor open.
  if (!_iRunLoop)
#endif
  {
    // handling timerobjects
    auto now = os::getTickInMS();
    for (auto &&to : _timersObjects)
    {
      if (to.period > 0 && to.nexttick < now)
      {
        to.nexttick = now + to.period;
        this->_plugin->_ext._timer->on_timer(_plugin->_plugin, to.timer_id);
      }
    }
  }

#if LIN
  // Only the host's run loop can send this notification on the UI thread.
  if (!onHostThread) return;
#endif
  if (_active && componentHandler && _tailUpdateRequested.exchange(false))
  {
    const auto tailSamples = getTailSamples();
    if (tailSamples != _lastNotifiedTailSamples)
    {
      // Remember the tail before the host can restart the plug-in.
      _lastNotifiedTailSamples = tailSamples;
      auto handler = componentHandler;
      mainThreadGuard.unlock();
      handler->restartComponent(Vst::RestartFlags::kLatencyChanged);
    }
  }
}

#if LIN
struct TimerHandler : Steinberg::Linux::ITimerHandler, public Steinberg::FObject
{
  ClapAsVst3 *_parent{nullptr};
  clap_id _timerId{0};
  TimerHandler(ClapAsVst3 *parent, clap_id timerId) : _parent(parent), _timerId(timerId)
  {
  }
  void PLUGIN_API onTimer() final
  {
    _parent->fireTimer(_timerId);
  }
  DELEGATE_REFCOUNT(Steinberg::FObject)
  DEFINE_INTERFACES
  DEF_INTERFACE(Steinberg::Linux::ITimerHandler)
  END_DEFINE_INTERFACES(Steinberg::FObject)
};

struct IdleHandler : Steinberg::Linux::ITimerHandler, public Steinberg::FObject
{
  ClapAsVst3 *_parent{nullptr};
  IdleHandler(ClapAsVst3 *parent) : _parent(parent)
  {
  }
  void PLUGIN_API onTimer() final
  {
    _parent->onIdle();
  }
  DELEGATE_REFCOUNT(Steinberg::FObject)
  DEFINE_INTERFACES
  DEF_INTERFACE(Steinberg::Linux::ITimerHandler)
  END_DEFINE_INTERFACES(Steinberg::FObject)
};

void ClapAsVst3::attachTimers(Steinberg::Linux::IRunLoop *r)
{
  if (r)
  {
    const auto previous = _iRunLoop.exchange(r);

    if (_idleHandler)
    {
      r->unregisterTimer(_idleHandler.get());
    }
    else
    {
      _idleHandler = Steinberg::owned(new IdleHandler(this));
    }
    r->registerTimer(_idleHandler.get(), 30);

    for (auto &t : _timersObjects)
    {
      // period 0 is a slot freed by unregister_timer() and waiting for reuse
      if (!t.handler && t.period > 0)
      {
        t.handler = Steinberg::owned(new TimerHandler(this, t.timer_id));
        r->registerTimer(t.handler.get(), t.period);
      }
    }

    // The host's main thread drives the idle from here on, but announce it
    // only on the transition: register_timer() also lands here, and it may run
    // from on_main_thread() with _mainThreadLock held, where taking the
    // helper's lock would invert the documented order.
    if (previous == nullptr)
    {
      os::idleSourceChanged();
    }
  }
}

void ClapAsVst3::detachTimers(Steinberg::Linux::IRunLoop *r)
{
  // Read once: the helper thread only reads _iRunLoop, never writes it.
  auto *const runLoop = _iRunLoop.load();
  if (r && r == runLoop)
  {
    if (_idleHandler)
    {
      runLoop->unregisterTimer(_idleHandler.get());
      _idleHandler.reset();
    }
    for (auto &t : _timersObjects)
    {
      if (t.handler)
      {
        runLoop->unregisterTimer(t.handler.get());
        t.handler.reset();
      }
    }
  }
}

void ClapAsVst3::fireTimer(clap_id timer_id)
{
  _plugin->_ext._timer->on_timer(_plugin->_plugin, timer_id);
}

bool ClapAsVst3::register_fd(int fd, clap_posix_fd_flags_t flags)
{
  _posixFDObjects.emplace_back(fd, flags);
  attachPosixFD(_iRunLoop);
  return true;
}
bool ClapAsVst3::modify_fd(int fd, clap_posix_fd_flags_t flags)
{
  bool res{false};
  for (auto &p : _posixFDObjects)
  {
    if (p.fd == fd)
    {
      p.flags = flags;
      res = true;
    }
  }
  return res;
}

bool ClapAsVst3::unregister_fd(int fd)
{
  bool res{false};
  auto it = _posixFDObjects.begin();
  while (it != _posixFDObjects.end())
  {
    if (it->fd == fd)
    {
      res = true;
      if (auto *const runLoop = _iRunLoop.load(); runLoop && it->handler)
      {
        runLoop->unregisterEventHandler(it->handler.get());
      }
      it->handler.reset();
      it = _posixFDObjects.erase(it);
    }
    else
    {
      ++it;
    }
  }
  return res;
}

struct FDHandler : Steinberg::Linux::IEventHandler, public Steinberg::FObject
{
  ClapAsVst3 *_parent{nullptr};
  int _fd{0};
  clap_posix_fd_flags_t _flags{};
  FDHandler(ClapAsVst3 *parent, int fd, clap_posix_fd_flags_t flags)
    : _parent(parent), _fd(fd), _flags(flags)
  {
  }
  void PLUGIN_API onFDIsSet(Steinberg::Linux::FileDescriptor) override
  {
    _parent->firePosixFDIsSet(_fd, _flags);
  }
  DELEGATE_REFCOUNT(Steinberg::FObject)
  DEFINE_INTERFACES
  DEF_INTERFACE(Steinberg::Linux::IEventHandler)
  END_DEFINE_INTERFACES(Steinberg::FObject)
};
void ClapAsVst3::attachPosixFD(Steinberg::Linux::IRunLoop *r)
{
  if (r)
  {
    // No idleSourceChanged() here: the frame callback calls attachTimers()
    // first, which announces the run loop. \see attachTimers()
    _iRunLoop.store(r);

    for (auto &p : _posixFDObjects)
    {
      if (!p.handler)
      {
        p.handler = Steinberg::owned(new FDHandler(this, p.fd, p.flags));
        r->registerEventHandler(p.handler.get(), p.fd);
      }
    }
  }
}

void ClapAsVst3::detachPosixFD(Steinberg::Linux::IRunLoop *r)
{
  auto *const runLoop = _iRunLoop.load();
  if (r && r == runLoop)
  {
    for (auto &p : _posixFDObjects)
    {
      if (p.handler)
      {
        runLoop->unregisterEventHandler(p.handler.get());
        p.handler.reset();
      }
    }
  }
}

void ClapAsVst3::firePosixFDIsSet(int fd, clap_posix_fd_flags_t flags)
{
  _plugin->_ext._posixfd->on_fd(_plugin->_plugin, fd, flags);
}
#endif

void wrapper_context_menu_item::vst3_to_clap(clap_id action_id)
{
  name = std::make_unique<std::string>();
  *name = stringconv::convert(vst3item.name);

  if (vst3item.flags == vst3item.kIsGroupStart)
  {
    kind = CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU;
    this->clap.submenu.label = name->c_str();
    this->clap.submenu.is_enabled = true;  // this works different to the VST3 submenus
    return;
  }
  if (vst3item.flags == vst3item.kIsGroupEnd)
  {
    this->kind = CLAP_CONTEXT_MENU_ITEM_END_SUBMENU;
    return;
  }
  if (vst3item.flags & vst3item.kIsSeparator)
  {
    this->kind = CLAP_CONTEXT_MENU_ITEM_SEPARATOR;
    return;
  }
  // now this is a weird one in VST3 (or in CLAP, depends on the POV)
  if (vst3item.flags & vst3item.kIsChecked)
  {
    this->kind = CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY;
    this->clap.menu_check_entry.label = name->c_str();
    this->clap.menu_check_entry.is_checked = true;  // of course it is checked
    this->clap.menu_check_entry.is_enabled = !(vst3item.flags & vst3item.kIsDisabled);
    this->clap.menu_check_entry.action_id = action_id;
    return;
  }
  this->kind = CLAP_CONTEXT_MENU_ITEM_ENTRY;
  this->clap.entry.label = name->c_str();
  this->clap.entry.is_enabled = !(vst3item.flags & vst3item.kIsDisabled);
  this->clap.entry.action_id = action_id;
}

bool ClapAsVst3::supportsContextMenu() const
{
  return (this->componentHandler3 != nullptr);
}

bool ClapAsVst3::context_menu_populate(const clap_context_menu_target_t *target,
                                       const clap_context_menu_builder_t *builder)
{
  vst3ContextMenu.reset();

  // first check if all entry types are supported.
  if (!builder->supports(builder, CLAP_CONTEXT_MENU_ITEM_ENTRY)) return false;
  if (!builder->supports(builder, CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY)) return false;
  if (!builder->supports(builder, CLAP_CONTEXT_MENU_ITEM_SEPARATOR)) return false;
  if (!builder->supports(builder, CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU)) return false;
  if (!builder->supports(builder, CLAP_CONTEXT_MENU_ITEM_END_SUBMENU)) return false;
  // CLAP_CONTEXT_MENU_ITEM_TITLE is not used by VST3

  // A null target is the global context - see the documentation of
  // clap_plugin_context_menu::populate in clap/ext/context-menu.h - so it must
  // not be dereferenced. An unrecognised kind still creates no menu at all.
  if (target == nullptr || target->kind == CLAP_CONTEXT_MENU_TARGET_KIND_GLOBAL)
  {
    this->vst3ContextMenu = componentHandler3->createContextMenu(this->_wrappedview, nullptr);
  }
  else if (target->kind == CLAP_CONTEXT_MENU_TARGET_KIND_PARAM)
  {
    // Parameters are published to the host with the top bit cleared (see
    // createParameter() in detail/vst3/parameter.cpp), so that - and not the
    // raw clap_id - is the id the host can resolve back to a parameter.
    vst3ContextMenuParamID = target->id & 0x7FFFFFFF;
    vst3ContextMenu = componentHandler3->createContextMenu(_wrappedview, &vst3ContextMenuParamID);
  }
  if (vst3ContextMenu)
  {
    vst3ContextMenu->release();  // the IPtr holds the reference
    // preparing the internal mapping structure with wrapper_context_menu_item
    auto itmcnt = vst3ContextMenu->getItemCount();
    this->contextmenuitems.resize(itmcnt);

    for (decltype(itmcnt) i = 0; i < itmcnt; ++i)
    {
      wrapper_context_menu_item &item = contextmenuitems.at(i);

      if (kResultOk == vst3ContextMenu->getItem(i, item.vst3item, &item.vst3target))
      {
        // create the appropriate clap structure
        item.vst3_to_clap((clap_id)i);

        switch (item.kind)
        {
          case CLAP_CONTEXT_MENU_ITEM_ENTRY:
            builder->add_item(builder, item.kind, &item.clap.entry);
            break;
          case CLAP_CONTEXT_MENU_ITEM_CHECK_ENTRY:
            builder->add_item(builder, item.kind, &item.clap.menu_check_entry);
            break;
          case CLAP_CONTEXT_MENU_ITEM_SEPARATOR:
            builder->add_item(builder, item.kind, nullptr);
            break;
          case CLAP_CONTEXT_MENU_ITEM_BEGIN_SUBMENU:
            builder->add_item(builder, item.kind, &item.clap.submenu);
            break;
          case CLAP_CONTEXT_MENU_ITEM_END_SUBMENU:
            builder->add_item(builder, item.kind, nullptr);
            break;
          case CLAP_CONTEXT_MENU_ITEM_TITLE:
            // this does not exist
            break;
          default:
            break;
        }
      }
    }
    return true;
  }

  return false;
}

bool ClapAsVst3::context_menu_perform(const clap_context_menu_target_t *target, clap_id action_id)
{
  (void)target;
  if (action_id < contextmenuitems.size())
  {
    auto &item = contextmenuitems.at(action_id);
    bool okay = (kResultOk == item.vst3target->executeMenuItem(item.vst3item.tag));
    clearContextMenu();
    return okay;
  }
  return false;
}

bool ClapAsVst3::context_menu_can_popup()
{
  return false;
}

bool ClapAsVst3::context_menu_popup(const clap_context_menu_target_t *target, int32_t screen_index,
                                    int32_t x, int32_t y)
{
  return false;
}

void ClapAsVst3::clearContextMenu()
{
  vst3ContextMenu.reset();
  contextmenuitems.clear();
}

tresult ClapAsVst3::getBusInfo(Vst::MediaType type, Vst::BusDirection dir, int32 index,
                               Vst::BusInfo &bus)
{
  if (_plugin->_ext._audioports)
  {
    if (type == Vst::kAudio)
    {
      auto raise = _plugin->AlwaysMainThread();

      clap_audio_port_info_t info;
      if (_plugin->_ext._audioports->get(_plugin->_plugin, (uint32_t)index, (dir == Vst::kInput), &info))
      {
        bus.mediaType = Vst::kAudio;
        bus.channelCount = info.channel_count;
        bus.direction = dir;
        bus.flags = Vst::BusInfo::kDefaultActive;

        if (dir == Vst::BusDirections::kOutput)
        {
          bus.busType = Vst::kMain;  // outputs are always main
        }
        else
        {
          bus.busType = (info.flags & CLAP_AUDIO_PORT_IS_MAIN) ? Vst::kMain : Vst::kAux;
        }

        utf8_to_utf16l(info.name, (uint16_t *)&bus.name[0], str16BufferSize(Steinberg::Vst::String128));

        return kResultOk;
      }
      else
      {
        return kResultFalse;
      }
    }
  }
  return SingleComponentEffect::getBusInfo(type, dir, index, bus);
}

double PLUGIN_API ClapAsVst3::getGainReductionValueInDb()
{
  auto *gr = _plugin->_ext._gainreduc;
  if (gr)
  {
    return gr->get(_plugin->_plugin);
  }
  return 0.0;
}
