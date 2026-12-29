#pragma once

/*
    CLAP as VST3

    Copyright (c) 2022 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.
    
    This VST3 opens a CLAP plugin and matches all corresponding VST3 calls to it.
    For the VST3 Host it is a VST3 plugin, for the CLAP plugin it is a CLAP host.

*/

#include "clap_proxy.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wextra"
#endif

#include <pluginterfaces/vst/ivstmidicontrollers.h>
#include <pluginterfaces/vst/ivstnoteexpression.h>
#include <pluginterfaces/vst/ivstchannelcontextinfo.h>
#include <pluginterfaces/vst/ivstcontextmenu.h>
#include <pluginterfaces/vst/ivstattributes.h>
#include <pluginterfaces/vst/ivstprefetchablesupport.h>
#include <public.sdk/source/vst/vstsinglecomponenteffect.h>
#include <public.sdk/source/vst/vstnoteexpressiontypes.h>

#include <presonus-plugin-extensions/ipslgainreduction.h>

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#include "detail/os/osutil.h"
#include "detail/vst3/plugview.h"
#include "detail/clap/automation.h"
#include "detail/clap/preset_discovery.h"
#include "detail/shared/fixedqueue.h"
#include "detail/ara/ara.h"
#include "detail/vst3/aravst3.h"
#include "detail/shared/spinlock.h"
#include <mutex>
#include <thread>
#include <atomic>
#include <optional>

using namespace Steinberg;

namespace Clap
{
class ProcessAdapter;
}
class Vst3Parameter;

class queueEvent
{
 public:
  typedef enum class type
  {
    editstart,
    editvalue,
    editend,
  } type_t;
  type_t _type;
  union
  {
    clap_id _id;
    clap_event_param_value_t _value;
  } _data;
};

class beginEvent : public queueEvent
{
 public:
  beginEvent(clap_id id) : queueEvent()
  {
    this->_type = type::editstart;
    _data._id = id;
  }
};

class endEvent : public queueEvent
{
 public:
  endEvent(clap_id id) : queueEvent()
  {
    this->_type = type::editend;
    _data._id = id;
  }
};

class valueEvent : public queueEvent
{
 public:
  valueEvent(const clap_event_param_value_t *value) : queueEvent()
  {
    _type = type::editvalue;
    _data._value = *value;
  }
};

struct wrapper_context_menu_item
{
  Vst::IContextMenuItem vst3item;
  Vst::IContextMenuTarget *vst3target;
  clap_context_menu_item_kind_t kind;
  union _entry
  {
    clap_context_menu_entry_t entry;
    clap_context_menu_check_entry_t menu_check_entry;
    clap_context_menu_item_title_t menu_item_title;
    clap_context_menu_submenu_t submenu;
  } clap;
  std::unique_ptr<std::string> name;
  void vst3_to_clap(clap_id action_id);
};

// the parameter of queryInterface(), as DEFINE_INTERFACES names it
#if VST_VERSION >= 0x030801
#define CLAP_WRAPPER_QUERIED_IID _iid
#else
#define CLAP_WRAPPER_QUERIED_IID iid
#endif

class ClapAsVst3 : public Steinberg::Vst::SingleComponentEffect,
                   public Steinberg::Vst::IMidiMapping,
                   public Steinberg::Vst::INoteExpressionController,
                   public Steinberg::Vst::IContextMenuTarget,
                   public Steinberg::Vst::ChannelContext::IInfoListener,
                   public Steinberg::Vst::IPrefetchableSupport,
                   public ARA::IPlugInEntryPoint,
                   public ARA::IPlugInEntryPoint2,
                   public Presonus::IGainReductionInfo,
                   public Clap::IHost,
                   public Clap::IAutomation,
                   public os::IPlugObject
{
 public:
  using super = Steinberg::Vst::SingleComponentEffect;

  static FUnknown *createInstance(void *context);

  ClapAsVst3(Clap::Library *lib, int number, void *context)
    : super()
    , Steinberg::Vst::IMidiMapping()
    , Steinberg::Vst::INoteExpressionController()
    , Steinberg::Vst::ChannelContext::IInfoListener()
    , Steinberg::Vst::IPrefetchableSupport()
    , ARA::IPlugInEntryPoint()
    , ARA::IPlugInEntryPoint2()
    , Presonus::IGainReductionInfo()
    , _library(lib)
    , _libraryIndex(number)
    , _creationcontext(context)
    , _os_attached([this] { os::attach(this); }, [this] { os::detach(this); })
  {
  }

  //---from IComponent-----------------------
  tresult PLUGIN_API initialize(FUnknown *context) override;
  tresult PLUGIN_API terminate() override;
  tresult PLUGIN_API setActive(TBool state) override;
  tresult PLUGIN_API process(Vst::ProcessData &data) override;
  tresult PLUGIN_API canProcessSampleSize(int32 symbolicSampleSize) override;
  tresult PLUGIN_API setState(IBStream *state) override;
  tresult PLUGIN_API getState(IBStream *state) override;
  uint32 PLUGIN_API getLatencySamples() override;
  uint32 PLUGIN_API getTailSamples() override;
  tresult PLUGIN_API setupProcessing(Vst::ProcessSetup &newSetup) override;
  tresult PLUGIN_API setProcessing(TBool state) override;
  tresult PLUGIN_API setBusArrangements(Vst::SpeakerArrangement *inputs, int32 numIns,
                                        Vst::SpeakerArrangement *outputs, int32 numOuts) override;
  tresult PLUGIN_API getBusArrangement(Vst::BusDirection dir, int32 index,
                                       Vst::SpeakerArrangement &arr) override;
  tresult PLUGIN_API getBusInfo(Vst::MediaType type, Vst::BusDirection dir, int32 index,
                                Vst::BusInfo &bus) override;
  tresult PLUGIN_API activateBus(Vst::MediaType type, Vst::BusDirection dir, int32 index,
                                 TBool state) override;

  tresult PLUGIN_API setIoMode(Vst::IoMode mode) override;

  // from IEditController
  tresult PLUGIN_API setComponentHandler(Vst::IComponentHandler *handler) override;

  //----from IEditControllerEx1--------------------------------
  tresult PLUGIN_API setComponentState(IBStream * /*state*/) override;
  IPlugView *PLUGIN_API createView(FIDString name) override;
  /** Gets for a given paramID and normalized value its associated string representation. */
  tresult PLUGIN_API getParamStringByValue(Vst::ParamID id, Vst::ParamValue valueNormalized /*in*/,
                                           Vst::String128 string /*out*/) override;
  /** Gets for a given paramID and string its normalized value. */
  tresult PLUGIN_API getParamValueByString(Vst::ParamID id, Vst::TChar *string /*in*/,
                                           Vst::ParamValue &valueNormalized /*out*/) override;

  //----from IMidiMapping--------------------------------------
  tresult PLUGIN_API getMidiControllerAssignment(int32 busIndex, int16 channel,
                                                 Vst::CtrlNumber midiControllerNumber,
                                                 Vst::ParamID &id /*out*/) override;

  //----from IInfoListener--------------------------------------
  tresult PLUGIN_API setChannelContextInfos(Vst::IAttributeList *list /*in*/) override;

  //----from IPrefetchableSupport--------------------------------
  tresult PLUGIN_API getPrefetchableSupport(Vst::PrefetchableSupport &prefetchable /*out*/) override;

  //----from INoteExpressionController-------------------------
  /** Returns number of supported note change types for event bus index and channel. */
  int32 PLUGIN_API getNoteExpressionCount(int32 busIndex, int16 channel) override;

  /** Returns note change type info. */
  tresult PLUGIN_API getNoteExpressionInfo(int32 busIndex, int16 channel, int32 noteExpressionIndex,
                                           Vst::NoteExpressionTypeInfo &info /*out*/) override;

  /** Gets a user readable representation of the normalized note change value. */
  tresult PLUGIN_API getNoteExpressionStringByValue(int32 busIndex, int16 channel,
                                                    Vst::NoteExpressionTypeID id,
                                                    Vst::NoteExpressionValue valueNormalized /*in*/,
                                                    Vst::String128 string /*out*/) override;

  /** Converts the user readable representation to the normalized note change value. */
  tresult PLUGIN_API getNoteExpressionValueByString(
      int32 busIndex, int16 channel, Vst::NoteExpressionTypeID id, const Vst::TChar *string /*in*/,
      Vst::NoteExpressionValue &valueNormalized /*out*/) override;

  //---IUnitInfo--------------------------------------------------------------------------

  tresult PLUGIN_API getUnitByBus(Vst::MediaType /*type*/, Vst::BusDirection /*dir*/, int32 /*busIndex*/,
                                  int32 /*channel*/, Vst::UnitID & /*unitId*/ /*out*/) SMTG_OVERRIDE;

  // units selection --------------------
  Vst::UnitID PLUGIN_API getSelectedUnit() SMTG_OVERRIDE
  {
    return selectedUnit;
  }
  tresult PLUGIN_API selectUnit(Vst::UnitID unitId) SMTG_OVERRIDE
  {
    selectedUnit = unitId;
    return kResultTrue;
  }

  //---IContextMenuTarget ----------------------------------------------------------------
  tresult PLUGIN_API executeMenuItem(int32 tag) override;

  //----from ARA::IPlugInEntryPoint
  ARAFactoryPtr PLUGIN_API getFactory() override;
  ARAPlugInExtensionInstancePtr PLUGIN_API
  bindToDocumentController(ARADocumentControllerRef documentControllerRef) override;

  //----from ARA::IPlugInEntryPoint2---------------------------
  ARAPlugInExtensionInstancePtr PLUGIN_API bindToDocumentControllerWithRoles(
      ARADocumentControllerRef documentControllerRef, ARAPlugInInstanceRoleFlags knownRoles,
      ARAPlugInInstanceRoleFlags assignedRoles) override;

  //----from Presonus::GainReduction---------------------------
  double PLUGIN_API getGainReductionValueInDb() override;

  //---Interface--------------------------------------------------------------------------
  OBJ_METHODS(ClapAsVst3, SingleComponentEffect)
  DEFINE_INTERFACES
  // dynamic interfaces
  if (::Steinberg::FUnknownPrivate::iidEqual(CLAP_WRAPPER_QUERIED_IID, IMidiMapping::iid))
  {
    // when queried for the IMididMapping interface, check if the CLAP supports MIDI dialect on the MIDI Input busses and only return IMidiMapping then
    if (_useIMidiMapping)
    {
      DEF_INTERFACE(IMidiMapping)
    }
  }
  if (::Steinberg::FUnknownPrivate::iidEqual(CLAP_WRAPPER_QUERIED_IID, IContextMenuTarget::iid))
  {
    if (_plugin && _plugin->_ext._contextmenu)
    {
      DEF_INTERFACE(IContextMenuTarget);
    }
  }
  if (::Steinberg::FUnknownPrivate::iidEqual(CLAP_WRAPPER_QUERIED_IID, IPlugInEntryPoint::iid))
  {
    if (_plugin && _plugin->_ext._ara)
    {
      DEF_INTERFACE(IPlugInEntryPoint)
    }
  }
  if (::Steinberg::FUnknownPrivate::iidEqual(CLAP_WRAPPER_QUERIED_IID, IPlugInEntryPoint2::iid))
  {
    if (_plugin && _plugin->_ext._ara)
    {
      DEF_INTERFACE(IPlugInEntryPoint2)
    }
  }
  if (::Steinberg::FUnknownPrivate::iidEqual(CLAP_WRAPPER_QUERIED_IID,
                                             Presonus::IGainReductionInfo::iid))
  {
    if (_plugin && _plugin->_ext._gainreduc)
    {
      DEF_INTERFACE(Presonus::IGainReductionInfo);
    }
  }
  if (::Steinberg::FUnknownPrivate::iidEqual(CLAP_WRAPPER_QUERIED_IID,
                                             Steinberg::Vst::ChannelContext::IInfoListener::iid))
  {
    if (_plugin && _plugin->_ext._trackinfo)
    {
      DEF_INTERFACE(Steinberg::Vst::ChannelContext::IInfoListener);
    }
  }

  if (::Steinberg::FUnknownPrivate::iidEqual(CLAP_WRAPPER_QUERIED_IID,
                                             Steinberg::Vst::IPrefetchableSupport::iid))
  {
    if (_plugin && _plugin->_ext._render)
    {
      DEF_INTERFACE(Steinberg::Vst::IPrefetchableSupport);
    }
  }

  // add any other interfaces here:
  //if (::Steinberg::FUnknownPrivate::iidEqual(CLAP_WRAPPER_QUERIED_IID, IExampleSomething::iid))
  //{
  //  DEF_INTERFACE(IExampleSomething)
  //}

  DEF_INTERFACE(INoteExpressionController)
  // tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override;
  END_DEFINE_INTERFACES(SingleComponentEffect)
  REFCOUNT_METHODS(SingleComponentEffect);

  IPtr<Steinberg::Vst::IComponentHandler3> componentHandler3 = nullptr;
  IPtr<Steinberg::Vst::IContextMenu> vst3ContextMenu = nullptr;
  IPtr<Steinberg::Vst::IHostApplication> vst3HostApplication = nullptr;
  std::string wrapper_hostname = "CLAP-As-VST3-Wrapper";
  std::string underlying_hostname;
  std::vector<wrapper_context_menu_item> contextmenuitems;
  uint32_t vst3ContextMenuParamID = 0;

  void clearContextMenu();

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

  bool track_info_get(clap_track_info_t *info) override;

  // clap_timer support
  bool register_timer(uint32_t period_ms, clap_id *timer_id) override;
  bool unregister_timer(clap_id timer_id) override;

  const char *host_get_name() override;
  const char *wrapper_flavor() const override
  {
    return CLAP_WRAPPER_HOST_FLAVOR_VST3;
  }
  const char *underlying_host_name() const override
  {
    return underlying_hostname.empty() ? nullptr : underlying_hostname.c_str();
  }

  bool supportsContextMenu() const override;
  // context_menu
  bool context_menu_populate(const clap_context_menu_target_t *target,
                             const clap_context_menu_builder_t *builder) override;
  bool context_menu_perform(const clap_context_menu_target_t *target, clap_id action_id) override;
  bool context_menu_can_popup() override;
  bool context_menu_popup(const clap_context_menu_target_t *target, int32_t screen_index, int32_t x,
                          int32_t y) override;

#if LIN
  bool register_fd(int fd, clap_posix_fd_flags_t flags) override;
  bool modify_fd(int fd, clap_posix_fd_flags_t flags) override;
  bool unregister_fd(int fd) override;
#endif

 public:
  //----from IPlugObject
  void onIdle() override;
#if LIN
  // While an editor is open the host's run loop drives onIdle() on the real
  // main thread and the Linux helper thread stands down. \see attachTimers()
  //
  // Called on the helper thread, which is why _iRunLoop is atomic.
  bool hasOwnIdleSource() const override
  {
    return _iRunLoop.load() != nullptr;
  }
#endif

 private:
  std::vector<clap_id> _gesturedparameters;
  // from Clap::IAutomation
  void onBeginEdit(clap_id id) override;
  void onPerformEdit(const clap_event_param_value_t *value) override;
  void onEndEdit(clap_id id) override;
  void onRequestPresetLoad(size_t presetIndex) override;

  //---from Clap::IHost, preset-load ---------------
  void preset_loaded(uint32_t locationKind, const char *location, const char *loadKey) override;
  void preset_load_error(uint32_t locationKind, const char *location, const char *loadKey,
                         int32_t osError, const char *msg) override;

  //---program lists, for the preset list -----------
  // The preset list is answered from the index rather than from a
  // Steinberg::Vst::ProgramList object, because the index fills in on a
  // background thread and a ProgramList cannot be emptied once built. The MIDI
  // "Program Changes" lists still come from the SDK, so both paths have to
  // coexist here.
  Steinberg::int32 PLUGIN_API getProgramListCount() override;
  Steinberg::tresult PLUGIN_API getProgramListInfo(Steinberg::int32 listIndex,
                                                   Vst::ProgramListInfo &info /*out*/) override;
  Steinberg::tresult PLUGIN_API getProgramName(Vst::ProgramListID listId, Steinberg::int32 programIndex,
                                               Vst::String128 name /*out*/) override;

  // information function to enable/disable the IMIDIMapping interface
  bool checkMIDIDialectSupport();

 private:
  // helper functions
  void addAudioBusFrom(uint32_t index, const clap_audio_port_info_t *info, bool is_input);
  // the VST3 arrangement a CLAP port describes: its channel map when it implements
  // clap.surround or clap.ambisonic, and otherwise a guess from the channel count
  Vst::SpeakerArrangement speakerArrangementFor(uint32_t index, const clap_audio_port_info_t *info,
                                                bool is_input);
  void addMIDIBusFrom(const clap_note_port_info_t *info, uint32_t index, bool is_input);
  void updateAudioBusses();

  Vst::UnitID getOrCreateUnitInfo(const char *modulename);
  std::map<std::string, Vst::UnitID> _moduleToUnit;

  // pulls current values from the CLAP plugin's params extension into our VST3 parameter tree
  // (used by both setState and param_rescan)
  void syncParameterValuesFromClap();

  Clap::Library *_library = nullptr;
  int _libraryIndex = 0;
  std::shared_ptr<Clap::Plugin> _plugin;
  clap_plugin_as_vst3_t *_vst3specifics = nullptr;
  Clap::ProcessAdapter *_processAdapter = nullptr;
  WrappedView *_wrappedview = nullptr;

  void *_creationcontext;  // context from the CLAP library

  // track info
  std::unique_ptr<clap_track_info_t> _trackInfo;

  // plugin state
  bool _active = false;
  os::State _os_attached;
  bool _processing = false;

  std::atomic<bool> _processEverCalled{false};
  std::mutex _processingLock;
  std::atomic_bool _requestedFlush = false;
  ClapWrapper::detail::shared::SpinLock _processOrFlushLock;

  std::atomic_bool _requestUICallback = false;
  std::atomic_bool _requestRestart = false;
  // The audio thread asked us to check the tail on the UI thread.
  std::atomic_bool _tailUpdateRequested = false;
  // The last tail we notified the host about, or the tail at first activation.
  std::optional<uint32> _lastNotifiedTailSamples;

  // Held by whichever thread is currently acting as this plug-in's main thread:
  // the host's, or the Linux helper standing in for it while no editor is open.
  // The VST3 entry points a host is expected to call on the main thread take it
  // too, so that the two cannot be inside the plug-in at the same time.
  // Recursive because a plug-in reaches back into the wrapper from within
  // on_main_thread().
  //
  // Lock order is helper-then-plug-object: never call os::attach(), os::detach()
  // or os::idleSourceChanged() while holding this.
  std::recursive_mutex _mainThreadLock;
  // The wrapper is inside the CLAP activate() call.
  std::atomic_bool _activating = false;
  // The plug-in asked for a latency notification during activate().
  bool _latencyUpdateRequested = false;
  // The host requested latency while the CLAP plug-in was inactive.
  bool _missedLatencyRequest = false;
  // Last latency we read from the plug-in.
  uint32 _lastKnownLatency = 0;

  std::thread::id _main_thread_id{};
  static const uint32_t _gui_invalid_size = 0xffffffff;
  std::atomic<uint32_t> _gui_resize_request = _gui_invalid_size;

  // the queue from audiothread to UI thread
  ClapWrapper::detail::shared::fixedqueue<queueEvent, 8192> _queueToUI;

  // set by param_rescan() whenever it syncs values, cleared and checked by setState()
  bool _paramValuesSyncedDuringLoad{false};

  // ---- clap.preset-load, published as a VST3 program list ----
  // Built in setupParameters() when the plugin implements preset-load. The
  // index itself is shared per module and crawls on a background thread, so
  // the list can be empty here and fill in later; onPresetIndexComplete() is
  // what tells the host to look again. The selector always exists once an index
  // does - hidden while the crawl runs - and onIdle() grows it in place.
  void setupPresets();
  void onPresetIndexComplete();
  // The selector parameter, or nullptr. Its presetCount() - never the live size
  // of _presetIndex - is what the host has been told about.
  Vst3Parameter *presetSelector() const;
  // Moves the selector to `index` and tells the host, as a bracketed edit.
  void moveSelectorTo(Vst3Parameter &param, size_t index);
  bool isPresetProgramList(Vst::ProgramListID listId) const
  {
    return _presetParamId != Vst::kNoParamId && listId == (Vst::ProgramListID)_presetParamId;
  }

  std::shared_ptr<Clap::PresetIndex> _presetIndex;
  uint64_t _presetIndexToken = 0;
  // The program list id and the selector parameter id are deliberately the
  // same number - that is how VST3 ties a unit's program list to the
  // parameter a host moves to change program.
  Vst::ParamID _presetParamId = Vst::kNoParamId;
  Vst::UnitID _presetUnitId = Vst::kRootUnitId;
  // Set from the audio thread by onRequestPresetLoad(), drained in onIdle().
  // Coalescing is correct: three program changes in one block should load the
  // last preset, not three.
  //
  // One word carries two facts, on purpose:
  //
  //   >= 0                    a preset the host asked for, not yet loaded
  //   kNoPresetRequest        nothing pending
  //   kAdoptNextPresetValue   armed by a successful setState(): the next
  //                           selector value the host sends is where the
  //                           host's selector stands, not a preset to load
  //
  // One word is what closes the race: setState() arms and drops in a single
  // store, the audio thread decides and publishes in a single compare-exchange
  // (\see onRequestPresetLoad). Armed by setState() and nowhere else, so a
  // fresh instance's first program change is a real one.
  static constexpr int64_t kNoPresetRequest = -1;
  static constexpr int64_t kAdoptNextPresetValue = -2;
  std::atomic<int64_t> _presetLoadRequest{kNoPresetRequest};
  // The selector value already in effect: the index onIdle() last acted on,
  // or the one preset_loaded() resolved. A parameter change is only a request
  // when it names something else.
  //
  // Both halves of that matter. preset_loaded() tells the host where the
  // selector now stands, and a host that hands that value straight back would
  // be asking for the preset that has just been loaded - a loop that reloads
  // the plugin's entire state for as long as the instance lives, discarding
  // whatever the user edited in between. A host is also entitled to send a
  // program list parameter's current value in every process block, which is
  // the same request arriving from the other side.
  //
  // Written on the main thread (onIdle, preset_loaded), read on the audio
  // thread (onRequestPresetLoad).
  std::atomic<int64_t> _presetIndexInEffect{-1};
  // Set when the crawl finishes; onIdle() turns it into the host notification,
  // because notifyProgramListChange() is not for a background thread.
  std::atomic<bool> _presetListChanged{false};

  // for IMidiMapping
  bool _useIMidiMapping = false;
  Vst::ParamID _IMidiMappingIDs[16][Vst::ControllerNumbers::kCountCtrlNumber] =
      {};  // 16 MappingIDs for 16 Channels
  bool _IMidiMappingEasy = true;
  uint8_t _numMidiChannels = 16;
  uint32_t _largestBlocksize = 0;

  // for timer
  struct TimerObject
  {
    uint32_t period = 0;  // if period is 0 the entry is unused (and can be reused)
    uint64_t nexttick = 0;
    clap_id timer_id = 0;
#if LIN
    Steinberg::IPtr<Steinberg::Linux::ITimerHandler> handler = nullptr;
#endif
  };
  std::vector<TimerObject> _timersObjects;

#if LIN
  Steinberg::IPtr<Steinberg::Linux::ITimerHandler> _idleHandler;

  void attachTimers(Steinberg::Linux::IRunLoop *);
  void detachTimers(Steinberg::Linux::IRunLoop *);
  // Written on the host's main thread, read from the helper thread; every
  // write to null is followed by os::idleSourceChanged() to wake the helper.
  std::atomic<Steinberg::Linux::IRunLoop *> _iRunLoop{nullptr};
#endif

#if LIN
  // for timer
  struct PosixFDObject
  {
    PosixFDObject(int f, clap_posix_fd_flags_t fl) : fd(f), flags(fl)
    {
    }
    int fd = 0;
    clap_posix_fd_flags_t flags = 0;
    Steinberg::IPtr<Steinberg::Linux::IEventHandler> handler = nullptr;
  };
  std::vector<PosixFDObject> _posixFDObjects;

  void attachPosixFD(Steinberg::Linux::IRunLoop *);
  void detachPosixFD(Steinberg::Linux::IRunLoop *);
#endif

 public:
  void fireTimer(clap_id timer_id);
  void firePosixFDIsSet(int fd, clap_posix_fd_flags_t flags);

 private:
  // INoteExpression
  Vst::NoteExpressionTypeContainer _noteExpressions;

  // add a copiler options for which NE to support
  uint32_t _expressionmap =
#if CLAP_SUPPORTS_ALL_NOTE_EXPRESSIONS
      clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_ALL;
#else
      clap_supported_note_expressions::AS_VST3_NOTE_EXPRESSION_PRESSURE;
#endif
  std::vector<Vst::UnitID> _MIDIUnits;
};
