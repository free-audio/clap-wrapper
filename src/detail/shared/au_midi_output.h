#pragma once

/*
    MIDI output of the AUv2 and AUv3 wrappers

    Copyright (c) 2023 Timo Kaluza (defiantnerd)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.

    Translates the MIDI a plugin pushes into what an AU host takes:
    - a MIDIEventList for kAudioUnitProperty_MIDIOutputEventListCallback (AUv2) and
      MIDIOutputEventListBlock (AUv3),
    - a MIDIPacketList for kAudioUnitProperty_MIDIOutputCallback (AUv2),
    - single messages for MIDIOutputEventBlock (AUv3).

    Nothing in here locks. Every call, the setters for the host callbacks included, is made under
    the _processLock of the wrapper, which a render holds for its whole body. So once a setter has
    returned, no render uses the previous callback any more. The exception is an AUv2 host that sets
    one from inside its own callback: the current block goes on with what it started with.
*/

#include <AudioToolbox/AudioToolbox.h>
#include <CoreMIDI/CoreMIDI.h>
#include <clap/clap.h>

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "midi_translation.h"
#include "multi_event.h"
#include "output_notes.h"

// The SDK has MIDI event lists. The conditions are those of the AudioUnit SDK's
// AUSDK_MIDI2_AVAILABLE, which the AUv3 wrapper does without.
#if (defined(__MAC_12_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_12_0) || \
    (defined(__IPHONE_15_0) && __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_15_0)
#define CLAP_WRAPPER_AU_MIDI2 1
#else
#define CLAP_WRAPPER_AU_MIDI2 0
#endif

// The wrappers own the host's blocks; the render must not retain and release them.
#if __has_feature(objc_arc)
#define CLAP_WRAPPER_AU_UNRETAINED __unsafe_unretained
#else
#define CLAP_WRAPPER_AU_UNRETAINED
#endif

namespace ClapWrapper::detail::shared
{

// AUMIDIOutputEventBlock, which only the Objective-C headers declare
typedef OSStatus (^MIDIEventBlock)(AUEventSampleTime eventSampleTime, uint8_t cable, long length,
                                   const uint8_t *midiBytes);

// What the host installed, and the render the lists belong to.
struct MIDIOutputTarget
{
  AUMIDIOutputCallbackStruct packetListCallback{nullptr, nullptr};
  CLAP_WRAPPER_AU_UNRETAINED MIDIEventBlock eventBlock = nullptr;
#if CLAP_WRAPPER_AU_MIDI2
  CLAP_WRAPPER_AU_UNRETAINED AUMIDIEventListBlock eventListBlock = nullptr;
  MIDIProtocolID protocol = kMIDIProtocol_1_0;
#endif
  const AudioTimeStamp *timestamp = nullptr;
  uint32_t frames = 0;
};

// One CLAP output note port. Its index is the output number the host sees.
class MIDIOutput
{
 public:
  // The most CoreMIDI allows for one list. Large enough that a render normally makes one callback
  // per port, and that a bank dump still arrives in one piece.
  static constexpr size_t kListSize = 65536;

  MIDIOutput(uint32_t index, std::string name) : _index(index), _name(std::move(name))
  {
    _notes.reserve();
  }
  MIDIOutput(const MIDIOutput &) = delete;
  MIDIOutput &operator=(const MIDIOutput &) = delete;

  const std::string &name() const
  {
    return _name;
  }

  void beginRender(const MIDIOutputTarget &target);
  void endRender();

  // translates one event of the current render
  void send(const clap_multi_event_t &event);

  // Notes to end at the start of the next render that has somewhere to send them.
  void endAllNotesLater()
  {
    _notes.endAllLater();
  }
  bool endNotesLater(const clap_event_note_t &pattern)
  {
    return _notes.endLater(pattern);
  }
  // Ends the sounding notes the address matches now, if there are any.
  bool endNotes(const clap_event_note_t &pattern, double velocity = 0.0);

 private:
  enum class Format
  {
    none,
    bytes,
    packetList,
    eventList
  };

  bool isMIDI2() const
  {
#if CLAP_WRAPPER_AU_MIDI2
    return _format == Format::eventList && _target->protocol == kMIDIProtocol_2_0;
#else
    return false;
#endif
  }

  void noteOn(const clap_event_note_t &note);
  void noteOff(const clap_event_note_t &note);
  void addExpression(const clap_event_note_expression_t &expression);
  void midi(uint8_t status, uint8_t data1, uint8_t data2);
  void midi2(const uint32_t *words);
  void sysEx(const uint8_t *data, uint32_t size);

  void rememberNote(int16_t channel, int16_t key, int32_t id)
  {
    _notes.add(static_cast<int16_t>(_index), channel, key, id);
  }
  // the plugin has sent the note off itself
  void forgetNote(int16_t channel, int16_t key)
  {
    _notes.end([&](const SoundingNote &n) { return n.channel == channel && n.key == key; },
               [](const SoundingNote &) { return true; });
  }
  void addNoteOff(int16_t channel, int16_t key, double velocity);

  // one complete MIDI 1.0 message in the format of the list
  void addMessage(uint8_t status, uint8_t data1, uint8_t data2);

  // These send a full list and start another one, so they always find room.
  void addBytes(const uint8_t *data, uint32_t size);
  bool tryAddBytes(const uint8_t *data, uint32_t size);
#if CLAP_WRAPPER_AU_MIDI2
  void addWords(const uint32_t *words, uint32_t count);
  bool tryAddWords(const uint32_t *words, uint32_t count);
  void addMIDI2(uint32_t word0, uint32_t word1);
  void addNoteTuning(uint8_t channel, uint8_t key, double semitones);
#endif

  void startList();
  void deliver();

  const uint32_t _index;
  const std::string _name;

  const MIDIOutputTarget *_target = nullptr;
  Format _format = Format::none;
  uint32_t _time = 0;
  uint32_t _numEvents = 0;
  SoundingNotes _notes;

  // Only the list that will be sent is built, so both formats share the memory.
  alignas(8) uint8_t _buffer[kListSize];
  MIDIPacket *_packet = nullptr;
#if CLAP_WRAPPER_AU_MIDI2
  MIDIEventPacket *_eventPacket = nullptr;

  // MIDI 2.0 lists only
  Midi1ToMidi2 _toMIDI2;
  std::bitset<16 * 128> _tunedKeys;
#endif
};

// All output ports, the host's callbacks, and the events that have no render to go with yet.
class MIDIOutputs
{
 public:
  // A port the plugin did not describe (null) is added all the same: the index in a CLAP event
  // counts it.
  void addPort(const clap_note_port_info_t *info);
  bool empty() const
  {
    return _ports.empty();
  }
  // between beginRender() and endRender(): the host's callbacks are in use
  bool isRendering() const
  {
    return _rendering;
  }
  // the names for kAudioUnitProperty_MIDIOutputCallbackInfo; the caller owns the array
  CFArrayRef copyNames() const;

  // False only when there is no room to keep the event. Events the host cannot be sent (an unknown
  // port, no MIDI equivalent) are accepted.
  bool send(const clap_multi_event_t &event);

  void beginRender(const AudioTimeStamp &timestamp, uint32_t frames);
  void endRender();

  // The plugin has dropped its notes (reset, restart, deactivate): the next render ends them, and
  // events still waiting for a render are discarded.
  void endAllNotes();

  // AUv3: the block the caller keeps alive until it is replaced
  void setEventBlock(MIDIEventBlock block)
  {
    _target.eventBlock = block;
  }
  void setPacketListCallback(const AUMIDIOutputCallbackStruct &callback)
  {
    _target.packetListCallback = callback;
  }
#if CLAP_WRAPPER_AU_MIDI2
  // Takes the (copied) block and returns the previous one, which the caller releases.
  [[nodiscard]] AUMIDIEventListBlock exchangeEventListBlock(AUMIDIEventListBlock block)
  {
    _eventListBlockIsOld = false;
    return std::exchange(_target.eventListBlock, block);
  }
  // The block takes precedence over the packet list callback, but one that was installed before the
  // unit was last uninitialized must not hide a packet list callback the host installs now.
  void onUninitialize()
  {
    _eventListBlockIsOld = true;
  }
  [[nodiscard]] AUMIDIEventListBlock takeOldEventListBlock()
  {
    if (!_eventListBlockIsOld) return nullptr;
    return exchangeEventListBlock(nullptr);
  }
  void setProtocol(MIDIProtocolID protocol)
  {
    _target.protocol = protocol;
  }
#endif

 private:
  template <class Function>
  void forEachPort(const clap_multi_event_t &event, Function &&function);
  bool enqueue(const clap_multi_event_t &event);

  std::vector<std::unique_ptr<MIDIOutput>> _ports;
  MIDIOutputTarget _target;   // as the host last set it
  MIDIOutputTarget _current;  // the copy the current block uses
  bool _rendering = false;
#if CLAP_WRAPPER_AU_MIDI2
  bool _eventListBlockIsOld = false;
#endif
  PendingOutputEvents _pending;
};

// ------------------------------------------------------------------ MIDIOutput

inline void MIDIOutput::beginRender(const MIDIOutputTarget &target)
{
  _target = &target;
  _time = 0;
  _format = target.packetListCallback.midiOutputCallback ? Format::packetList
            : target.eventBlock                          ? Format::bytes
                                                         : Format::none;
  // the blocks take the output number as uint8_t
  if (_format == Format::bytes && _index > 0xFF) _format = Format::none;
#if CLAP_WRAPPER_AU_MIDI2
  if (target.eventListBlock && _index <= 0xFF)
  {
    if (__builtin_available(macOS 11.0, iOS 14.0, *)) _format = Format::eventList;
  }
#endif
  startList();

  // Nobody is listening: what the host has been sent so far ends once somebody is.
  if (_format == Format::none)
  {
    endAllNotesLater();
    return;
  }
  _notes.end([](const SoundingNote &n) { return n.ending; },
             [this](const SoundingNote &n)
             {
               addNoteOff(n.channel, n.key, 0.0);
               return true;
             });
}

inline void MIDIOutput::endRender()
{
  deliver();
  _format = Format::none;
  _target = nullptr;
}

inline void MIDIOutput::send(const clap_multi_event_t &event)
{
  if (_format == Format::none) return;

  // Sample offsets within the block, and ascending as the lists demand: the order the plugin
  // pushed the events in is the order they are sent in.
  const uint32_t last = _target->frames > 0 ? _target->frames - 1 : 0;
  _time = std::max(_time, std::min(event.header.time, last));

  switch (event.header.type)
  {
    case CLAP_EVENT_NOTE_ON:
      noteOn(event.note);
      break;
    case CLAP_EVENT_NOTE_OFF:
    case CLAP_EVENT_NOTE_CHOKE:
      noteOff(event.note);
      break;
    case CLAP_EVENT_NOTE_EXPRESSION:
      _notes.resolve(event.noteexpression,
                     [this](const clap_event_note_expression_t &e) { addExpression(e); });
      break;
    case CLAP_EVENT_MIDI:
      midi(event.midi.data[0], event.midi.data[1], event.midi.data[2]);
      break;
    case CLAP_EVENT_MIDI_SYSEX:
      sysEx(event.sysex.buffer, event.sysex.size);
      break;
    case CLAP_EVENT_MIDI2:
      midi2(event.midi2.data);
      break;
    default:
      break;
  }
}

inline void MIDIOutput::noteOn(const clap_event_note_t &note)
{
  // wildcards are not allowed here
  if (note.channel < 0 || note.channel > 15 || note.key < 0 || note.key > 127) return;
  rememberNote(note.channel, note.key, note.note_id);

  const auto channel = static_cast<uint8_t>(note.channel);
  const auto key = static_cast<uint8_t>(note.key);
  // Velocity 0 would be a note off to a MIDI 1.0 receiver.
#if CLAP_WRAPPER_AU_MIDI2
  if (isMIDI2())
  {
    const uint32_t velocity = std::max(1u, unitToInt(note.velocity, 65535));
    addMIDI2(midi2Word0(0x90, channel, key), velocity << 16);
    return;
  }
#endif
  const uint32_t velocity = std::max(1u, unitToInt(note.velocity, 127));
  addMessage(0x90 | channel, key, static_cast<uint8_t>(velocity));
}

// Ends every sounding note the address matches. MIDI has no choke, so that is a note off as well.
inline void MIDIOutput::noteOff(const clap_event_note_t &note)
{
  const bool choke = note.header.type == CLAP_EVENT_NOTE_CHOKE;
  const double velocity = choke ? 0.0 : note.velocity;
  if (endNotes(note, velocity) || choke) return;
  // not one of ours, but it says which key it means
  if (note.channel >= 0 && note.channel <= 15 && note.key >= 0 && note.key <= 127)
  {
    addNoteOff(note.channel, note.key, velocity);
  }
}

inline bool MIDIOutput::endNotes(const clap_event_note_t &pattern, double velocity)
{
  if (_format == Format::none) return false;
  return _notes.end([&](const SoundingNote &n) { return n.matches(pattern); },
                    [&](const SoundingNote &n)
                    {
                      addNoteOff(n.channel, n.key, velocity);
                      return true;
                    });
}

inline void MIDIOutput::addNoteOff(int16_t channel, int16_t key, double velocity)
{
#if CLAP_WRAPPER_AU_MIDI2
  if (isMIDI2())
  {
    addMIDI2(midi2Word0(0x80, static_cast<uint8_t>(channel), static_cast<uint8_t>(key)),
             unitToInt(velocity, 65535) << 16);
    return;
  }
#endif
  addMessage(static_cast<uint8_t>(0x80 | channel), static_cast<uint8_t>(key),
             static_cast<uint8_t>(unitToInt(velocity, 127)));
}

inline void MIDIOutput::addExpression(const clap_event_note_expression_t &expression)
{
#if CLAP_WRAPPER_AU_MIDI2
  if (isMIDI2())
  {
    const auto channel = static_cast<uint8_t>(std::max<int16_t>(expression.channel, 0));
    const auto key = static_cast<uint8_t>(std::max<int16_t>(expression.key, 0));
    switch (expression.expression_id)
    {
      case CLAP_NOTE_EXPRESSION_PRESSURE:
        addMIDI2(midi2Word0(expression.key >= 0 ? 0xA0 : 0xD0, channel, key),
                 unitToInt(expression.value, 0xFFFFFFFFu));
        break;
      case CLAP_NOTE_EXPRESSION_TUNING:
        if (expression.key >= 0)
          addNoteTuning(channel, key, expression.value);
        else  // the same +/-2 semitones as in MIDI 1.0
          addMIDI2(midi2Word0(0xE0, channel, 0), bendToUint32(expression.value, 2.0));
        break;
      default:
        break;
    }
    return;
  }
#endif
  // Pressure maps to poly/channel aftertouch and tuning to pitch bend;
  // expressions MIDI 1.0 cannot represent (volume/pan/vibrato/…) are dropped.
  uint8_t bytes[3];
  if (noteExpressionToMidi1(expression, bytes) > 0)
  {
    addMessage(bytes[0], bytes[1], bytes[2]);
  }
}

inline void MIDIOutput::midi(uint8_t status, uint8_t data1, uint8_t data2)
{
  const int16_t channel = status & 0x0F;
  const int16_t key = data1 & 0x7F;
  const uint8_t command = status & 0xF0;
  if (command == 0x90 && (data2 & 0x7F) != 0)
  {
    rememberNote(channel, key, -1);
  }
  else if (command == 0x80 || command == 0x90)
  {
    forgetNote(channel, key);
  }
  addMessage(status, data1, data2);
}

inline void MIDIOutput::midi2(const uint32_t *words)
{
  const uint32_t type = words[0] >> 28;
  switch (type)
  {
    case 0x1:  // system common and realtime
    case 0x2:  // MIDI 1.0 channel voice
    {
      const auto status = static_cast<uint8_t>(words[0] >> 16);
      if ((type == 0x1) != (status >= 0xF0)) return;
      midi(status, static_cast<uint8_t>(words[0] >> 8), static_cast<uint8_t>(words[0]));
      return;
    }
#if CLAP_WRAPPER_AU_MIDI2
    case 0x3:  // SysEx7, which a packet list could only take reassembled
      if (_format == Format::eventList)
      {
        const uint32_t sysEx7[2] = {words[0] & 0xF0FFFFFFu, words[1]};
        addWords(sysEx7, 2);
      }
      return;
#endif
    case 0x4:  // MIDI 2.0 channel voice
      break;
    default:
      return;
  }

#if CLAP_WRAPPER_AU_MIDI2
  if (isMIDI2())
  {
    const auto command = static_cast<uint8_t>((words[0] >> 16) & 0xF0);
    const int16_t channel = (words[0] >> 16) & 0x0F;
    const int16_t key = (words[0] >> 8) & 0x7F;
    if (command == 0x90) rememberNote(channel, key, -1);
    if (command == 0x80) forgetNote(channel, key);
    // the port says where it goes, so the group is always 0
    addMIDI2(words[0] & 0xF0FFFFFFu, words[1]);
    return;
  }
#endif
  uint8_t bytes[3];
  if (midi2ChannelVoiceToMidi1(words, bytes) > 0)
  {
    midi(bytes[0], bytes[1], bytes[2]);
  }
}

inline void MIDIOutput::sysEx(const uint8_t *data, uint32_t size)
{
  if (!data || size == 0) return;
#if CLAP_WRAPPER_AU_MIDI2
  if (_format == Format::eventList)
  {
    // 6 bytes per 2 words: keep the message in one list if it fits into one. A longer one continues
    // in the next list, which SysEx7 packets allow at any point.
    const size_t needed = offsetof(MIDIEventPacket, words) + (size / 6 + 1) * 2 * sizeof(uint32_t);
    if (_numEvents > 0)
    {
      const auto *end = reinterpret_cast<const uint8_t *>(MIDIEventPacketNext(_eventPacket));
      if (static_cast<size_t>(end - _buffer) + needed > kListSize) deliver();
    }
    packSysEx7(data, size,
               [this](uint32_t w0, uint32_t w1)
               {
                 const uint32_t words[2] = {w0, w1};
                 addWords(words, 2);
               });
    return;
  }
#endif
  if (_format == Format::bytes)
  {
    addBytes(data, size);
    return;
  }
  constexpr uint32_t maxPacket = kListSize - sizeof(UInt32) - offsetof(MIDIPacket, data) - 4;
  if (size <= maxPacket)
  {
    addBytes(data, size);
    return;
  }
  // Longer than any list: portions, each in a list of its own so that nothing else can end up in a
  // packet with one.
  deliver();
  for (uint32_t offset = 0; offset < size; offset += maxPacket)
  {
    addBytes(data + offset, std::min(maxPacket, size - offset));
    deliver();
  }
}

inline void MIDIOutput::addMessage(uint8_t status, uint8_t data1, uint8_t data2)
{
  const uint32_t size = midi1MessageSize(status);
  if (size == 0) return;
  const uint8_t bytes[3] = {status, static_cast<uint8_t>(size > 1 ? data1 & 0x7F : 0),
                            static_cast<uint8_t>(size > 2 ? data2 & 0x7F : 0)};
  if (_format != Format::eventList)
  {
    addBytes(bytes, size);
    return;
  }
#if CLAP_WRAPPER_AU_MIDI2
  if (status < 0xF0 && isMIDI2())
  {
    uint32_t words[2];
    if (_toMIDI2.convert(bytes[0], bytes[1], bytes[2], words)) addMIDI2(words[0], words[1]);
    return;
  }
  uint32_t word = midi1ToUmpWord(bytes[0], bytes[1], bytes[2]);
  if (status >= 0xF0) word = (word & 0x0FFFFFFFu) | (0x1u << 28);  // system messages have their own type
  addWords(&word, 1);
#endif
}

inline void MIDIOutput::addBytes(const uint8_t *data, uint32_t size)
{
  if (_format == Format::bytes)
  {
    // one message per call, of any size
    const auto time = static_cast<AUEventSampleTime>(_target->timestamp->mSampleTime) + _time;
    (void)_target->eventBlock(time, static_cast<uint8_t>(_index), size, data);
    return;
  }
  if (tryAddBytes(data, size)) return;
  deliver();
  tryAddBytes(data, size);
}

inline bool MIDIOutput::tryAddBytes(const uint8_t *data, uint32_t size)
{
  // null when the list is full, which leaves the list as it was
  auto *next = MIDIPacketListAdd(reinterpret_cast<MIDIPacketList *>(_buffer), kListSize, _packet, _time,
                                 size, data);
  if (!next) return false;
  _packet = next;
  ++_numEvents;
  return true;
}

#if CLAP_WRAPPER_AU_MIDI2
inline void MIDIOutput::addWords(const uint32_t *words, uint32_t count)
{
  if (tryAddWords(words, count)) return;
  deliver();
  tryAddWords(words, count);
}

inline bool MIDIOutput::tryAddWords(const uint32_t *words, uint32_t count)
{
  if (__builtin_available(macOS 11.0, iOS 14.0, *))
  {
    auto *next = MIDIEventListAdd(reinterpret_cast<MIDIEventList *>(_buffer), kListSize, _eventPacket,
                                  _time, count, words);
    if (!next) return false;
    _eventPacket = next;
    ++_numEvents;
  }
  return true;
}

inline void MIDIOutput::addMIDI2(uint32_t word0, uint32_t word1)
{
  const auto channel = static_cast<uint8_t>((word0 >> 16) & 0x0F);
  const auto key = static_cast<uint8_t>((word0 >> 8) & 0x7F);
  const size_t tuned = channel * 128u + key;
  if (((word0 >> 16) & 0xF0) == 0x90 && _tunedKeys[tuned])
  {
    // A per-note bend stays with the key, while in CLAP it ends with the note. Detach the old note,
    // which may still be fading, and start the new one untuned.
    _tunedKeys[tuned] = false;
    const uint32_t detachAndReset[2] = {midi2Word0(0xF0, channel, key) | 0x3u, 0};
    addWords(detachAndReset, 2);
    const uint32_t center[2] = {midi2Word0(0x60, channel, key), 0x80000000u};
    addWords(center, 2);
  }
  const uint32_t words[2] = {word0, word1};
  addWords(words, 2);
}

inline void MIDIOutput::addNoteTuning(uint8_t channel, uint8_t key, double semitones)
{
  constexpr uint32_t range = 48;
  const size_t tuned = channel * 128u + key;
  if (!_tunedKeys[tuned])
  {
    // registered controller 0/7, the sensitivity of the per-note bend, so that nobody has to guess
    _tunedKeys[tuned] = true;
    addMIDI2(midi2Word0(0x20, channel, 0) | 7u, range << 25);
  }
  addMIDI2(midi2Word0(0x60, channel, key), bendToUint32(semitones, range));
}
#endif

inline void MIDIOutput::startList()
{
  _numEvents = 0;
  if (_format == Format::packetList)
  {
    _packet = MIDIPacketListInit(reinterpret_cast<MIDIPacketList *>(_buffer));
  }
#if CLAP_WRAPPER_AU_MIDI2
  else if (_format == Format::eventList)
  {
    if (__builtin_available(macOS 11.0, iOS 14.0, *))
    {
      _eventPacket = MIDIEventListInit(reinterpret_cast<MIDIEventList *>(_buffer),
                                       isMIDI2() ? kMIDIProtocol_2_0 : kMIDIProtocol_1_0);
    }
  }
#endif
}

inline void MIDIOutput::deliver()
{
  if (_numEvents == 0) return;

  // The host copies the list before it returns. Its result is not used: a host that reports
  // kAudioUnitErr_MIDIOutputBufferFull does not say how much it took, and sending the list again
  // could play notes twice.
#if CLAP_WRAPPER_AU_MIDI2
  if (_format == Format::eventList)
  {
    (void)_target->eventListBlock(static_cast<AUEventSampleTime>(_target->timestamp->mSampleTime),
                                  static_cast<uint8_t>(_index),
                                  reinterpret_cast<const MIDIEventList *>(_buffer));
  }
  else
#endif
  {
    const auto &callback = _target->packetListCallback;
    (void)callback.midiOutputCallback(callback.userData, _target->timestamp, _index,
                                      reinterpret_cast<const MIDIPacketList *>(_buffer));
  }
  startList();
}

// ----------------------------------------------------------------- MIDIOutputs

inline void MIDIOutputs::addPort(const clap_note_port_info_t *info)
{
  std::string name;
  if (info) name.assign(info->name, strnlen(info->name, sizeof(info->name)));
  _ports.emplace_back(std::make_unique<MIDIOutput>(static_cast<uint32_t>(_ports.size()), name));
  _pending.reserve();
}

inline CFArrayRef MIDIOutputs::copyNames() const
{
  auto *names =
      CFArrayCreateMutable(nullptr, static_cast<CFIndex>(_ports.size()), &kCFTypeArrayCallBacks);
  for (size_t i = 0; i < _ports.size(); ++i)
  {
    const auto &name = _ports[i]->name();
    CFStringRef str = nullptr;
    if (!name.empty()) str = CFStringCreateWithCString(nullptr, name.c_str(), kCFStringEncodingUTF8);
    // no name, or not valid UTF-8; an array takes no null
    if (!str) str = CFStringCreateWithFormat(nullptr, nullptr, CFSTR("MIDI Out %zu"), i + 1);
    CFArrayAppendValue(names, str);
    CFRelease(str);  // the array holds its own reference
  }
  return names;
}

template <class Function>
void MIDIOutputs::forEachPort(const clap_multi_event_t &event, Function &&function)
{
  int32_t port = 0;
  switch (event.header.type)
  {
    case CLAP_EVENT_NOTE_ON:
    case CLAP_EVENT_NOTE_OFF:
    case CLAP_EVENT_NOTE_CHOKE:
      port = event.note.port_index;
      break;
    case CLAP_EVENT_NOTE_EXPRESSION:
      port = event.noteexpression.port_index;
      break;
    case CLAP_EVENT_MIDI:
      port = event.midi.port_index;
      break;
    case CLAP_EVENT_MIDI_SYSEX:
      port = event.sysex.port_index;
      break;
    case CLAP_EVENT_MIDI2:
      port = event.midi2.port_index;
      break;
    default:
      return;
  }
  if (port >= 0)
  {
    if (static_cast<size_t>(port) < _ports.size()) function(*_ports[port]);
  }
  else if (event.header.type != CLAP_EVENT_NOTE_ON)  // a wildcard, which a note on may not have
  {
    for (auto &p : _ports) function(*p);
  }
}

inline bool MIDIOutputs::send(const clap_multi_event_t &event)
{
  if (!_rendering) return enqueue(event);
  forEachPort(event, [&](MIDIOutput &port) { port.send(event); });
  return true;
}

// Pushed during a parameter flush, where no render is running that the host could be sent MIDI in.
// Flushes run on the main thread, see WrapAsAUV2::onIdle().
inline bool MIDIOutputs::enqueue(const clap_multi_event_t &event)
{
  bool anyPort = false;
  forEachPort(event, [&](MIDIOutput &) { anyPort = true; });
  if (!anyPort) return true;

  // The end of a note the host is playing must arrive however late the next render is.
  bool endsNotes = false;
  const auto off = asNoteOff(event.header);
  if (off)
  {
    forEachPort(event, [&](MIDIOutput &port) { endsNotes |= port.endNotesLater(*off); });
  }

  return _pending.add(event, endsNotes);
}

inline void MIDIOutputs::beginRender(const AudioTimeStamp &timestamp, uint32_t frames)
{
  _current = _target;
  _current.timestamp = &timestamp;
  _current.frames = frames;
  _rendering = true;
  for (auto &p : _ports) p->beginRender(_current);

  _pending.deliver([this](const clap_multi_event_t &event) { send(event); },
                   [this](const clap_multi_event_t &event, const clap_event_note_t &off)
                   { forEachPort(event, [&](MIDIOutput &port) { port.endNotes(off); }); });
}

inline void MIDIOutputs::endRender()
{
  for (auto &p : _ports) p->endRender();
  _rendering = false;
  _current = {};
}

inline void MIDIOutputs::endAllNotes()
{
  for (auto &p : _ports) p->endAllNotesLater();
  _pending.clear();
}

}  // namespace ClapWrapper::detail::shared
