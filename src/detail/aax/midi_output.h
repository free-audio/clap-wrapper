#pragma once

/*
    CLAP as AAX - MIDI output

    Copyright (c) 2024-2026 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.

    Translates the events a plugin pushes into packets for the local MIDI output node, which takes
    MIDI 1.0 only. There is one node, so the events of all note ports go to it.

    Every call but reserve() is made under ClapAsAAX::_processOrFlushLock. Nothing allocates after
    reserve(), except for the first SysEx7 message longer than kReservedSysEx7.
*/

#include "AAX.h"
#include "AAX_IMIDINode.h"

#include <clap/clap.h>

#include "../shared/midi_translation.h"
#include "../shared/multi_event.h"
#include "../shared/output_notes.h"

class AAXMidiOutput
{
 public:
  // Before the first render, and only for a plugin that has a MIDI output: others need no memory.
  void reserve()
  {
    _notes.reserve();
    _pending.reserve();
    _sysEx7.reserve(kReservedSysEx7);
  }

  // The node is only valid until endRender(). Null when the host has none for this render.
  void beginRender(AAX_IMIDINode *node, uint32_t frames);
  void endRender()
  {
    _node = nullptr;
    _rendering = false;
  }

  // Translates a note or MIDI event, or keeps it for the next render if none is running. False only
  // if it was lost for lack of room; what has no MIDI 1.0 equivalent is accepted and dropped.
  bool send(const clap_event_header_t &event);

  // The plugin has dropped its notes (stop, restart, reset): the next render ends them, and what
  // still waits for a render is discarded.
  void endAllNotes()
  {
    _notes.endAllLater();
    _pending.clear();
    _sysEx7.reset();
  }

 private:
  using clap_multi_event_t = ClapWrapper::detail::shared::clap_multi_event_t;
  using SoundingNote = ClapWrapper::detail::shared::SoundingNote;

  bool translate(const clap_multi_event_t &event);
  bool noteOn(const clap_event_note_t &note);
  bool noteOff(const clap_event_note_t &note);
  bool postNoteOff(uint32_t time, int16_t channel, int16_t key, double velocity);
  bool noteExpression(const clap_event_note_expression_t &expression);
  // one MIDI 1.0 message but SysEx, of whatever size its status says
  bool message(uint32_t time, uint16_t port, uint8_t status, uint8_t data1, uint8_t data2);
  bool midi2(const clap_event_midi2_t &event);
  void sysEx(uint32_t time, const uint8_t *data, size_t size);

  bool post(uint32_t time, const uint8_t *data, uint32_t size);
  bool postMessage(uint32_t time, uint8_t status, uint8_t data1, uint8_t data2);

  static constexpr size_t kReservedSysEx7 = 8192;  // for each of the 16 UMP groups
  static constexpr size_t kMaxSysEx7 = 65536;

  AAX_IMIDINode *_node = nullptr;
  bool _rendering = false;
  uint32_t _lastFrame = 0;
  ClapWrapper::detail::shared::SoundingNotes _notes;
  ClapWrapper::detail::shared::PendingOutputEvents _pending;
  ClapWrapper::detail::shared::SysEx7GroupReassembler _sysEx7{0, kMaxSysEx7};
};
