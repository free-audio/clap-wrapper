#pragma once

/*
    MIDI channel controllers as CLAP note expressions

    Copyright (c) 2023 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.
*/

#include <clap/clap.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "multi_event.h"

namespace ClapWrapper::detail::shared
{

// Pitch bend and pressure belong to the channel in MIDI, but to the voice as CLAP note
// expressions, and a new voice starts at the default. So they are remembered here and
// given to each new note. Follows the delivered events, not the queued ones.
class ChannelExpressions
{
 public:
  // Translates the events of one block for a plugin that takes the CLAP dialect. `indices` is the
  // order of `events` and is rewritten; `scratch` only needs the same capacity.
  void translate(std::vector<clap_multi_event_t> &events, std::vector<size_t> &indices,
                 std::vector<size_t> &scratch);

  void resetControllers()
  {
    for (auto &channel : _channels) channel.resetControllers();
  }

 private:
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

  void addExpressionInOrder(const clap_event_header_t &at, clap_note_expression expression,
                            int32_t note_id, int16_t port, int16_t channel, int16_t key, double value);

  std::array<ChannelState, 16> _channels;

  // only set during translate()
  std::vector<clap_multi_event_t> *_events = nullptr;
  std::vector<size_t> *_translated = nullptr;
};

inline void ChannelExpressions::addExpressionInOrder(const clap_event_header_t &at,
                                                     clap_note_expression expression, int32_t note_id,
                                                     int16_t port, int16_t channel, int16_t key,
                                                     double value)
{
  // never reallocate here; only a queue that ran full can get this far
  if (_events->size() == _events->capacity()) return;

  clap_multi_event n;
  n.header.size = sizeof(clap_event_note_expression_t);
  n.header.time = at.time;
  n.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
  n.header.type = CLAP_EVENT_NOTE_EXPRESSION;
  n.header.flags = at.flags;
  n.noteexpression.expression_id = expression;
  n.noteexpression.note_id = note_id;
  n.noteexpression.port_index = port;
  n.noteexpression.channel = channel;
  n.noteexpression.key = key;
  n.noteexpression.value = value;
  _translated->emplace_back(_events->size());
  _events->emplace_back(n);
}

// Runs over the sorted events of the block, because the order in which the host queued them
// need not be the order in which they apply. Pitch bend and channel pressure are still raw
// MIDI here and are replaced by their expression; other controllers stay as they are.
inline void ChannelExpressions::translate(std::vector<clap_multi_event_t> &events,
                                          std::vector<size_t> &indices, std::vector<size_t> &scratch)
{
  _events = &events;
  _translated = &scratch;
  scratch.clear();
  for (size_t i = 0; i < indices.size(); ++i)
  {
    const auto index = indices[i];
    scratch.emplace_back(index);

    const auto event = events[index];
    if (event.header.type == CLAP_EVENT_NOTE_ON)
    {
      const auto &note = event.note;
      const auto &state = _channels[note.channel & 0x0F];
      if (const double tuning = state.tuning(); tuning != 0.0)
      {
        // StartNote() queues the fraction of its pitch right behind the note: one value for both
        auto *next = (i + 1 < indices.size()) ? &events[indices[i + 1]] : nullptr;
        if (note.note_id >= 0 && next && next->header.type == CLAP_EVENT_NOTE_EXPRESSION &&
            next->noteexpression.expression_id == CLAP_NOTE_EXPRESSION_TUNING &&
            next->noteexpression.note_id == note.note_id)
          next->noteexpression.value += tuning;
        else
          addExpressionInOrder(event.header, CLAP_NOTE_EXPRESSION_TUNING, note.note_id, note.port_index,
                               note.channel, note.key, tuning);
      }
      if (state.pressure != 0)
      {
        addExpressionInOrder(event.header, CLAP_NOTE_EXPRESSION_PRESSURE, note.note_id, note.port_index,
                             note.channel, note.key, state.pressure / 127.0);
      }
      continue;
    }
    if (event.header.type != CLAP_EVENT_MIDI) continue;

    const auto port = static_cast<int16_t>(event.midi.port_index);
    const int16_t channel = event.midi.data[0] & 0x0F;
    const uint8_t data1 = event.midi.data[1] & 0x7F;
    const uint8_t data2 = event.midi.data[2] & 0x7F;
    auto &state = _channels[channel];
    const auto replaceByExpression = [&](clap_note_expression expression, double value)
    {
      auto &n = events[index];
      n.header.type = CLAP_EVENT_NOTE_EXPRESSION;
      n.header.size = sizeof(clap_event_note_expression_t);
      n.noteexpression.expression_id = expression;
      n.noteexpression.note_id = -1;
      n.noteexpression.port_index = port;
      n.noteexpression.channel = channel;
      n.noteexpression.key = -1;  // channel-wide (wildcard key)
      n.noteexpression.value = value;
    };

    switch (event.midi.data[0] & 0xF0)
    {
      case 0xD0:
        state.pressure = data1;
        replaceByExpression(CLAP_NOTE_EXPRESSION_PRESSURE, data1 / 127.0);  // range 0..1
        break;
      case 0xE0:
        state.bend = static_cast<uint16_t>((data2 << 7) | data1);
        replaceByExpression(CLAP_NOTE_EXPRESSION_TUNING, state.tuning());  // semitones
        break;
      case 0xB0:
        switch (data1)
        {
          case 101:
            state.rpnMSB = data2;
            break;
          case 100:
            state.rpnLSB = data2;
            break;
          case 99:  // an NRPN is selected instead
          case 98:
            state.rpnMSB = state.rpnLSB = 127;
            break;
          case 6:
            if (state.rpnMSB != 0) break;
            if (state.rpnLSB == 0)
            {
              state.bendRange = data2;
            }
            else if (state.rpnLSB == 6 && (channel == 0 || channel == 15))
            {
              // MPE configuration: the zone's member channels start at +/- 48 semitones, and
              // those that are no longer in it go back to the default
              const int step = (channel == 0) ? 1 : -1;
              const int members = std::min<int>(data2, 15);
              const int changed = std::max<int>(members, state.zoneMembers);
              state.bendRange = 2.0;
              for (int m = 1; m <= changed; ++m)
                _channels[channel + m * step].bendRange = (m <= members) ? 48.0 : 2.0;
              state.zoneMembers = static_cast<uint8_t>(members);
              if (members > 0)
              {
                // the other zone keeps what this one and the two manager channels leave
                auto &other = _channels[15 - channel].zoneMembers;
                other = static_cast<uint8_t>(std::min<int>(other, std::max(0, 14 - members)));
              }
            }
            break;
          case 38:  // cents
            if (state.rpnMSB == 0 && state.rpnLSB == 0)
              state.bendRange = std::floor(state.bendRange) + data2 / 100.0;
            break;
          case 121:
            // The plugin gets the controller too, but need not know that it concerns the
            // expressions it was sent instead of pitch bend and pressure.
            if (state.tuning() != 0.0)
              addExpressionInOrder(event.header, CLAP_NOTE_EXPRESSION_TUNING, -1, port, channel, -1,
                                   0.0);
            if (state.pressure != 0)
              addExpressionInOrder(event.header, CLAP_NOTE_EXPRESSION_PRESSURE, -1, port, channel, -1,
                                   0.0);
            state.resetControllers();
            break;
          default:
            break;
        }
        break;
      default:
        break;
    }
  }
  indices.swap(scratch);
  _events = nullptr;
  _translated = nullptr;
}

}  // namespace ClapWrapper::detail::shared
