#pragma once

/*
    AUv2 process Adapter
 
    Copyright (c) 2023 Timo Kaluza (defiantnerd)
 
    This file i spart of the clap-wrappers project which is released under MIT License
 
 See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.
 
 
 The process adapter is responsible to translate events, timing information
 
 */

#include <clap/clap.h>

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wextra"
#endif

#include <AudioUnitSDK/AUBase.h>

// TODO: check if additional AU headers are needed
#include <AudioToolbox/AudioToolbox.h>
#include <AudioUnit/AudioUnitParameters.h>
#include <AudioToolbox/AudioUnitUtilities.h>
#include <AudioUnit/AUComponent.h>
#include "../clap/automation.h"
#include "../shared/midi_translation.h"
#include "parameter.h"
#include <array>
#include <atomic>
#include <bitset>
#include <map>
#include <vector>

namespace Clap::AUv2
{
// Limit for a SysEx message that comes in packets, which is also what current macOS makes of
// MusicDeviceSysEx, and for all messages that wait for the same block.
static constexpr size_t kMaxSysExBytes = 16 * 1024 * 1024;

using ParameterTree = std::map<uint32_t, std::unique_ptr<Clap::AUv2::Parameter>>;

struct ProcessData
{
  AudioUnitRenderActionFlags &flags;
  const AudioTimeStamp &timestamp;
  uint32_t numSamples = 0;
  void *audioUnit = nullptr;

  // -------------
  bool _AUtransportValid;  // true if:
  // information from the AU Host
  Float64 _cycleStart;
  Float64 _cycleEnd;
  Float64 _currentSongPosInSeconds;  // outCurrentSampleInTimeLine

  Boolean _isPlaying;
  Boolean _transportChanged;
  Boolean _isLooping;
  Boolean _isRecording;

  // --------------
  bool _AUbeatAndTempoValid;  // true if:
  // information from the AU host
  Float64 _beat;
  Float64 _tempo;

  // --------------
  bool _AUmusicalTimeValid;  // true if:
  // information from the AU host
  UInt32 _offsetToNextBeat;
  Float32 _musicalNumerator;
  UInt32 _musicalDenominator;
  Float64 _currentDownBeat;
};

typedef union clap_multi_event
{
  clap_event_header_t header;
  clap_event_note_t note;
  clap_event_midi_t midi;
  clap_event_midi_sysex_t sysex;
  clap_event_midi2_t midi2;
  clap_event_param_value_t param;
  clap_event_note_expression_t noteexpression;
} clap_multi_event_t;

class IMIDIOutputs
{
 public:
  virtual ~IMIDIOutputs() {};
  // false if the event was lost for lack of room
  virtual bool send(const clap_multi_event_t &event) = 0;
};

class ProcessAdapter
{
 public:
  // Pitch bend and pressure belong to the channel in MIDI, but to the voice as CLAP note
  // expressions, and a new voice starts at the default. So they are remembered here and
  // given to each new note. Follows the delivered events, not the queued ones.
  struct ChannelState
  {
    uint16_t bend = 8192;
    uint8_t pressure = 0;
    uint8_t rpnMSB = 127, rpnLSB = 127;  // 127/127: none selected
    double bendRange = 2.0;              // semitones, RPN 0
    uint8_t zoneMembers = 0;             // manager channels (0 and 15): size of their MPE zone

    // what "reset all controllers" resets, which is not the bend range (MIDI RP-015)
    void resetControllers()
    {
      bend = 8192;
      pressure = 0;
      rpnMSB = rpnLSB = 127;
    }
    double tuning() const
    {
      return (bend - 8192) / 8192.0 * bendRange;
    }
  };
  using ChannelStates = std::array<ChannelState, 16>;
  // The host sends these once, so they have to outlive this adapter: see WrapAsAUV2::_channelStates.
  const ChannelStates &channelStates() const
  {
    return _channels;
  }
  void setChannelStates(const ChannelStates &states)
  {
    _channels = states;
  }

  void setupProcessing(ausdk::AUScope &audioInputs, ausdk::AUScope &audioOutputs,
                       const clap_plugin_t *plugin, const clap_plugin_params_t *ext_params,
                       Clap::IAutomation *automationInterface, ParameterTree *parameters,
                       IMIDIOutputs *midiouts, uint32_t numMaxSamples, uint32_t preferredMIDIDialect,
                       uint32_t supportedMIDIDialects, uint32_t clapAudioInputs,
                       uint32_t clapAudioOutputs);

  void process(ProcessData &data);  // AU Data
  void flush();

  /// Drops queued notes and SysEx while retaining parameter changes and gesture boundaries.
  void reset();

  // Between these two the thread that holds the process lock runs plugin and host code, and
  // either may call straight back in with more events. The plugin is reading the queue then,
  // so they are kept aside and join the queue for the next block. See WrapAsAUV2::DeliveryScope.
  void beginDelivery();
  void endDelivery();

  // The block the queued events were meant for was never rendered: brings them into the order
  // that block would have had and moves them to offset 0, ahead of the next block's own events.
  void settlePendingEvents();

  // the dialect MIDI input is translated to
  uint32_t inputDialect() const
  {
    return _preferred_midi_dialect;
  }

  // kMusicDeviceProperty_DualSchedulingMode as the host last set it. Main thread
  // writes, the event entry points read it on the host's MIDI/render thread.
  void setDualSchedulingMode(bool enabled)
  {
    _dualSchedulingMode.store(enabled, std::memory_order_relaxed);
  }

  // interface for AUv2 wrapper:
  // offsetHasSchedulingBit: inOffsetSampleFrame comes from an entry point whose
  // offset carries the dual-scheduling IsScheduled bit (MusicDeviceMIDIEvent).
  // False for MIDIEventList, where the bit has no defined meaning.
  void addMIDIEvent(UInt32 inStatus, UInt32 inData1, UInt32 inData2, UInt32 inOffsetSampleFrame,
                    bool offsetHasSchedulingBit);
  // a single MIDI 2.0 Universal MIDI Packet message (1..4 words) forwarded raw.
  // Only reached from MIDIEventList, so its offset never carries the IsScheduled bit.
  void addMIDI2Event(const uint32_t *words, uint32_t nWords, UInt32 inOffsetSampleFrame);
  // Reached from MIDIEventList and MusicDeviceSysEx, neither of which carries
  // the IsScheduled bit.
  void addSysExEvent(const uint8_t *data, uint32_t length, UInt32 inOffsetSampleFrame);
  // MusicDevice extended-note API. note_id doubles as the AU NoteInstanceID and
  // embeds the MIDI key in its low 7 bits; pitch may be fractional.
  void startNote(int32_t note_id, int16_t channel, float pitch, float velocity,
                 UInt32 inOffsetSampleFrame);
  void stopNote(int32_t note_id, int16_t channel, UInt32 inOffsetSampleFrame);
  void addParameterEvent(const clap_param_info_t &info, double value, uint32_t inOffsetSampleFrame);
  // Hands the parameter events still queued here to another adapter, so they
  // survive this one being destroyed. Returns how many moved. See
  // WrapAsAUV2::deactivateCLAP().
  size_t transferPendingParametersTo(ProcessAdapter &other);
  // The same for everything that is queued: for a restart of the plugin underneath a running AU.
  size_t transferPendingEventsTo(ProcessAdapter &other);
  // Discards the queued parameter events and keeps everything else. Returns how
  // many were dropped. See WrapAsAUV2::prepareParameterEventsForLoad().
  size_t dropPendingParameters();
  // void startNote()
  ~ProcessAdapter();

 private:
  // necessary C callbacks:
  static uint32_t input_events_size(const struct clap_input_events *list);
  static const clap_event_header_t *input_events_get(const struct clap_input_events *list,
                                                     uint32_t index);

  static bool output_events_try_push(const struct clap_output_events *list,
                                     const clap_event_header_t *event);

  void sortEventIndices();

  // CLAP_EVENT_IS_LIVE for an offset that carries the IsScheduled bit
  bool isLive(UInt32 inOffsetSampleFrame) const;

  bool enqueueOutputEvent(const clap_event_header_t *event);

  void processOutputEvents();

  // MIDI events waiting for a block. Beyond this the host is sending without rendering.
  static constexpr size_t kMaxQueuedMIDI = 8192;
  // Room for what a full queue still takes (one release per key and pedal, at most 16 x 137)
  // and for parameter events, without reallocating.
  static constexpr size_t kQueueCapacity = kMaxQueuedMIDI + 4096;

  struct QueueLimit
  {
    size_t numMIDI = 0;
    bool full = false;
    std::bitset<16 * 256> released;  // see releaseSlot(); only used while full
  };

  void enqueue(clap_multi_event_t event);
  static bool admit(std::vector<clap_multi_event_t> &events, QueueLimit &limit,
                    clap_multi_event_t &event);
  static int releaseSlot(const clap_multi_event_t &event);

  // for the CLAP dialect: turns the channel controllers of this block into note expressions
  void translateControllers();
  void addExpressionInOrder(const clap_event_header_t &at, clap_note_expression expression,
                            int32_t note_id, int16_t channel, int16_t key, double value);

  // the plugin
  const clap_plugin_t *_plugin = nullptr;
  const clap_plugin_params_t *_ext_params = nullptr;

  // for automation gestures
  std::vector<clap_id> _gesturedParameters;

  ChannelStates _channels;

  // number of AU-scope audio elements (may exceed the CLAP port counts when we
  // present a placeholder silent bus for a note-only plugin)
  uint32_t _numInputs = 0;
  uint32_t _numOutputs = 0;
  // the plugin's actually-declared CLAP audio port counts (what we hand the plugin)
  uint32_t _clapNumInputs = 0;
  uint32_t _clapNumOutputs = 0;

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
  std::vector<size_t> _translatedindices;  // scratch of translateControllers()
  QueueLimit _limit;

  // see beginDelivery(); only touched under the process lock, like the queue itself
  bool _delivering = false;
  std::vector<clap_multi_event_t> _deferredEvents;
  QueueLimit _deferredLimit;
  size_t _sysexInDelivery = 0;

  // at least this much is reserved for each SysEx message
  static constexpr size_t kSysExSlotBytes = 8192;
  // owns the payloads referenced by CLAP_EVENT_MIDI_SYSEX events for the
  // duration of one process() cycle (clap_event_midi_sysex_t only borrows a
  // pointer). Reset together with _events at the end of each cycle; buffers
  // are pooled so steady-state cycles do not allocate on the audio thread.
  ClapWrapper::detail::shared::SysExBufferPool _sysexBuffers;

  std::vector<clap_multi_event_t> _outevents;

  // the effective note dialect fed to the plugin on the MIDI input path
  // (the plugin's preferred_dialect, validated against its supported_dialects)
  uint32_t _preferred_midi_dialect = CLAP_NOTE_DIALECT_CLAP;
  // the full set of dialects the plugin's input note port advertises
  uint32_t _supported_midi_dialects = CLAP_NOTE_DIALECT_CLAP;

  Clap::IAutomation *_automation = nullptr;
  ParameterTree *_parameters = nullptr;

  IMIDIOutputs *_midiouts = nullptr;

  // see setDualSchedulingMode()
  std::atomic<bool> _dualSchedulingMode{false};

  // AU Process Data?
  ausdk::AUScope *_audioInputScope = nullptr;
  ausdk::AUScope *_audioOutputScope = nullptr;
};
}  // namespace Clap::AUv2
