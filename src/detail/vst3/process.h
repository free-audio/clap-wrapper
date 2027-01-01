#pragma once

/*
    VST3 process adapter

    Copyright (c) 2022 Timo Kaluza (defiantnerd)
    
    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.
    
    
    The process adapter is responible to translate events, timing information 

*/

#include <clap/clap.h>

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wextra"
#endif

#include <pluginterfaces/vst/ivstevents.h>
#include <pluginterfaces/vst/ivstaudioprocessor.h>
#include <public.sdk/source/vst/vstparameters.h>
#include <public.sdk/source/vst/vstbus.h>

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#include <array>
#include <atomic>
#include <vector>
#include <memory>

#include "../clap/automation.h"
#include "../shared/midi_translation.h"

namespace Clap
{
class ProcessAdapter
{
 public:
  typedef union clap_multi_event
  {
    clap_event_header_t header;
    clap_event_note_t note;
    clap_event_midi_t midi;
    clap_event_midi_sysex_t sysex;
    clap_event_param_value_t param;
    clap_event_note_expression_t noteexpression;
  } clap_multi_event_t;

#if 0
		// the bitly helpers. These names conflict with macOS params.h but are
      // unused, so for now comment out
		static void setbit(uint64_t& val, int bit, bool value)
		{
			if (value) val |= ((uint64_t)1 << bit); else val &= ~((uint64_t)1 << bit);
		}
		static void setbits(uint64_t& val, int pos, int nbits, bool value)
		{
			uint64_t mask = (((uint64_t)1 << nbits) - 1);
			val &= ~(mask << pos);
			if (value) val |= mask << pos;
		}
#endif
  void setupProcessing(const clap_plugin_t *plugin, const clap_plugin_params_t *ext_params,
                       Steinberg::Vst::BusList &audioinputs, Steinberg::Vst::BusList &audiooutputs,
                       uint32_t numSamples, size_t numEventInputs, size_t numEventOutputs,
                       Steinberg::Vst::ParameterContainer &params,
                       Steinberg::Vst::IComponentHandler *componenthandler, IAutomation *automation,
                       std::vector<clap_id> &gesturedParameters, bool enablePolyPressure,
                       bool supportsTuningNoteExpression, uint32_t inputDialects,
                       uint32_t preferredInputDialect);
  void process(Steinberg::Vst::ProcessData &data);
  void flush();
  // Forget all notes, in and out, when the next block starts. Any thread.
  void requestNoteReset()
  {
    _noteResetRequested = true;
  }
  void processOutputParams(Steinberg::Vst::ProcessData &data);
  void activateAudioBus(Steinberg::Vst::BusDirection dir, Steinberg::int32 index,
                        Steinberg::TBool state);

  // C callbacks
  static uint32_t input_events_size(const struct clap_input_events *list);
  static const clap_event_header_t *input_events_get(const struct clap_input_events *list,
                                                     uint32_t index);

  static bool output_events_try_push(const struct clap_output_events *list,
                                     const clap_event_header_t *event);

 private:
  void sortEventIndices();
  void processInputEvents(Steinberg::Vst::IEventList *eventlist);

  // the position of a host event, limited to the current block
  uint32_t inputTime(Steinberg::int32 sampleOffset) const;
  void pushInputEvent(const clap_multi_event_t &event);
  void pushInputMidi(uint32_t time, uint32_t flags, uint8_t status, uint8_t data1, uint8_t data2);

  bool enqueueOutputEvent(const clap_event_header_t *event);
  // Hands an event to the host, at the time and with the flags of the CLAP event
  // it was made from. Returns false only if the host's list refused it.
  bool sendToHost(Steinberg::Vst::Event &event, const clap_event_header_t &source);
  bool sendMidiToHost(const uint8_t data[3], const clap_event_header_t &source, int16_t port);
  bool sendNoteOffToHost(const clap_event_note &note);
  void trackOutputNote(int32_t noteId, int16_t port, int16_t channel, int16_t key);
  bool sendPressureToHost(const clap_event_note_expression &expression);

  void addToActiveNotes(const clap_event_note *note);
  void releaseActiveNotes(const clap_event_note *note);
  void removeFromActiveNotes(const clap_event_note *note);

  // the plugin
  const clap_plugin_t *_plugin = nullptr;
  const clap_plugin_params_t *_ext_params = nullptr;

  Steinberg::Vst::ParameterContainer *parameters = nullptr;
  Steinberg::Vst::IComponentHandler *_componentHandler = nullptr;
  IAutomation *_automation = nullptr;
  Steinberg::Vst::BusList *_audioinputs = nullptr;
  Steinberg::Vst::BusList *_audiooutputs = nullptr;

  // for automation gestures
  std::vector<clap_id> *_gesturedParameters = nullptr;

  // for INoteExpression
  struct ActiveNote
  {
    bool used = false;
    bool released = false;  // got its note off, so the slot may be reused if there is no other
    int32_t note_id;        // -1 if unspecified, otherwise >=0
    int16_t port_index;
    int16_t channel;     // 0..15
    int16_t key;         // 0..127
    uint64_t order = 0;  // counts up with each note on

    // CLAP's rule: -1 in the event matches everything
    bool matches(int32_t id, int16_t port, int16_t ch, int16_t k) const
    {
      return used && (id == -1 || id == note_id) && (port == -1 || port == port_index) &&
             (ch == -1 || ch == channel) && (k == -1 || k == key);
    }
  };
  // the latest note with this id, or nullptr
  const ActiveNote *findActiveNote(int32_t noteId) const;

  std::vector<ActiveNote> _activeNotes;
  uint64_t _activeNoteOrder = 0;

  // Notes the plugin has sent to the host and not yet ended. VST3 has neither
  // wildcards nor a choke, so those have to become one note off per note.
  std::vector<ActiveNote> _outputNotes;

  std::atomic<bool> _noteResetRequested{false};

  std::unique_ptr<clap_audio_buffer_t[]> _input_ports;
  std::unique_ptr<clap_audio_buffer_t[]> _output_ports;
  clap_event_transport_t _transport = {};
  clap_input_events_t _in_events = {};
  clap_output_events_t _out_events = {};

  std::unique_ptr<float[]> _silent_input;
  std::unique_ptr<float[]> _silent_output;

  clap_process_t _processData = {-1, 0, &_transport, nullptr, nullptr, 0, 0, &_in_events, &_out_events};

  Steinberg::Vst::ProcessData *_vstdata = nullptr;

  std::vector<clap_multi_event_t> _events;
  std::vector<size_t> _eventindices;

  // Own the output SysEx payloads: the host reads them after process() returns, and
  // VST3 does not say for how long. The pools take turns, so a payload is kept until
  // the second block with SysEx after its own.
  std::array<ClapWrapper::detail::shared::SysExBufferPool, 2> _sysexOutBuffers;
  size_t _sysexOutCurrent = 0;
  bool _sysexOutUsed = false;

  bool _supportsPolyPressure = false;
  bool _supportsTuningNoteExpression = false;
  bool _notesAsMidi = false;  // the note port prefers MIDI, or takes nothing else
};

}  // namespace Clap
