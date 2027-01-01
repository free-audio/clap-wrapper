#pragma once

/*
    What the MIDI outputs of the wrappers have to remember between two renders

    Copyright (c) 2023 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.

    - SoundingNotes: the notes the host has been sent and not seen the end of. MIDI has neither
      wildcards nor a choke, so those have to become one note off per note.
    - PendingOutputEvents: what the plugin pushed while no render was running.

    Nothing in here locks, and nothing allocates after reserve(), which has to come first. An output
    that is never used costs no memory.
*/

#include <clap/clap.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "midi_translation.h"
#include "multi_event.h"

namespace ClapWrapper::detail::shared
{

struct SoundingNote
{
  int32_t id;
  int16_t port;
  int16_t channel;
  int16_t key;
  bool ending;  // to be ended in the next render

  // `Address` is a CLAP note or note expression event, where -1 is a wildcard
  template <class Address>
  bool matches(const Address &a) const
  {
    // a note started without an id is not what an address made of just an id means
    const bool sameId = a.note_id < 0 || a.note_id == id || (id < 0 && a.channel >= 0 && a.key >= 0);
    return sameId && (a.port_index < 0 || a.port_index == port) &&
           (a.channel < 0 || a.channel == channel) && (a.key < 0 || a.key == key);
  }
};

class SoundingNotes
{
 public:
  // Room for every key on every channel; beyond that a note is sent, but nobody ends it for the
  // plugin. Never grows on the render thread.
  static constexpr size_t kMaxNotes = 2048;

  void reserve()
  {
    _notes.reserve(kMaxNotes);
  }

  void add(int16_t port, int16_t channel, int16_t key, int32_t id)
  {
    bool known = false;
    for (auto &n : _notes)
    {
      if (n.port != port || n.channel != channel || n.key != key) continue;
      n.ending = false;  // its note off would end the new note as well
      if (n.id == id) known = true;
    }
    if (!known && _notes.size() < kMaxNotes) _notes.push_back({id, port, channel, key, false});
  }

  // Calls `end` for each note the predicate picks. It returns whether the host took the note off; a
  // note whose end was refused stays, to be ended in the next render. Returns whether any was picked.
  template <class Predicate, class End>
  bool end(Predicate &&predicate, End &&end)
  {
    bool found = false;
    size_t kept = 0;
    for (size_t i = 0; i < _notes.size(); ++i)
    {
      SoundingNote n = _notes[i];
      if (predicate(n))
      {
        found = true;
        if (end(n)) continue;
        n.ending = true;
      }
      _notes[kept++] = n;
    }
    _notes.resize(kept);
    return found;
  }

  void endAllLater()
  {
    for (auto &n : _notes) n.ending = true;
  }
  bool endLater(const clap_event_note_t &pattern)
  {
    bool found = false;
    for (auto &n : _notes)
    {
      if (!n.matches(pattern)) continue;
      n.ending = true;
      found = true;
    }
    return found;
  }

  // Calls `send` with the expression for each channel or key it addresses, wildcards resolved.
  template <class Send>
  void resolve(const clap_event_note_expression_t &expression, Send &&send) const
  {
    if (expression.channel > 15 || expression.key > 127) return;

    // A key of -1 without a note id addresses everything on the channel, which is what the MIDI
    // channel messages are for.
    const bool wholeChannel = expression.key < 0 && expression.note_id < 0;
    if (expression.channel >= 0 && (expression.key >= 0 || wholeChannel))
    {
      send(expression);
      return;
    }

    uint32_t channelsDone = 0;
    for (const auto &n : _notes)
    {
      if (!n.matches(expression)) continue;
      if (wholeChannel && (channelsDone & (1u << n.channel))) continue;
      channelsDone |= 1u << n.channel;
      auto resolved = expression;
      resolved.channel = n.channel;
      if (!wholeChannel) resolved.key = n.key;
      send(resolved);
    }
    if (wholeChannel && channelsDone == 0) send(expression);
  }

 private:
  std::vector<SoundingNote> _notes;
};

// Events pushed during a parameter flush, where no render is running that the host could be sent
// MIDI in.
class PendingOutputEvents
{
 public:
  void reserve()
  {
    _queued.reserve(kMaxQueued + kReservedForNoteOffs);
    _sysEx.reserve(kMaxSysEx);
  }

  bool empty() const
  {
    return _queued.empty();
  }
  void clear()
  {
    _queued.clear();
    _sysEx.clear();
  }

  // `endsSoundingNotes`: a note off for notes the next render ends in any case. Returns false only
  // when the event is lost for lack of room.
  bool add(const clap_multi_event_t &event, bool endsSoundingNotes)
  {
    const bool isSysEx = event.header.type == CLAP_EVENT_MIDI_SYSEX;
    if (isSysEx && (!event.sysex.buffer || event.sysex.size == 0)) return true;  // nothing to send
    const size_t sysexSize = isSysEx ? event.sysex.size : 0;

    const auto now = Clock::now();
    dropOldEvents(now);

    if (_queued.size() >= kMaxQueued || _sysEx.size() + sysexSize > kMaxSysEx)
    {
      // a note that was accepted must not be left without its end
      const auto off = asNoteOff(event.header);
      if (!off || _queued.size() == kMaxQueued + kReservedForNoteOffs || !endsQueuedNote(*off))
        return endsSoundingNotes;
    }

    QueuedEvent queued{};
    std::memcpy(&queued.event, &event, (std::min<size_t>)(event.header.size, sizeof(queued.event)));
    queued.event.header.time = 0;
    queued.sysexOffset = _sysEx.size();
    queued.when = now;
    queued.endsSoundingNotes = endsSoundingNotes;
    if (sysexSize > 0)
    {
      _sysEx.insert(_sysEx.end(), event.sysex.buffer, event.sysex.buffer + sysexSize);
    }
    _queued.push_back(queued);
    return true;
  }

  // In a render, after the notes that were to end have been ended. `send` gets the events.
  // `endNotes` gets the note offs that were for those notes: what is left to end is a note from
  // the queue, and without one a second note off would go out.
  template <class Send, class EndNotes>
  void deliver(Send &&send, EndNotes &&endNotes)
  {
    if (_queued.empty()) return;
    const auto now = Clock::now();
    for (auto &q : _queued)
    {
      if (now - q.when > kMaxAge) continue;
      if (q.event.header.type == CLAP_EVENT_MIDI_SYSEX)
      {
        q.event.sysex.buffer = _sysEx.data() + q.sysexOffset;
      }
      if (q.endsSoundingNotes)
        endNotes(q.event, *asNoteOff(q.event.header));
      else
        send(q.event);
    }
    clear();
  }

 private:
  using Clock = std::chrono::steady_clock;

  // An event pushed during a parameter flush belongs to that moment. It goes out with the next
  // render if there is one soon, and is not played when the host starts again minutes later.
  static constexpr std::chrono::milliseconds kMaxAge{200};
  static constexpr size_t kMaxQueued = 512;
  // on top of it, for the ends of notes that are in the queue themselves
  static constexpr size_t kReservedForNoteOffs = 512;
  static constexpr size_t kMaxSysEx = 65536;

  struct QueuedEvent
  {
    clap_multi_event_t event;
    size_t sysexOffset;
    Clock::time_point when;
    bool endsSoundingNotes;
  };

  bool endsQueuedNote(const clap_event_note_t &off) const
  {
    return std::any_of(
        _queued.begin(), _queued.end(),
        [&](const QueuedEvent &q)
        {
          SoundingNote on{-1, 0, 0, 0, false};
          switch (q.event.header.type)
          {
            case CLAP_EVENT_NOTE_ON:
              on.id = q.event.note.note_id;
              on.port = q.event.note.port_index;
              on.channel = q.event.note.channel;
              on.key = q.event.note.key;
              break;
            case CLAP_EVENT_MIDI:
              if ((q.event.midi.data[0] & 0xF0) != 0x90 || (q.event.midi.data[2] & 0x7F) == 0)
                return false;
              on.port = static_cast<int16_t>(q.event.midi.port_index);
              on.channel = q.event.midi.data[0] & 0x0F;
              on.key = q.event.midi.data[1] & 0x7F;
              break;
            case CLAP_EVENT_MIDI2:
            {
              const uint32_t word = q.event.midi2.data[0];
              const uint32_t type = word >> 28;
              const bool isOn = ((word >> 16) & 0xF0u) == 0x90 &&
                                (type == 0x4 || (type == 0x2 && (word & 0x7Fu) != 0));
              if (!isOn) return false;
              on.port = static_cast<int16_t>(q.event.midi2.port_index);
              on.channel = static_cast<int16_t>((word >> 16) & 0x0Fu);
              on.key = static_cast<int16_t>((word >> 8) & 0x7Fu);
              break;
            }
            default:
              return false;
          }
          return on.matches(off);
        });
  }

  void dropOldEvents(Clock::time_point now)
  {
    const auto fresh = std::find_if(_queued.begin(), _queued.end(),
                                    [&](const auto &q) { return now - q.when <= kMaxAge; });
    if (fresh == _queued.begin()) return;
    const size_t bytes = fresh == _queued.end() ? _sysEx.size() : fresh->sysexOffset;
    _queued.erase(_queued.begin(), fresh);
    _sysEx.erase(_sysEx.begin(), _sysEx.begin() + static_cast<std::ptrdiff_t>(bytes));
    for (auto &q : _queued) q.sysexOffset -= bytes;
  }

  std::vector<QueuedEvent> _queued;
  std::vector<uint8_t> _sysEx;
};

}  // namespace ClapWrapper::detail::shared
