#pragma once

/*
    AUv3 Process Adapter

    Copyright (c) 2024 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.

    The AUv3 process adapter translates between the AUv3 render block model
    (AURenderEvent linked list, AURenderPullInputBlock) and the CLAP process model
    (clap_process_t with event lists and audio buffers).
*/

#include <clap/clap.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"

#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMIDI/CoreMIDI.h>
#include <array>
#include <vector>
#include <map>
#include <unordered_map>
#include <limits>
#include "../clap/automation.h"
#include "../shared/fixedqueue.h"
#include "../shared/au_midi_output.h"
#include "../shared/channel_expressions.h"
#include "../shared/midi_translation.h"
#include "../shared/multi_event.h"

namespace Clap::AUv3
{

using clap_multi_event = ClapWrapper::detail::shared::clap_multi_event;
using clap_multi_event_t = ClapWrapper::detail::shared::clap_multi_event_t;

class ProcessAdapter
{
 public:
  ProcessAdapter() = default;
  ~ProcessAdapter();

  // Set up the processing state for the given bus configuration.
  // Called once when render resources are allocated.
  void setupProcessing(uint32_t numInputBusses, const uint32_t *inputChannelCounts,
                       uint32_t numOutputBusses, const uint32_t *outputChannelCounts,
                       const clap_plugin_t *plugin, const clap_plugin_params_t *ext_params,
                       Clap::IAutomation *automation, uint32_t numMaxSamples,
                       uint32_t preferredMIDIDialect, uint32_t supportedMIDIDialects,
                       ClapWrapper::detail::shared::MIDIOutputs *midiOutputs);

  // Main render call - invoked from the AUv3 internalRenderBlock.
  // Translates AUv3 events, pulls input, calls CLAP process, and writes output.
  AUAudioUnitStatus process(AudioUnitRenderActionFlags *actionFlags, const AudioTimeStamp *timestamp,
                            AVAudioFrameCount frameCount, NSInteger outputBusNumber,
                            AudioBufferList *outputData, const AURenderEvent *realtimeEventListHead,
                            AURenderPullInputBlock __unsafe_unretained pullInputBlock);

  // Provide transport/musical context from the host
  void setTransportStateBlock(AUHostTransportStateBlock __nullable block);
  void setMusicalContextBlock(AUHostMusicalContextBlock __nullable block);

  // Append a parameter event to the current cycle's input events.
  // Render-thread only (mutates the event vectors process() reads).
  void addParameterEvent(clap_id paramId, double value, uint32_t sampleOffset);

  // Queue a host-side parameter change (AUParameter.setValue via
  // implementorValueObserver) for delivery in the next render cycle.
  // flush() is forbidden while the plugin is processing and the event
  // vectors are render-thread-owned, so this lock-free queue is the only
  // legal path while rendering. The fixedqueue is single-producer /
  // single-consumer: callers must serialize (the wrapper uses its
  // parameter-cache mutex); process() is the sole consumer.
  struct QueuedParamChange
  {
    clap_id id;
    double value;
  };
  void queueParameterChange(clap_id paramId, double value);
  // Discards the queued host changes, for a state load while the host renders:
  // the next render would deliver them after the load. Consumes the queue, so
  // the caller holds the wrapper's process lock, as for flush(). Returns how
  // many were dropped.
  uint32_t dropQueuedParameterChanges();

  // Parameter-only round trip for when no render is coming to carry the
  // events: hands the queued host changes to the plugin through
  // clap_plugin_params.flush() and forwards the plugin's parameter output
  // events to the automation sink, exactly as process() would. Legal only
  // when excluded from process() — the caller holds the wrapper's process
  // lock and claims the thread identity CLAP demands for the plugin's
  // current state ([active ? audio-thread : main-thread]).
  void flush();

  // The plugin has dropped its notes: forgets the held ones, the controllers and unfinished SysEx.
  void resetMIDIInput();

  // The host sends controllers once, so their state has to outlive this adapter.
  using ChannelStates = ClapWrapper::detail::shared::ChannelExpressions;
  const ChannelStates &channelStates() const
  {
    return _channels;
  }
  void setChannelStates(const ChannelStates &states)
  {
    _channels = states;
  }

 private:
  static uint32_t input_events_size(const struct clap_input_events *list);
  static const clap_event_header_t *input_events_get(const struct clap_input_events *list,
                                                     uint32_t index);
  static bool output_events_try_push(const struct clap_output_events *list,
                                     const clap_event_header_t *event);

  void sortEventIndices();
  bool enqueueOutputEvent(const clap_event_header_t *event);
  void sendParameterOutput();
  void translateAUv3Events(const AURenderEvent *head, AUEventSampleTime bufferStartTime,
                           AVAudioFrameCount frameCount);

  // Translate one complete MIDI 1.0 message, SysEx excepted, into a CLAP event of the plugin's
  // dialect. Shared by the legacy AURenderEventMIDI path and the MIDI 1.0 messages arriving inside
  // a UMP AURenderEventMIDIEventList.
  void translateMidi1Bytes(uint8_t status, uint8_t data1, uint8_t data2, uint32_t sampleOffset);
  void translateEventList(const MIDIEventList &list, uint32_t sampleOffset, AVAudioFrameCount frameCount)
      API_AVAILABLE(macos(11.0), ios(14.0));
  void addMIDI2Event(const uint32_t *words, uint32_t numWords, uint32_t sampleOffset);
  void addSysExEvent(const uint8_t *data, uint32_t size, uint32_t sampleOffset);
  void addEvent(const clap_multi_event_t &event);

  // Post-sort pass over the notes of the block for the CLAP dialect: gives them their note ids and
  // guards against the AU scheduler reordering same-block NOTE_ON/NOTE_OFF pairs. See process.mm.
  void resolveNotes(AVAudioFrameCount frameCount);

 public:
  // Snapshot of the parameter-id → cookie map, copied at allocate time
  // (setupProcessing lifetime). The render thread only ever reads this
  // private copy, so main-thread cache rebuilds (param_rescan) can never
  // race the render path.
  std::unordered_map<clap_id, void *> _cookieCache;

 private:
  const clap_plugin_t *_plugin = nullptr;
  const clap_plugin_params_t *_ext_params = nullptr;
  Clap::IAutomation *_automation = nullptr;

  uint32_t _numInputs = 0;
  uint32_t _numOutputs = 0;

  clap_audio_buffer_t *_input_ports = nullptr;
  clap_audio_buffer_t *_output_ports = nullptr;
  clap_event_transport_t _transport = {};
  clap_input_events_t _in_events = {};
  clap_output_events_t _out_events = {};

  float *_silent_input = nullptr;
  float *_silent_output = nullptr;

  clap_process_t _processData = {-1, 0, &_transport, nullptr, nullptr, 0, 0, &_in_events, &_out_events};

  std::vector<clap_multi_event_t> _events;
  std::vector<size_t> _eventindices;
  std::vector<size_t> _translatedindices;  // scratch of _channels
  ChannelStates _channels;
  std::vector<clap_multi_event_t> _outevents;

  uint32_t _preferred_midi_dialect = CLAP_NOTE_DIALECT_CLAP;

  static constexpr size_t kEventCapacity = 16384;
  static constexpr size_t kSysExSlotBytes = 8192;
  static constexpr size_t kMaxSysExBytes = 16 * 1024 * 1024;
  // reassembles UMP SysEx7 across multi-packet messages on input
  ClapWrapper::detail::shared::SysEx7GroupReassembler _sysexReassembler{kSysExSlotBytes, kMaxSysExBytes};
  // owns the payloads referenced by CLAP_EVENT_MIDI_SYSEX events assembled from
  // UMP for one process() cycle (clap_event_midi_sysex_t only borrows a pointer);
  // reset at the top of each cycle. Pooled, so steady-state cycles do not
  // allocate on the render thread.
  ClapWrapper::detail::shared::SysExBufferPool _sysexBuffers;
  // owned by the wrapper, as the notes the host has been sent outlive this adapter
  ClapWrapper::detail::shared::MIDIOutputs *_midiOutputs = nullptr;

  // AUv3 MIDI events carry no per-note identifier, so the wrapper synthesizes increasing note ids
  // and pairs them with the matching note off and per-key expressions. Plugins that key voice
  // tracking off note_id (rather than the (channel, key) pair) get a usable identity instead of -1
  // everywhere. A key that was started more than once has no single id: its events then go out
  // with -1, which addresses all of its notes.
  struct HeldKey
  {
    int32_t noteId = -1;
    bool held = false;
  };
  std::array<HeldKey, 16 * 128> _heldKeys;
  HeldKey &heldKey(int16_t channel, int16_t key)
  {
    return _heldKeys[static_cast<size_t>((channel & 0x0F) * 128 + (key & 0x7F))];
  }
  int32_t _nextNoteId = 0;
  int32_t synthesizeNoteId();

  AUHostTransportStateBlock __nullable _transportStateBlock = nil;
  AUHostMusicalContextBlock __nullable _musicalContextBlock = nil;

  // Host parameter changes queued while rendering (see queueParameterChange).
  // The ring never wraps: producers count pending entries and drop the
  // newest change when full (the wrapper's value cache already holds it),
  // because fixedqueue silently discards everything on wrap-around.
  static constexpr uint32_t kHostParamQueueSize = 4096;
  ClapWrapper::detail::shared::fixedqueue<QueuedParamChange, kHostParamQueueSize> _hostParamChanges;
  std::atomic<uint32_t> _hostParamChangesCount{0};

  // Temporary storage for input pulling
  AudioBufferList *_inputBufferList = nullptr;
  uint32_t _inputBufferListChannels = 0;

  // Multi-bus render tracking: AUv3 calls the render block once per output bus,
  // but CLAP processes all buses in a single process() call. We run the CLAP
  // process on the first bus pulled in a render cycle (all pulls of one cycle
  // share the same AudioTimeStamp) and just copy stored output for the others.
  // The key is (mSampleTime, mHostTime) so an engine restart that reuses a
  // sample time (new host time) is still processed. NaN sentinel: the first
  // comparison is always unequal.
  double _lastProcessedSampleTime = std::numeric_limits<double>::quiet_NaN();
  uint64_t _lastProcessedHostTime = 0;
  uint32_t _numMaxSamples = 0;
  std::vector<std::vector<float>> _outputStorage;  // [_outputStorageOffset[bus] + ch][samples]
  std::vector<uint32_t> _outputStorageOffset;      // per-bus start index into _outputStorage
};

}  // namespace Clap::AUv3

#pragma clang diagnostic pop
