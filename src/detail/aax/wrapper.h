#pragma once
/*
    CLAP as AAX

    Copyright (c) 2024 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.
    
    This AAX opens a CLAP plugin and matches all corresponding AAX calls to it.
    For the AAX Host it is a AAX plugin, for the CLAP plugin it is a CLAP host.

*/

// clang-format off

#ifdef WIN32
#pragma warning(disable: 5033)  // \aax-sdk-2-8-1\Interfaces\AAX_Atomic.h(191,26): warning C5033: 'register' is no longer a supported storage class
#endif

// clang-format on

// AAX headers
//
// Parent class
#include "AAX_CEffectParameters.h"
// #include "Topology/AAX_CMonolithicParameters.h" <- no!

//
// Describe
#include "AAX_IEffectDescriptor.h"
#include "AAX_IComponentDescriptor.h"
#include "AAX_IPropertyMap.h"
//
// Utilities
#include "AAX_CAtomicQueue.h"
#include "AAX_IParameter.h"
#include "AAX_IString.h"

// Wrapper
#include "detail/os/osutil.h"
#include "detail/shared/channel_expressions.h"
#include "detail/shared/midi_translation.h"
#include "detail/shared/multi_event.h"
#include "detail/shared/spinlock.h"
#include "detail/clap/automation.h"
#include "clap_proxy.h"
#include "midi_output.h"
#include "parameter.h"
#include "process.h"

// cpp stuff
#include <map>
#include <string>
#include <mutex>
#include <utility>
#include <vector>

#include "../clap/automation.h"

#include "util.h"

class AAX_ICollection;
class Wrapped_AAX_GUI;
class ClapAsAAX;

constexpr uint32_t gAAXMinBlockSizeInSamples = (1 << AAX_eAudioBufferLengthNative_Min);
constexpr uint32_t gAAXMaxBlockSizeInSamples = (1 << AAX_eAudioBufferLengthNative_Max);

class AAXProcessAdapter
{
 public:
  using clap_multi_event_t = ClapWrapper::detail::shared::clap_multi_event_t;

  clap_process_t _process;  // process_t for clap

  // The local MIDI nodes the component registered. Only those fields of the
  // render context are MIDI nodes; the descriptor fills the others with
  // placeholder private data, which must never be called into.
  struct MidiSetup
  {
    bool inputNode = false;
    bool outputNode = false;
    uint16_t portIndex = 0;  // the note port the input node feeds
    // what the input is translated to, see CLAPAAX::plugin_bus_info_t
    uint32_t dialect = CLAP_NOTE_DIALECT_MIDI;
    bool portSupportsMidi = true;
  };
  // The nodes of one render; null for those there are none of.
  struct MidiNodes
  {
    AAX_IMIDINode *input = nullptr;
    AAX_IMIDINode *output = nullptr;
  };
  // What outlives a restart of the plugin, and with it this adapter: the host sends controllers
  // once, and waits for the end of the notes it was sent.
  struct MidiState
  {
    AAXMidiOutput output;
    ClapWrapper::detail::shared::ChannelExpressions channels;
    ClapWrapper::detail::shared::Midi1ToMidi2 toMidi2;
  };

  ~AAXProcessAdapter();
  void setupProcessing(const clap_plugin_t *plugin, double samplerate,
                       const clap_plugin_params_t *ext_param, const clap_plugin_audio_ports *ext_audio,
                       Clap::IAutomation *automation, std::vector<clap_id> &gesturedParameters,
                       ParamChangeQueue &inqueue, const MidiSetup &midi, MidiState &midiState,
                       uint32_t placeholderInChannels, uint32_t placeholderOutChannels,
                       const AAX_IController *controller);
  // steadyTime: the samples of every render since the instance was created
  void process(SAAX_Wrapper_AlgorithmicContext *context, const MidiNodes &nodes, int64_t steadyTime);
  // In place of process() when CLAP does not allow the plugin to be rendered: silence, the end of
  // the notes the plugin left, and of the input only what it changes in MidiState.
  void processSilence(SAAX_Wrapper_AlgorithmicContext *context, const MidiNodes &nodes);
  void flush();
  // the MIDI input that did not fit since the last call
  uint32_t takeLostMidi()
  {
    return std::exchange(_lostMidi, 0);
  }

 private:
  // zeroes every output channel of this render context
  void silenceOutputs(SAAX_Wrapper_AlgorithmicContext *context);

  // moves the host's queued parameter changes into _events
  void drainParameterQueue();

  // the plugin
  const clap_plugin_t *_plugin = nullptr;
  const clap_plugin_params_t *_ext_param = nullptr;
  // for automation gestures
  std::vector<clap_id> *_gesturedparameters = nullptr;

  Clap::IAutomation *_automation = nullptr;

  // raw pointer for compatibility with C API
  clap_audio_buffer_t *_input_ports = nullptr;
  clap_audio_buffer_t *_output_ports = nullptr;
  clap_event_transport_t _transport = {};
  clap_input_events_t _in_events = {};
  clap_output_events_t _out_events = {};
  clap_process_t _proc;

  std::vector<clap_multi_event_t> _events;
  std::vector<size_t> _eventindices;
  std::vector<size_t> _translatedindices;  // scratch of MidiState::channels
  // the events one render can hand over, reserved at setup; MIDI beyond its
  // share is dropped, parameter changes beyond theirs stay queued
  static constexpr size_t kMaxMidiEvents = 8192;
  // on top of it, for what ends a note: losing that would leave it hanging
  static constexpr size_t kReservedForReleases = 4096;
  size_t _maxParamEvents = 0;
  size_t _numMidiEvents = 0;  // of this render
  uint32_t _lostMidi = 0;
  void pushEvent(const clap_multi_event_t &event);
  void pushMidiEvent(const clap_multi_event_t &event, bool isRelease);
  double _samplerate = 44100;

  // The channel pointers the ports hand out, port after port. The host only
  // supplies the main stem, so only the first channels of the main ports are
  // its own, refreshed every render; any other channel reads silence or writes
  // to scratch, both allocated at setup.
  std::vector<float *> _inputChannels;
  std::vector<float *> _outputChannels;
  std::vector<float> _silentInputs;
  std::vector<float> _scratchOutputs;
  uint32_t _hostOutChannels = 0;    // channels of the output stem
  uint32_t _mappedInChannels = 0;   // host channels the main input port reads
  uint32_t _mappedOutChannels = 0;  // host channels the main output port writes

  ParamChangeQueue *_inqueue;

  void sortEventIndices();

  static bool output_events_try_push(const struct clap_output_events *list,
                                     const clap_event_header_t *event);

  bool enqueueOutputEvent(const clap_event_header_t *event);

  // the functions for the event list callback
  static uint32_t CLAP_ABI input_events_size(const struct clap_input_events *list);
  static const clap_event_header_t *CLAP_ABI input_events_get(const struct clap_input_events *list,
                                                              uint32_t index);

  // MIDI
  MidiSetup _midi;
  MidiState *_midiState = nullptr;

  // The host's MIDI for this render as events in the order they apply, added to _events.
  void readMidiInput(AAX_IMIDINode *node, uint32_t frames);
  void addMidiMessage(uint32_t time, const uint8_t *data);

  // Incoming SysEx comes in packets of up to four bytes. A message is put
  // together in _sysexIn and, once complete, copied to _sysexPool, which holds
  // the messages handed to one process() call. Both are sized at setup; a
  // message that does not fit is dropped.
  static constexpr size_t kMaxSysExSize = 65536;
  static constexpr size_t kSysExPoolSize = 4 * kMaxSysExSize;
  std::vector<uint8_t> _sysexIn;
  size_t _sysexInSize = 0;
  bool _sysexInActive = false;  // between an 0xF0 and its 0xF7
  uint32_t _sysexInTime = 0;
  std::vector<uint8_t> _sysexPool;
  size_t _sysexPoolUsed = 0;

  // true for a packet that belongs to a SysEx message
  bool collectSysEx(const AAX_CMidiPacket *packet, uint32_t time);
  void emitSysEx();

  // Placeholder-stem passthrough: a pure-MIDI CLAP (no audio ports) is wrapped
  // as an AAX MIDI-effect component that still carries a Mono/Stereo audio bus.
  // When these are non-zero the CLAP has no audio ports, so process() copies the
  // AAX audio input straight to the output (matching DemoMIDI_Transpose) instead
  // of leaving the output uninitialised. Zero for normal audio plugins.
  uint32_t _placeholderInChannels = 0;
  uint32_t _placeholderOutChannels = 0;
};

AAX_Result GetEffectDescriptions(AAX_ICollection *outDescriptions);
AAX_CEffectParameters *AAX_CALLBACK ClapAsAAX_Create();
AAX_CEffectParameters *AAX_CALLBACK ClapAsAAX_Create_WithConfig(const char *effect_id, int busconfig);

class ClapAsAAX : public AAX_CEffectParameters,
                  public Clap::IHost,
                  public Clap::IAutomation,
                  public os::IPlugObject
{
 public:
  friend class Wrapped_AAX_GUI;
  ClapAsAAX();
  ClapAsAAX(const char *effectid, int busconfig);
  virtual ~ClapAsAAX();
  AAX_Result EffectInit() override;
  AAX_Result Uninitialize() override;
  AAX_Result ResetFieldData(AAX_CFieldIndex iFieldIndex, void *oData, uint32_t iDataSize) const override;
  AAX_Result GetParameterIsAutomatable(AAX_CParamID iParameterID, AAX_CBoolean *itIs) const override;
  AAX_Result GetParameterNumberOfSteps(AAX_CParamID iParameterID, int32_t *aNumSteps) const override;
  AAX_Result GetParameterValueString(AAX_CParamID iParameterID, AAX_IString *oValueString,
                                     int32_t iMaxLength) const override;
  AAX_Result GetParameterValueFromString(AAX_CParamID iParameterID, double *oValuePtr,
                                         const AAX_IString &iValueString) const override;
  AAX_Result GetParameterStringFromValue(AAX_CParamID iParameterID, double value,
                                         AAX_IString *valueString, int32_t maxLength) const override;
  AAX_Result GetParameterName(AAX_CParamID iParameterID, AAX_IString *oName) const override;
  AAX_Result GetParameterNameOfLength(AAX_CParamID iParameterID, AAX_IString *oName,
                                      int32_t iNameLength) const override;

  // override to catch value changes and pass it to the local queue
  AAX_Result UpdateParameterNormalizedValue(AAX_CParamID iParameterID, double iValue,
                                            AAX_EUpdateSource iSource) override;

  //---The Clunky Chunk-------------------------------------------------------------------
  AAX_Result GetNumberOfChunks(int32_t *oNumChunks) const override;
  AAX_Result GetChunkIDFromIndex(int32_t iIndex, AAX_CTypeID *oChunkID) const override;
  AAX_Result GetChunkSize(AAX_CTypeID iChunkID, uint32_t *oSize) const override;
  AAX_Result GetChunk(AAX_CTypeID iChunkID, AAX_SPlugInChunk *oChunk) const override;
  AAX_Result SetChunk(AAX_CTypeID iChunkID, const AAX_SPlugInChunk *iChunk) override;
  AAX_Result CompareActiveChunk(const AAX_SPlugInChunk *iChunkP, AAX_CBoolean *oIsEqual) const override;
  AAX_Result GetNumberOfChanges(int32_t *oNumChanges) const override;

  AAX_Result NotificationReceived(/* AAX_ENotificationEvent */ AAX_CTypeID inNotificationType,
                                  const void *inNotificationData,
                                  uint32_t inNotificationDataSize) override;

  //---Clap::IHost------------------------------------------------------------------------

  void setupWrapperSpecifics(const clap_plugin_t *plugin) override;

  void setupAudioBusses(const clap_plugin_t *plugin,
                        const clap_plugin_audio_ports_t *audioports) override;
  void setupMIDIBusses(const clap_plugin_t *plugin, const clap_plugin_note_ports_t *noteports) override;
  void setupParameters(const clap_plugin_t *plugin, const clap_plugin_params_t *params) override;

  void param_rescan(clap_param_rescan_flags flags) override;
  void param_clear(clap_id param, clap_param_clear_flags flags) override;
  void param_request_flush() override;

  bool gui_can_resize() override;
  bool gui_request_resize(uint32_t width, uint32_t height) override;
  bool gui_request_show() override;
  bool gui_request_hide() override;

  void latency_changed() override;

  void tail_changed() override;

  void mark_dirty() override;

  void restartPlugin() override;

  void request_process() override;

  void request_callback() override;

  // clap_timer support
  bool register_timer(uint32_t period_ms, clap_id *timer_id) override;
  bool unregister_timer(clap_id timer_id) override;

  bool track_info_get(clap_track_info_t *info) override;
  const char *host_get_name() override;
  const char *wrapper_flavor() const override
  {
    return CLAP_WRAPPER_HOST_FLAVOR_AAX;
  }
  const char *underlying_host_name() const override
  {
    return _underlying_hostname.empty() ? nullptr : _underlying_hostname.c_str();
  }

  bool supportsContextMenu() const override;
  // context_menu
  bool context_menu_populate(const clap_context_menu_target_t *target,
                             const clap_context_menu_builder_t *builder) override;
  bool context_menu_perform(const clap_context_menu_target_t *target, clap_id action_id) override;
  bool context_menu_can_popup() override;
  bool context_menu_popup(const clap_context_menu_target_t *target, int32_t screen_index, int32_t x,
                          int32_t y) override;

  void onIdle() override;

  // Returns false when the plugin refused to activate, in which case it is left
  // deactivated and must not be started.
  bool activatePlugin();
  void deactivatePlugin();
  void startProcessing();
  void stopProcessing();

  // AAX_eComponentInstanceInitAction_AddingNewInstance; false when the plugin
  // refused to activate
  bool addInstance();
  // AAX_eComponentInstanceInitAction_RemovingInstance
  void removeInstance();
  // AAX_eComponentInstanceInitAction_ResetInstance
  void resetInstance();

  void process(SAAX_Wrapper_AlgorithmicContext *context);

 protected:
  Clap::Library *_library = nullptr;

  void *_creationcontext = nullptr;  // context from the CLAP library
  os::State _os_attached;

  std::string _wrapper_hostname = "CLAP-As-AAX-Wrapper";
  std::string _underlying_hostname;

  // _parameterMap maps the AAX CParamID to the wrapped parameter
  std::map<std::string, std::shared_ptr<AAXWrappedParameterInfo_t>> _parameterMap;
  std::map<uint32_t, std::shared_ptr<AAXWrappedParameterInfo_t>> _parameterMapCLAP;
  // the plugin as the parameters' string conversions reach it, see AAXPluginAccess
  std::shared_ptr<AAXPluginAccess> _pluginAccess = std::make_shared<AAXPluginAccess>();

  Wrapped_AAX_GUI *_aax_view = nullptr;
  // a size the plugin asked for off the main thread, width << 16 | height, that onIdle()
  // applies; kNoResizeRequest when there is none
  static constexpr uint32_t kNoResizeRequest = 0xffffffff;
  std::atomic<uint32_t> _guiResizeRequest = kNoResizeRequest;

  AAX_IController *_aax_ctrl = nullptr;

  // The chunk calls may come from several threads; _chunkLock serialises them.
  // _savedState is what GetChunkSize() measured and GetChunk() copies, _state
  // the chunk SetChunk() loads from.
  mutable std::mutex _chunkLock;
  mutable Clap::StateMemento _savedState;
  mutable bool _savedStateValid = false;
  Clap::StateMemento _state;
  // mark_dirty() calls, added to the base class's change count
  std::atomic<uint32_t> _dirtyCount{0};

  std::atomic<bool> _activated{false};
  std::atomic<bool> _processing{false};
  std::atomic<bool> _wants_on_main_thread = false;
  bool _inIdle = false;  // main thread only
  std::atomic<bool> _flushRequested = false;
  std::atomic<bool> _restartRequested = false;
  // Serialises activation changes: the instance init callbacks, a restart and
  // the teardown may come from different threads. Recursive, so that an init
  // callback a host makes from inside one of them on the same thread cannot
  // deadlock.
  std::recursive_mutex _lifecycleLock;
  int _initCallDepth = 0;  // guarded by _lifecycleLock
  // Pro Tools' offline bounce, for clap.render
  std::atomic<clap_plugin_render_mode> _renderMode{CLAP_RENDER_REALTIME};
  std::atomic<bool> _renderModePending = false;
  // CLAP forbids params.flush() concurrently with process(); also guards the
  // reading side of _paramsToProcess
  ClapWrapper::detail::shared::SpinLock _processOrFlushLock;
  // clap_process::steady_time: the samples of every render so far, across restarts;
  // render-side, under _processOrFlushLock
  int64_t _steadyTime = 0;
  uint32_t _latency = 0;

  std::unique_ptr<AAXProcessAdapter> _processAdapter;

  struct TimerObject
  {
    uint32_t period_ms = 0;  // 0 means unused / available for reuse
    uint64_t nexttick = 0;
    clap_id timer_id = 0;
  };
  std::vector<TimerObject> _timerObjects;

  std::vector<clap_audio_port_configuration_request> _configuration_requests;

  // the local MIDI nodes the component should have, see setupMIDIBusses()
  AAXProcessAdapter::MidiSetup _midi;
  // Fields of the algorithm context the host holds placeholder data in, as the component was
  // described without the node. Set by ResetFieldData(), which is const.
  mutable std::atomic<bool> _inputNodeIsPlaceholder{false};
  mutable std::atomic<bool> _outputNodeIsPlaceholder{false};
  // under _processOrFlushLock
  AAXProcessAdapter::MidiState _midiState;
  std::atomic<uint32_t> _lostMidi{0};  // logged from onIdle()

  ParamChangeQueue _paramsToProcess;

  // Declared after everything it calls back into, so that it is destroyed
  // first even when releasePlugin() did not run; clap_host_t::name points into
  // _wrapper_hostname.
  std::shared_ptr<Clap::Plugin> _plugin;

 private:
  std::string _predetermined_effectid;
  int _predetermined_busconfig = 0;
  // this instance's registration, which the algorithm's private data carries
  uint64_t _registrySerial = 0;

  // the chunk is the plugin's clap.state, not the base class's parameter chunk
  bool hasClapState() const;

  // stops, deactivates and destroys the plugin; does nothing once it is gone
  void releasePlugin();

  // the plugin's request_restart(), carried out from onIdle()
  void restartIfRequested();

  // clap.render: applied at once on the main thread, otherwise from onIdle()
  void setRenderMode(clap_plugin_render_mode mode);
  void applyRenderMode();

  // from Clap::IAutomation
  std::vector<clap_id> _gesturedparameters;

  void onBeginEdit(clap_id id) override;
  void onPerformEdit(const clap_event_param_value_t *value) override;
  void onEndEdit(clap_id id) override;

  // ends the touches of gestures the plugin left open
  void releaseOpenGestures();
  // [main-thread] sets the AAX parameters to the values the plugin holds, after it loaded a
  // state or asked for a value rescan
  void syncParameterValuesFromPlugin();
};
