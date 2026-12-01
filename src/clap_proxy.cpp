#include "clap_proxy.h"
#include "detail/clap/fsutil.h"
#include <cstring>

#if __APPLE__
#include <TargetConditionals.h>
#endif

#if MAC || LIN
#include <iostream>
#define OutputDebugString(x) std::cout << __FILE__ << ":" << __LINE__ << " " << (x) << std::endl;
#define OutputDebugStringA(x) std::cout << __FILE__ << ":" << __LINE__ << " " << (x) << std::endl;
#endif
#if WIN
#include <crtdbg.h>
#endif

namespace Clap
{
namespace HostExt
{
static Plugin *self(const clap_host_t *host)
{
  return static_cast<Plugin *>(host->host_data);
}

void host_log(const clap_host_t *host, clap_log_severity severity, const char *msg)
{
  self(host)->log(severity, msg);
}

clap_host_log_t log = {host_log};

void rescan(const clap_host_t *host, clap_param_rescan_flags flags)
{
  self(host)->param_rescan(flags);
}

// Clears references to a parameter.
// [main-thread]
void clear(const clap_host_t *host, clap_id param_id, clap_param_clear_flags flags)
{
}

// Request a parameter flush.
//
// If the plugin is processing, this will result in no action. The process call
// will run normally. If plugin isn't processing, the host will make a subsequent
// call to clap_plugin_params->flush(). As a result, this function is always
// safe to call from a non-audio thread (typically the UI thread on a gesture)
// whether processing is active or not.
//
// This must not be called on the [audio-thread].
// [thread-safe,!audio-thread]
void request_flush(const clap_host_t *host)
{
  self(host)->param_request_flush();
}
clap_host_params_t params = {rescan, clear, request_flush};

bool is_main_thread(const clap_host_t *host)
{
  return self(host)->is_main_thread();
}

// Returns true if "this" thread is one of the audio threads.
// [thread-safe]
bool is_audio_thread(const clap_host_t *host)
{
  return self(host)->is_audio_thread();
}

clap_host_thread_check_t threadcheck = {is_main_thread, is_audio_thread};

static void resize_hints_changed(const clap_host_t *host)
{
  self(host)->resize_hints_changed();
}
static bool request_resize(const clap_host_t *host, uint32_t width, uint32_t height)
{
  return self(host)->request_resize(width, height);
}
static bool request_show(const clap_host_t *host)
{
  return self(host)->request_show();
}
static bool request_hide(const clap_host_t *host)
{
  return self(host)->request_hide();
}
static void closed(const clap_host_t *host, bool was_destroyed)
{
  self(host)->closed(was_destroyed);
}

const clap_host_gui hostgui = {resize_hints_changed, request_resize, request_show, request_hide, closed};

const clap_host_timer_support hosttimer = {
    /* register_timer */ [](const clap_host_t *host, uint32_t period_ms, clap_id *timer_id) -> bool
    { return self(host)->register_timer(period_ms, timer_id); },
    /* unregister_timer */
    [](const clap_host_t *host, clap_id timer_id) -> bool
    { return self(host)->unregister_timer(timer_id); }};

#if LIN
const clap_host_posix_fd_support hostposixfd = {
    [](const clap_host_t *host, int fd, clap_posix_fd_flags_t flags) -> bool
    { return self(host)->register_fd(fd, flags); },
    [](const clap_host_t *host, int fd, clap_posix_fd_flags_t flags) -> bool
    { return self(host)->modify_fd(fd, flags); },
    [](const clap_host_t *host, int fd) -> bool { return self(host)->unregister_fd(fd); }};
#endif

const clap_host_latency latency = {[](const clap_host_t *host) -> void
                                   { self(host)->latency_changed(); }};

const clap_host_state_t state = {[](const clap_host_t *host) -> void { self(host)->mark_dirty(); }};

const clap_host_context_menu_t context_menu = {
    /* populate */
    [](const clap_host_t *host, const clap_context_menu_target_t *target,
       const clap_context_menu_builder_t *builder) -> bool
    { return self(host)->context_menu_populate(target, builder); },
    /* perform */
    [](const clap_host_t *host, const clap_context_menu_target_t *target, clap_id action_id) -> bool
    { return self(host)->context_menu_perform(target, action_id); },
    /* can_popup */
    [](const clap_host_t *host) -> bool { return self(host)->context_menu_can_popup(); },
    /* popup */
    [](const clap_host_t *host, const clap_context_menu_target_t *target, int32_t screen_index,
       int32_t x, int32_t y) -> bool
    { return self(host)->context_menu_popup(target, screen_index, x, y); }};

static void tail_changed(const clap_host_t *host)
{
  self(host)->tail_changed();
}

const clap_host_tail tail = {tail_changed};

static bool track_info_get(const clap_host_t *host, clap_track_info_t *info)
{
  return self(host)->track_info_get(info);
}

const clap_host_track_info trackinfo = {track_info_get};

const clap_wrapper_host_information_t wrapper_host_information = {
    [](const clap_host_t *host) -> const char * { return self(host)->wrapper_flavor(); },
    [](const clap_host_t *host) -> const char * { return self(host)->underlying_host_name(); }};

const clap_wrapper_host_audio_workgroup_t audio_workgroup = {[](const clap_host_t *host) -> void *
                                                             { return self(host)->audio_workgroup(); }};

const clap_host_preset_load_t preset_load = {
    /* on_error */
    [](const clap_host_t *host, uint32_t location_kind, const char *location, const char *load_key,
       int32_t os_error, const char *msg) -> void
    { self(host)->preset_load_error(location_kind, location, load_key, os_error, msg); },
    /* loaded */
    [](const clap_host_t *host, uint32_t location_kind, const char *location,
       const char *load_key) -> void { self(host)->preset_loaded(location_kind, location, load_key); }};

}  // namespace HostExt

std::shared_ptr<Plugin> Plugin::createInstance(const clap_plugin_factory *factory, const std::string &id,
                                               Clap::IHost *host)
{
  auto plug = std::shared_ptr<Plugin>(new Plugin(host));
  auto instance = factory->create_plugin(factory, plug->getClapHostInterface(), id.c_str());
  if (instance)
  {
    if (!plug->connectClap(instance)) return nullptr;
  }
  else
  {
    plug.reset();
  }
  return plug;
}

std::shared_ptr<Plugin> Plugin::createInstance(const clap_plugin_factory *factory, size_t idx,
                                               Clap::IHost *host)
{
  auto pc = factory->get_plugin_count(factory);
  if (idx >= pc) return nullptr;
  auto desc = factory->get_plugin_descriptor(factory, (uint32_t)idx);
  return createInstance(factory, desc->id, host);
}

std::shared_ptr<Plugin> Plugin::createInstance(Clap::Library &library, size_t index, IHost *host)
{
  if (library.plugins.size() > index)
  {
    auto plug = std::shared_ptr<Plugin>(new Plugin(host));
    auto instance = library._pluginFactory->create_plugin(
        library._pluginFactory, plug->getClapHostInterface(), library.plugins[index]->id);
    if (instance)
    {
      if (!plug->connectClap(instance)) return nullptr;
    }
    else
    {
      plug.reset();
    }
    return plug;
  }
  return nullptr;
}

Plugin::Plugin(IHost *host)
  : _host{CLAP_VERSION,
          this,
          host->host_get_name(),
          "The CLAP Wrapper Team",
          "https://github.com/free-audio/clap-wrapper",
          CLAP_WRAPPER_VERSION,
          Plugin::clapExtension,
          Plugin::clapRequestRestart,
          Plugin::clapRequestProcess,
          Plugin::clapRequestCallback}
  , _parentHost(host)
{
}

template <typename T>
void getExtension(const clap_plugin_t *plugin, T &ref, const char *name)
{
  ref = static_cast<T>(plugin->get_extension(plugin, name));
}

bool Plugin::connectClap(const clap_plugin_t *clap)
{
  _plugin = clap;

  // initialize the plugin
  if (!_plugin->init(_plugin))
  {
    _plugin->destroy(_plugin);
    _plugin = nullptr;
    return false;
  }

  // if successful, query the extensions the wrapper might want to use
  getExtension(_plugin, _ext._state, CLAP_EXT_STATE);
  getExtension(_plugin, _ext._params, CLAP_EXT_PARAMS);
  getExtension(_plugin, _ext._audioports, CLAP_EXT_AUDIO_PORTS);
  getExtension(_plugin, _ext._configurable_audio_ports, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS);
  if (!_ext._configurable_audio_ports)
    getExtension(_plugin, _ext._configurable_audio_ports, CLAP_EXT_CONFIGURABLE_AUDIO_PORTS_COMPAT);
  getExtension(_plugin, _ext._surround, CLAP_EXT_SURROUND);
  if (!_ext._surround) getExtension(_plugin, _ext._surround, CLAP_EXT_SURROUND_COMPAT);
  getExtension(_plugin, _ext._ambisonic, CLAP_EXT_AMBISONIC);
  if (!_ext._ambisonic) getExtension(_plugin, _ext._ambisonic, CLAP_EXT_AMBISONIC_COMPAT);
  getExtension(_plugin, _ext._audio_ports_activation, CLAP_EXT_AUDIO_PORTS_ACTIVATION);
  if (!_ext._audio_ports_activation)
    getExtension(_plugin, _ext._audio_ports_activation, CLAP_EXT_AUDIO_PORTS_ACTIVATION_COMPAT);
  getExtension(_plugin, _ext._noteports, CLAP_EXT_NOTE_PORTS);
  getExtension(_plugin, _ext._latency, CLAP_EXT_LATENCY);
  getExtension(_plugin, _ext._render, CLAP_EXT_RENDER);
  getExtension(_plugin, _ext._tail, CLAP_EXT_TAIL);
  getExtension(_plugin, _ext._gui, CLAP_EXT_GUI);
  getExtension(_plugin, _ext._timer, CLAP_EXT_TIMER_SUPPORT);
  getExtension(_plugin, _ext._trackinfo, CLAP_EXT_TRACK_INFO);
  getExtension(_plugin, _ext._ara, CLAP_EXT_ARA_PLUGINEXTENSION);

  getExtension(_plugin, _ext._contextmenu, CLAP_EXT_CONTEXT_MENU);
  if (_ext._contextmenu == nullptr)
  {
    getExtension(_plugin, _ext._contextmenu, CLAP_EXT_CONTEXT_MENU_COMPAT);
  }

  getExtension(_plugin, _ext._gainreduc, CLAP_EXT_GAIN_ADJUSTMENT_METERING);

  getExtension(_plugin, _ext._preset_load, CLAP_EXT_PRESET_LOAD);
  if (!_ext._preset_load) getExtension(_plugin, _ext._preset_load, CLAP_EXT_PRESET_LOAD_COMPAT);
  getExtension(_plugin, _ext._remote_controls, CLAP_EXT_REMOTE_CONTROLS);
  if (_ext._remote_controls == nullptr)
  {
    getExtension(_plugin, _ext._remote_controls, CLAP_EXT_REMOTE_CONTROLS_COMPAT);
  }
  getExtension(_plugin, _ext._auv2_param_ordering, CLAP_PLUGIN_AUV2_PARAM_ORDERING);
  getExtension(_plugin, _ext._standalone_features, CLAP_WRAPPER_STANDALONE_FEATURES);

#if LIN
  getExtension(_plugin, _ext._posixfd, CLAP_EXT_POSIX_FD_SUPPORT);
#endif

  if (_ext._gui)
  {
    const char *api;
#if WIN
    api = CLAP_WINDOW_API_WIN32;
#endif
#if MAC
#if TARGET_OS_IPHONE
    api = CLAP_WINDOW_API_UIKIT;
#else
    api = CLAP_WINDOW_API_COCOA;
#endif
#endif
#if LIN
    api = CLAP_WINDOW_API_X11;
#endif

    if (!_ext._gui->is_api_supported(_plugin, api, false))
    {
      // disable GUI if the hosted plugin doesn't support this platform's
      // expected window API
      _ext._gui = nullptr;
    }
  }
  return true;
}

Plugin::~Plugin()
{
  if (_plugin)
  {
    _plugin->destroy(_plugin);
    _plugin = nullptr;
  }
}

void Plugin::schnick()
{
}

bool Plugin::initialize()
{
  // first check for specifics, so they are present in the
  // setup of busses
  _parentHost->setupWrapperSpecifics(_plugin);

  if (_ext._audioports)
  {
    _parentHost->setupAudioBusses(_plugin, _ext._audioports);
  }
  if (_ext._noteports)
  {
    _parentHost->setupMIDIBusses(_plugin, _ext._noteports);
  }
  if (_ext._params)
  {
    _parentHost->setupParameters(_plugin, _ext._params);
  }

  return true;
}

void Plugin::terminate()
{
  _plugin->destroy(_plugin);
  _plugin = nullptr;
}

void Plugin::setSampleRate(double sampleRate)
{
  _audioSetup.sampleRate = sampleRate;
}

void Plugin::setBlockSizes(uint32_t minFrames, uint32_t maxFrames)
{
  _audioSetup.minFrames = minFrames;
  _audioSetup.maxFrames = maxFrames;
}

void Plugin::setBusActivation(bool isInput, uint32_t busIndex, bool active)
{
  if (_ext._audio_ports_activation)
  {
    _ext._audio_ports_activation->set_active(_plugin, isInput, busIndex, active, 32);
  }
}

bool Plugin::load(const clap_istream_t *stream) const
{
  if (_ext._state)
  {
    return _ext._state->load(_plugin, stream);
  }
  return false;
}

bool Plugin::loadPresetFromLocation(uint32_t locationKind, const char *location,
                                    const char *loadKey) const
{
  if (!supportsPresetLoad()) return false;
  return _ext._preset_load->from_location(_plugin, locationKind, location, loadKey);
}

bool Plugin::save(const clap_ostream_t *stream) const
{
  if (_ext._state)
  {
    return _ext._state->save(_plugin, stream);
  }
  return false;
}

bool Plugin::activate() const
{
  return _plugin->activate(_plugin, _audioSetup.sampleRate, _audioSetup.minFrames,
                           _audioSetup.maxFrames);
}

void Plugin::deactivate() const
{
  _plugin->deactivate(_plugin);
}

bool Plugin::start_processing()
{
  auto thisFn = AlwaysAudioThread();
  return _plugin->start_processing(_plugin);
}

void Plugin::stop_processing()
{
  auto thisFn = AlwaysAudioThread();
  _plugin->stop_processing(_plugin);
}

void Plugin::reset()
{
  auto thisFn = AlwaysAudioThread();
  _plugin->reset(_plugin);
}

//void Plugin::process(const clap_process_t* data)
//{
//  auto thisFn = AlwaysAudioThread();
//  _plugin->process(_plugin, data);
//}

/*
const clap_plugin_gui_t* Plugin::getUI() const
{
  if (_ext._gui)
  {
    if (_ext._gui->is_api_supported(_plugin, CLAP_WINDOW_API_WIN32, false))
    {
      // _ext._g
    }
  }
  return nullptr;
}
*/

void Plugin::mark_dirty()
{
  _parentHost->mark_dirty();
}

void Plugin::latency_changed()
{
  _parentHost->latency_changed();
}

void Plugin::preset_loaded(uint32_t locationKind, const char *location, const char *loadKey)
{
  _parentHost->preset_loaded(locationKind, location, loadKey);
}

void Plugin::preset_load_error(uint32_t locationKind, const char *location, const char *loadKey,
                               int32_t osError, const char *msg)
{
  _parentHost->preset_load_error(locationKind, location, loadKey, osError, msg);
}

void Plugin::tail_changed()
{
  _parentHost->tail_changed();
}

bool Plugin::context_menu_populate(const clap_context_menu_target_t *target,
                                   const clap_context_menu_builder_t *builder)
{
  if (_parentHost->supportsContextMenu())
  {
    return this->_parentHost->context_menu_populate(target, builder);
  }

  // don't interfere with the context menu building
  return true;
}

bool Plugin::context_menu_perform(const clap_context_menu_target_t *target, clap_id action_id)
{
  return this->_parentHost->context_menu_perform(target, action_id);
}

bool Plugin::context_menu_can_popup()
{
  return this->_parentHost->supportsContextMenu();
}

bool Plugin::context_menu_popup(const clap_context_menu_target_t *target, int32_t screen_index,
                                int32_t x, int32_t y)
{
  return this->_parentHost->context_menu_popup(target, screen_index, x, y);
}

void Plugin::log(clap_log_severity severity, const char *msg)
{
  std::string n;
  switch (severity)
  {
    case CLAP_LOG_DEBUG:
      n.append("PLUGIN: DEBUG: ");
      break;
    case CLAP_LOG_INFO:
      n.append("PLUGIN: INFO: ");
      break;
    case CLAP_LOG_WARNING:
      n.append("PLUGIN: WARNING: ");
      break;
    case CLAP_LOG_ERROR:
      n.append("PLUGIN: ERROR: ");
      break;
    case CLAP_LOG_FATAL:
      n.append("PLUGIN: FATAL: ");
      break;
    case CLAP_LOG_PLUGIN_MISBEHAVING:
      n.append("PLUGIN: MISBEHAVING: ");
      break;
    case CLAP_LOG_HOST_MISBEHAVING:
      n.append("PLUGIN: HOST MISBEHAVING: ");
#if WIN
      OutputDebugStringA(msg);
      _CrtDbgBreak();
#endif
#if MAC
      fprintf(stderr, "%s\n", msg);
#endif
      break;
  }
  n.append(msg);
#if WIN
  OutputDebugStringA(n.c_str());
  OutputDebugStringA("\n");
#endif
#if MAC
  fprintf(stderr, "%s\n", n.c_str());
#endif
}

static thread_local uint32_t g_main_thread_override = 0;
static thread_local uint32_t g_audio_thread_override = 0;

bool Plugin::is_main_thread() const
{
  if (g_main_thread_override > 0)
  {
    return true;
  }
  return _main_thread_id == std::this_thread::get_id();
}

bool Plugin::is_audio_thread() const
{
  if (g_audio_thread_override > 0)
  {
    return true;
  }
  return !(_main_thread_id == std::this_thread::get_id());
}

CLAP_NODISCARD Raise Plugin::AlwaysAudioThread()
{
  return Raise(g_audio_thread_override);
}

CLAP_NODISCARD Raise Plugin::AlwaysMainThread()
{
  return Raise(g_main_thread_override);
}

void Plugin::param_rescan(clap_param_rescan_flags flags)
{
  _parentHost->param_rescan(flags);
}

void Plugin::param_clear(clap_id param, clap_param_clear_flags flags)
{
  _parentHost->param_clear(param, flags);
}
void Plugin::param_request_flush()
{
  _parentHost->param_request_flush();
}

// Query an extension.
// [thread-safe]
const void *Plugin::clapExtension(const clap_host *host, const char *extension)
{
  // TODO: add 'audio-ports' host-side extension
  if (!strcmp(extension, CLAP_EXT_LOG)) return &HostExt::log;
  if (!strcmp(extension, CLAP_EXT_PARAMS)) return &HostExt::params;
  if (!strcmp(extension, CLAP_EXT_TRACK_INFO)) return &HostExt::trackinfo;
  if (!strcmp(extension, CLAP_EXT_THREAD_CHECK)) return &HostExt::threadcheck;
  if (!strcmp(extension, CLAP_EXT_GUI)) return &HostExt::hostgui;
  if (!strcmp(extension, CLAP_EXT_TIMER_SUPPORT)) return &HostExt::hosttimer;
  if (!strcmp(extension, CLAP_EXT_LATENCY)) return &HostExt::latency;
  if (!strcmp(extension, CLAP_EXT_TAIL)) return &HostExt::tail;
  if (!strcmp(extension, CLAP_EXT_STATE)) return &HostExt::state;
  if (!strcmp(extension, CLAP_EXT_CONTEXT_MENU)) return &HostExt::context_menu;
  if (!strcmp(extension, CLAP_EXT_PRESET_LOAD) || !strcmp(extension, CLAP_EXT_PRESET_LOAD_COMPAT))
    return &HostExt::preset_load;
  if (!strcmp(extension, CLAP_WRAPPER_HOST_INFORMATION)) return &HostExt::wrapper_host_information;
  if (!strcmp(extension, CLAP_WRAPPER_STANDALONE_FEATURES))
    return HostExt::self(host)->standalone_features();
  if (!strcmp(extension, CLAP_WRAPPER_HOST_AUDIO_WORKGROUP))
    return HostExt::self(host)->offers_audio_workgroup() ? &HostExt::audio_workgroup : nullptr;

#if LIN
  if (!strcmp(extension, CLAP_EXT_POSIX_FD_SUPPORT)) return &HostExt::hostposixfd;
#endif

  return nullptr;
}

// Request the host to schedule a call to plugin->on_main_thread(plugin) on the main thread.
// [thread-safe]
void Plugin::clapRequestCallback(const clap_host *host)
{
  auto self = static_cast<Plugin *>(host->host_data);
  self->_parentHost->request_callback();
}

// Request the host to deactivate and then reactivate the plugin.
// The operation may be delayed by the host.
// [thread-safe]
void Plugin::clapRequestRestart(const clap_host *host)
{
  auto self = static_cast<Plugin *>(host->host_data);
  self->_parentHost->restartPlugin();
}

// Request the host to activate and start processing the plugin.
// This is useful if you have external IO and need to wake up the plugin from "sleep".
// [thread-safe]
void Plugin::clapRequestProcess(const clap_host *host)
{
  auto self = static_cast<Plugin *>(host->host_data);
  self->_parentHost->request_process();
}

// Registers a periodic timer.
// The host may adjust the period if it is under a certain threshold.
// 30 Hz should be allowed.
// [main-thread]
bool Plugin::register_timer(uint32_t period_ms, clap_id *timer_id)
{
  return _parentHost->register_timer(period_ms, timer_id);
}
bool Plugin::unregister_timer(clap_id timer_id)
{
  return _parentHost->unregister_timer(timer_id);
}

void StateMemento::setData(const uint8_t *data, size_t size)
{
  _mem.clear();
  if (size > 0) _mem.insert(_mem.end(), &data[0], &data[size]);
  _readoffset = 0;
}

int64_t CLAP_ABI StateMemento::_read(const struct clap_istream *stream, void *buffer, uint64_t size)
{
  StateMemento *self = static_cast<StateMemento *>(stream->ctx);
  auto realsize = size;
  uint64_t endpos = self->_readoffset + realsize;
  if (endpos >= self->_mem.size())
  {
    realsize = self->_mem.size() - self->_readoffset;
  }
  if (realsize > 0)
  {
    memcpy(buffer, &self->_mem[self->_readoffset], realsize);
    self->_readoffset += realsize;
  }
  return realsize;
}

int64_t CLAP_ABI StateMemento::_write(const struct clap_ostream *stream, const void *buffer,
                                      uint64_t size)
{
  StateMemento *self = static_cast<StateMemento *>(stream->ctx);
  auto *ptr = static_cast<const uint8_t *>(buffer);
  self->_mem.insert(self->_mem.end(), &ptr[0], &ptr[size]);
  return size;
}

#if LIN
bool Plugin::register_fd(int fd, clap_posix_fd_flags_t flags)
{
  return _parentHost->register_fd(fd, flags);
}
bool Plugin::modify_fd(int fd, clap_posix_fd_flags_t flags)
{
  return _parentHost->modify_fd(fd, flags);
}
bool Plugin::unregister_fd(int fd)
{
  return _parentHost->unregister_fd(fd);
}
#endif
}  // namespace Clap
