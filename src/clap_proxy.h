#pragma once

/*
    CLAP Proxy

    Copyright (c) 2022 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.

    The CLAP Proxy class interfaces the actual CLAP plugin and the serves the IHost interface which
    is implemented by the different wrapper flavors.

*/

#include <clap/clap.h>
#include <vector>
#include <string>
#include <memory>
#include <thread>
#include <atomic>

#if WIN
#include <windows.h>
#endif

#include "detail/clap/fsutil.h"
#include "clapwrapper/standalone_features.h"
#include "clapwrapper/audio_workgroup.h"
#include <clap/ext/draft/gain-adjustment-metering.h>

namespace Clap
{
class Plugin;
class Raise;

// the IHost interface is being implemented by the actual wrapper class
class IHost
{
 public:
  virtual ~IHost() = default;

  virtual void mark_dirty() = 0;
  virtual void restartPlugin() = 0;
  virtual void request_process() = 0;
  virtual void request_callback() = 0;

  virtual void setupWrapperSpecifics(
      const clap_plugin_t *plugin) = 0;  // called when a wrapper could scan for wrapper specific plugins

  virtual void setupAudioBusses(
      const clap_plugin_t *plugin,
      const clap_plugin_audio_ports_t
          *audioports) = 0;  // called from initialize() to allow the setup of audio ports
  virtual void setupMIDIBusses(
      const clap_plugin_t *plugin,
      const clap_plugin_note_ports_t
          *noteports) = 0;  // called from initialize() to allow the setup of MIDI ports
  virtual void setupParameters(const clap_plugin_t *plugin, const clap_plugin_params_t *params) = 0;

  virtual void param_rescan(clap_param_rescan_flags flags) = 0;  // ext_host_params
  virtual void param_clear(clap_id param, clap_param_clear_flags flags) = 0;
  virtual void param_request_flush() = 0;

  virtual void latency_changed() = 0;
  virtual void tail_changed() = 0;

  virtual bool gui_can_resize() = 0;
  virtual bool gui_request_resize(uint32_t width, uint32_t height) = 0;
  virtual bool gui_request_show() = 0;
  virtual bool gui_request_hide() = 0;

  virtual bool register_timer(uint32_t period_ms, clap_id *timer_id) = 0;
  virtual bool unregister_timer(clap_id timer_id) = 0;

  virtual bool track_info_get(clap_track_info_t *info) = 0;
  virtual const char *host_get_name() = 0;

  // one of CLAP_WRAPPER_HOST_FLAVOR_*, reported through CLAP_WRAPPER_HOST_INFORMATION
  virtual const char *wrapper_flavor() const = 0;
  // set before the plugin is created and not changed after; nullptr when unknowable
  virtual const char *underlying_host_name() const = 0;

  // CLAP_WRAPPER_STANDALONE_FEATURES; only the standalone answers
  virtual const clap_wrapper_standalone_features_t *standalone_features()
  {
    return nullptr;
  }

  // CLAP_WRAPPER_HOST_AUDIO_WORKGROUP; offered only by wrappers that learn the
  // workgroup of the thread rendering the plugin (AUv2)
  virtual bool offers_audio_workgroup() const
  {
    return false;
  }
  // [audio-thread]
  virtual void *audio_workgroup()
  {
    return nullptr;
  }

  // clap.preset-load, host side. Defaulted rather than pure: only the formats
  // that can show a preset list (VST3 program lists, AU factory presets) have
  // anything to do here, and making these pure would force every other
  // wrapper to grow two empty overrides.
  //
  // `loaded` is how a plugin tells the host what it now holds - a plugin's own
  // UI can load a preset without the host asking, and the host's list has to
  // follow. Both arrive on the main thread.
  virtual void preset_loaded(uint32_t /*location_kind*/, const char * /*location*/,
                             const char * /*load_key*/)
  {
  }
  virtual void preset_load_error(uint32_t /*location_kind*/, const char * /*location*/,
                                 const char * /*load_key*/, int32_t /*os_error*/, const char * /*msg*/)
  {
  }

  // context menu

  // actually, everything here should be virtual only, but until all wrappers are updated,
  // IHost provides default implementations.

  virtual bool supportsContextMenu() const = 0;
  virtual bool context_menu_populate(const clap_context_menu_target_t *target,
                                     const clap_context_menu_builder_t *builder) = 0;
  virtual bool context_menu_perform(const clap_context_menu_target_t *target, clap_id action_id) = 0;
  virtual bool context_menu_can_popup() = 0;
  virtual bool context_menu_popup(const clap_context_menu_target_t *target, int32_t screen_index,
                                  int32_t x, int32_t y) = 0;

#if LIN
  virtual bool register_fd(int fd, clap_posix_fd_flags_t flags) = 0;
  virtual bool modify_fd(int fd, clap_posix_fd_flags_t flags) = 0;
  virtual bool unregister_fd(int fd) = 0;
#endif
};

struct ClapPluginExtensions;

struct AudioSetup
{
  double sampleRate = 44100.;
  uint32_t minFrames = 0;
  uint32_t maxFrames = 0;
};

struct ClapPluginExtensions
{
  const clap_plugin_state_t *_state = nullptr;
  const clap_plugin_params_t *_params = nullptr;
  const clap_plugin_audio_ports_t *_audioports = nullptr;
  const clap_plugin_audio_ports_activation_t *_audio_ports_activation = nullptr;
  const clap_plugin_configurable_audio_ports_t *_configurable_audio_ports = nullptr;
  const clap_plugin_surround_t *_surround = nullptr;
  const clap_plugin_ambisonic_t *_ambisonic = nullptr;
  const clap_plugin_gui_t *_gui = nullptr;
  const clap_plugin_note_ports_t *_noteports = nullptr;
  const clap_plugin_latency_t *_latency = nullptr;
  const clap_plugin_render_t *_render = nullptr;
  const clap_plugin_tail_t *_tail = nullptr;
  const clap_plugin_timer_support_t *_timer = nullptr;
  const clap_plugin_track_info_t *_trackinfo = nullptr;
  const clap_plugin_context_menu_t *_contextmenu = nullptr;
  const clap_ara_plugin_extension_t *_ara = nullptr;
  const clap_plugin_gain_adjustment_metering_t *_gainreduc = nullptr;
  const clap_plugin_auv2_param_ordering_t *_auv2_param_ordering = nullptr;
  const clap_plugin_preset_load_t *_preset_load = nullptr;
  // an AUv3 host's overview is read from these
  const clap_plugin_remote_controls_t *_remote_controls = nullptr;
  // the plugin side of CLAP_WRAPPER_STANDALONE_FEATURES; only the standalone asks
  const clap_wrapper_plugin_standalone_features_t *_standalone_features = nullptr;
#if LIN
  const clap_plugin_posix_fd_support *_posixfd = nullptr;
#endif
};

class Raise
{
 public:
  Raise(uint32_t &counter) : ctx(counter)
  {
    ++ctx;
  }
  ~Raise()
  {
    ctx--;
  }

 private:
  uint32_t &ctx;
};

/// <summary>
/// Plugin is the `host` for the CLAP plugin instance
/// and the interface for the VST3 plugin wrapper
/// </summary>
class Plugin
{
 public:
  static std::shared_ptr<Plugin> createInstance(const clap_plugin_factory *, const std::string &id,
                                                IHost *host);
  static std::shared_ptr<Plugin> createInstance(const clap_plugin_factory *, size_t idx, IHost *host);
  static std::shared_ptr<Plugin> createInstance(Clap::Library &library, size_t index, IHost *host);

 protected:
  // only the Clap::Library is allowed to create instances
  Plugin(IHost *host);
  const clap_host_t *getClapHostInterface()
  {
    return &_host;
  }
  /// Takes ownership of the instance and reports whether its CLAP initialization succeeded.
  bool connectClap(const clap_plugin_t *clap);

 public:
  Plugin(const Plugin &) = delete;
  Plugin(Plugin &&) = delete;
  Plugin &operator=(const Plugin &) = delete;
  Plugin &operator=(Plugin &&) = delete;
  ~Plugin();

  void schnick();
  bool initialize();
  void terminate();
  void setBusActivation(bool isInput, uint32_t busIndex, bool active);
  void setSampleRate(double sampleRate);
  double getSampleRate() const
  {
    return _audioSetup.sampleRate;
  }
  void setBlockSizes(uint32_t minFrames, uint32_t maxFrames);

  bool load(const clap_istream_t *stream) const;
  bool save(const clap_ostream_t *stream) const;

  // clap.preset-load, plugin side. True when the plugin implements it at all -
  // a wrapper with nothing to load presets *into* should not advertise a
  // preset list to its host.
  bool supportsPresetLoad() const
  {
    return _ext._preset_load != nullptr && _ext._preset_load->from_location != nullptr;
  }
  // [main-thread]. Failure is reported by the plugin through the host side
  // (IHost::preset_load_error) as well as by this return value; the message
  // only ever arrives that way, so a wrapper that wants to show one must
  // override the callback.
  bool loadPresetFromLocation(uint32_t locationKind, const char *location, const char *loadKey) const;
  bool activate() const;
  void deactivate() const;
  bool start_processing();
  void stop_processing();
  void reset();
  // void process(const clap_process_t* data);
  // const clap_plugin_gui_t* getUI() const;

  ClapPluginExtensions _ext;
  const clap_plugin_t *_plugin = nullptr;
  void log(clap_log_severity severity, const char *msg);

  // threadcheck
  bool is_main_thread() const;
  bool is_audio_thread() const;

  // param
  void param_rescan(clap_param_rescan_flags flags);
  void param_clear(clap_id param, clap_param_clear_flags flags);
  void param_request_flush();

  // state
  void mark_dirty();

  // latency
  void latency_changed();

  // tail
  void tail_changed();

  // preset_load, host side: forwarded to the wrapper, which is what knows how
  // to show its host a preset list.
  void preset_loaded(uint32_t locationKind, const char *location, const char *loadKey);
  void preset_load_error(uint32_t locationKind, const char *location, const char *loadKey,
                         int32_t osError, const char *msg);

  // context_menu
  bool context_menu_populate(const clap_context_menu_target_t *target,
                             const clap_context_menu_builder_t *builder);
  bool context_menu_perform(const clap_context_menu_target_t *target, clap_id action_id);
  bool context_menu_can_popup();
  bool context_menu_popup(const clap_context_menu_target_t *target, int32_t screen_index, int32_t x,
                          int32_t y);

  // hostgui
  void resize_hints_changed()
  {
  }
  bool request_resize(uint32_t width, uint32_t height)
  {
    return _parentHost->gui_request_resize(width, height);
  }
  bool request_show()
  {
    return _parentHost->gui_request_show();
  }
  bool request_hide()
  {
    return false;
  }
  void closed(bool was_destroyed)
  {
  }

  bool track_info_get(clap_track_info_t *info)
  {
    return _parentHost->track_info_get(info);
  }

  const char *wrapper_flavor() const
  {
    return _parentHost->wrapper_flavor();
  }
  const char *underlying_host_name() const
  {
    return _parentHost->underlying_host_name();
  }
  const clap_wrapper_standalone_features_t *standalone_features()
  {
    return _parentHost->standalone_features();
  }
  bool offers_audio_workgroup() const
  {
    return _parentHost->offers_audio_workgroup();
  }
  void *audio_workgroup()
  {
    return _parentHost->audio_workgroup();
  }

  // clap_timer support
  bool register_timer(uint32_t period_ms, clap_id *timer_id);
  bool unregister_timer(clap_id timer_id);

#if LIN
  bool register_fd(int fd, clap_posix_fd_flags_t flags);
  bool modify_fd(int fd, clap_posix_fd_flags_t flags);
  bool unregister_fd(int fd);

#endif
  CLAP_NODISCARD Raise AlwaysAudioThread();
  CLAP_NODISCARD Raise AlwaysMainThread();

 private:
  static const void *clapExtension(const clap_host *host, const char *extension);
  static void clapRequestCallback(const clap_host *host);
  static void clapRequestRestart(const clap_host *host);
  static void clapRequestProcess(const clap_host *host);

  //static bool clapIsMainThread(const clap_host* host);
  //static bool clapIsAudioThread(const clap_host* host);

  clap_host_t _host;  // the host_t structure for the proxy
  IHost *_parentHost = nullptr;
  const std::thread::id _main_thread_id = std::this_thread::get_id();

  AudioSetup _audioSetup;
};

class StateMemento
{
 public:
  void clear()
  {
    _mem.clear();
  }
  void rewind()
  {
    _readoffset = 0;
  }
  const uint8_t *data()
  {
    return _mem.data();
  }
  size_t size()
  {
    return _mem.size();
  }
  void setData(const uint8_t *data, size_t size);
  operator const clap_ostream_t *()
  {
    return &_outstream;
  }
  operator const clap_istream_t *()
  {
    return &_instream;
  }

 private:
  uint64_t _readoffset = 0;
  static int64_t CLAP_ABI _read(const struct clap_istream *stream, void *buffer, uint64_t size);
  static int64_t CLAP_ABI _write(const struct clap_ostream *stream, const void *buffer, uint64_t size);
  clap_ostream_t _outstream = {this, _write};
  clap_istream_t _instream = {this, _read};
  std::vector<uint8_t> _mem;
};
}  // namespace Clap
