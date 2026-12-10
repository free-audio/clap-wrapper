#ifndef CLAPWRAPPER_AUDIO_WORKGROUP_H
#define CLAPWRAPPER_AUDIO_WORKGROUP_H

#include "clap/private/macros.h"
#include "clap/host.h"

// CLAP_ABI was introduced in CLAP 1.1.2, for older versions we make it transparent
#ifndef CLAP_ABI
#define CLAP_ABI
#endif

/*
  clap_wrapper_host_audio_workgroup

  a host extension for plugins that run real-time threads of their own beside the host's
  audio thread. on macOS such threads should join the audio workgroup (os_workgroup_t) of
  the thread that renders the plugin, so the system schedules them as part of the same
  audio work ("Adding Parallel Real-Time Threads to Audio Workgroups", Apple).

  the AUv2 wrapper learns that workgroup from the system through
  kAudioUnitProperty_RenderContextObserver and reports it here. other wrappers do not
  offer the extension.

    auto *awg = (const clap_wrapper_host_audio_workgroup_t *)host->get_extension(
        host, CLAP_WRAPPER_HOST_AUDIO_WORKGROUP);
    // in process():
    auto group = awg ? (os_workgroup_t)awg->get_os_workgroup(host) : nullptr;
*/

#ifdef __cplusplus
extern "C"
{
#endif

  static const CLAP_CONSTEXPR char CLAP_WRAPPER_HOST_AUDIO_WORKGROUP[] =
      "clap-wrapper.audio-workgroup/0";

  typedef struct clap_wrapper_host_audio_workgroup
  {
    // the os_workgroup_t, as void *, that the system last reported for the thread rendering
    // this plugin; null until one is reported, or when the thread is in no workgroup.
    // the wrapper keeps every workgroup it reports alive until the plugin is destroyed, so
    // the plugin's threads may join one without retaining it, and must leave it before
    // the plugin is destroyed.
    // [audio-thread]
    void *(CLAP_ABI *get_os_workgroup)(const clap_host_t *host);
  } clap_wrapper_host_audio_workgroup_t;

#ifdef __cplusplus
}
#endif

#endif
