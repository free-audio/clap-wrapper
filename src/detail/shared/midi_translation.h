#pragma once

/*
    Shared MIDI translation helpers

    Copyright (c) 2024 the clap-wrapper project

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.

    Backend-agnostic, header-only helpers for the format-level parts of MIDI <-> CLAP
    translation that must behave identically across the AUv2 / AUv3 / AAX wrappers:
    note-dialect selection, MIDI 1.0 <-> MIDI 2.0 (Universal MIDI Packet) conversion,
    and UMP SysEx7 packing / reassembly.

    These functions are pure (no wrapper/host state) and deliberately do NOT touch any
    per-backend event container: each wrapper keeps its own event storage, sample-offset
    decoding, note-id policy and host I/O, and only calls into here for the fiddly,
    correctness-critical bit manipulation.
*/

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>
#include <clap/clap.h>

namespace ClapWrapper::detail::shared
{

// Decide which note dialect to feed the plugin on the input path.
// A CLAP plugin's preferred_dialect is guaranteed to be one of its supported
// dialects, but be defensive: if the preferred dialect is somehow not offered
// (or no note-port info was captured), fall back to the first dialect the port
// does support, favouring typed CLAP notes over raw MIDI.
inline uint32_t chooseInputDialect(uint32_t preferred, uint32_t supported)
{
  if (supported == 0) return preferred;  // no note-port info: trust preferred
  if (supported & preferred) return preferred;
  for (uint32_t dialect : {CLAP_NOTE_DIALECT_CLAP, CLAP_NOTE_DIALECT_MIDI, CLAP_NOTE_DIALECT_MIDI_MPE,
                           CLAP_NOTE_DIALECT_MIDI2})
  {
    if (supported & dialect) return dialect;
  }
  return preferred;
}

// Number of 32-bit words in a Universal MIDI Packet message, derived from the
// message type in the high nibble of its first word (MIDI 2.0 UMP spec).
inline uint32_t umpMessageWordCount(uint32_t word0)
{
  switch ((word0 >> 28) & 0xFu)
  {
    case 0x0:  // utility
    case 0x1:  // system real time / common
    case 0x2:  // MIDI 1.0 channel voice
    case 0x6:
    case 0x7:
      return 1;
    case 0x3:  // data / SysEx7 (64-bit)
    case 0x4:  // MIDI 2.0 channel voice
    case 0x8:
    case 0x9:
    case 0xA:
      return 2;
    case 0xB:
    case 0xC:
      return 3;
    case 0x5:  // data (128-bit)
    case 0xD:
    case 0xE:
    case 0xF:
      return 4;
    default:
      return 1;
  }
}

// Wrap a MIDI 1.0 channel-voice message (status incl. channel, data1, data2) into
// a single MT 0x2 UMP word, group 0.
inline uint32_t midi1ToUmpWord(uint8_t status, uint8_t data1, uint8_t data2)
{
  return (0x2u << 28) | (0x0u << 24) | (static_cast<uint32_t>(status) << 16) |
         (static_cast<uint32_t>(data1) << 8) | static_cast<uint32_t>(data2);
}

// Down-convert a single MIDI 2.0 channel-voice UMP message (MT 0x4) to a MIDI 1.0
// 3-byte message. Returns the number of MIDI1 bytes written (0 if not convertible).
// Wide MIDI2 values are reduced by dropping the low bits (16->7, 32->7, 32->14).
inline int midi2ChannelVoiceToMidi1(const uint32_t data[4], uint8_t out[3])
{
  const uint32_t w0 = data[0];
  const uint32_t w1 = data[1];
  if (((w0 >> 28) & 0xFu) != 0x4u) return 0;  // only MIDI 2.0 channel voice

  const uint8_t status = static_cast<uint8_t>((w0 >> 16) & 0xF0u);
  const uint8_t channel = static_cast<uint8_t>((w0 >> 16) & 0x0Fu);
  const uint8_t index = static_cast<uint8_t>((w0 >> 8) & 0x7Fu);  // note / cc index

  switch (status)
  {
    case 0x80:  // note off
    case 0x90:  // note on
    {
      uint8_t vel = static_cast<uint8_t>((w1 >> 16) >> 9);  // 16-bit velocity -> 7-bit
      // MIDI 2.0 note-on keeps velocity semantics; guard against an accidental
      // MIDI1 note-off when a non-zero MIDI2 velocity scales down to 0.
      if (status == 0x90 && vel == 0) vel = 1;
      out[0] = static_cast<uint8_t>(status | channel);
      out[1] = index;
      out[2] = vel;
      return 3;
    }
    case 0xA0:  // poly pressure
    case 0xB0:  // control change
    {
      out[0] = static_cast<uint8_t>(status | channel);
      out[1] = index;
      out[2] = static_cast<uint8_t>(w1 >> 25);  // 32-bit -> 7-bit
      return 3;
    }
    case 0xC0:  // program change
    {
      out[0] = static_cast<uint8_t>(status | channel);
      out[1] = static_cast<uint8_t>((w1 >> 24) & 0x7Fu);
      out[2] = 0;
      return 2;
    }
    case 0xD0:  // channel pressure
    {
      out[0] = static_cast<uint8_t>(status | channel);
      out[1] = static_cast<uint8_t>(w1 >> 25);  // 32-bit -> 7-bit
      out[2] = 0;
      return 2;
    }
    case 0xE0:  // pitch bend
    {
      const uint32_t v14 = w1 >> 18;  // 32-bit -> 14-bit
      out[0] = static_cast<uint8_t>(status | channel);
      out[1] = static_cast<uint8_t>(v14 & 0x7Fu);
      out[2] = static_cast<uint8_t>((v14 >> 7) & 0x7Fu);
      return 3;
    }
    default:
      return 0;
  }
}

// Down-convert a CLAP note-expression event to a single MIDI 1.0 channel-voice
// message: PRESSURE with a key maps to polyphonic key pressure (0xA0), channel-wide
// PRESSURE (key < 0) to channel pressure (0xD0), and TUNING to pitch bend (0xE0,
// the conventional ±2 semitone range). Returns the number of MIDI1 bytes written
// (2 or 3), or 0 for expressions with no MIDI 1.0 equivalent (volume, pan,
// vibrato, brightness, …).
inline int noteExpressionToMidi1(const clap_event_note_expression_t &ne, uint8_t out[3])
{
  const uint8_t channel = static_cast<uint8_t>(ne.channel >= 0 ? ne.channel & 0x0F : 0);
  switch (ne.expression_id)
  {
    case CLAP_NOTE_EXPRESSION_PRESSURE:
    {
      double v = ne.value;
      if (v < 0.0) v = 0.0;
      if (v > 1.0) v = 1.0;
      if (ne.key >= 0)
      {
        out[0] = static_cast<uint8_t>(0xA0u | channel);
        out[1] = static_cast<uint8_t>(ne.key & 0x7F);
        out[2] = static_cast<uint8_t>(v * 127.0);
        return 3;
      }
      out[0] = static_cast<uint8_t>(0xD0u | channel);
      out[1] = static_cast<uint8_t>(v * 127.0);
      out[2] = 0;
      return 2;
    }
    case CLAP_NOTE_EXPRESSION_TUNING:
    {
      double normalized = ne.value / 2.0;
      if (normalized < -1.0) normalized = -1.0;
      if (normalized > 1.0) normalized = 1.0;
      uint32_t bend = static_cast<uint32_t>((normalized + 1.0) * 8192.0);
      if (bend > 16383u) bend = 16383u;
      out[0] = static_cast<uint8_t>(0xE0u | channel);
      out[1] = static_cast<uint8_t>(bend & 0x7Fu);
      out[2] = static_cast<uint8_t>((bend >> 7) & 0x7Fu);
      return 3;
    }
    default:
      return 0;
  }
}

// Length of a complete MIDI 1.0 message with this status byte; 0 for SysEx framing, undefined status
// bytes and data bytes.
inline uint32_t midi1MessageSize(uint8_t status)
{
  switch (status & 0xF0u)
  {
    case 0x80:
    case 0x90:
    case 0xA0:
    case 0xB0:
    case 0xE0:
      return 3;
    case 0xC0:
    case 0xD0:
      return 2;
    case 0xF0:
      break;
    default:
      return 0;
  }
  switch (status)
  {
    case 0xF2:  // song position
      return 3;
    case 0xF1:  // MTC quarter frame
    case 0xF3:  // song select
      return 2;
    case 0xF6:  // tune request
    case 0xF8:  // clock
    case 0xFA:  // start
    case 0xFB:  // continue
    case 0xFC:  // stop
    case 0xFE:  // active sensing
    case 0xFF:  // reset
      return 1;
    default:
      return 0;
  }
}

// 0..1 to 0..max, clamped and rounded; NaN gives 0.
inline uint32_t unitToInt(double value, uint32_t max)
{
  if (!(value > 0.0)) return 0;
  if (value >= 1.0) return max;
  return static_cast<uint32_t>(std::floor(value * max + 0.5));
}

// The notes a typed or raw event ends, as an address to match them with: note off, choke, and the
// MIDI 1.0 and 2.0 note offs. Nothing for any other event.
inline std::optional<clap_event_note_t> asNoteOff(const clap_event_header_t &event)
{
  clap_event_note_t note{};
  note.header = event;
  note.note_id = -1;
  switch (event.type)
  {
    case CLAP_EVENT_NOTE_OFF:
    case CLAP_EVENT_NOTE_CHOKE:
      return reinterpret_cast<const clap_event_note_t &>(event);
    case CLAP_EVENT_MIDI:
    {
      const auto &midi = reinterpret_cast<const clap_event_midi_t &>(event);
      const uint8_t command = midi.data[0] & 0xF0u;
      if (command != 0x80 && !(command == 0x90 && midi.data[2] == 0)) return std::nullopt;
      note.port_index = static_cast<int16_t>(midi.port_index);
      note.channel = midi.data[0] & 0x0F;
      note.key = midi.data[1] & 0x7F;
      return note;
    }
    case CLAP_EVENT_MIDI2:
    {
      const auto &midi2 = reinterpret_cast<const clap_event_midi2_t &>(event);
      const uint32_t word = midi2.data[0];
      const uint32_t type = word >> 28;
      const uint32_t command = (word >> 16) & 0xF0u;
      const bool off =
          (command == 0x80 && (type == 0x2 || type == 0x4)) ||
          (command == 0x90 && type == 0x2 && (word & 0x7Fu) == 0);  // velocity 0 is a note in MIDI 2.0
      if (!off) return std::nullopt;
      note.port_index = static_cast<int16_t>(midi2.port_index);
      note.channel = static_cast<int16_t>((word >> 16) & 0x0Fu);
      note.key = static_cast<int16_t>((word >> 8) & 0x7Fu);
      return note;
    }
    default:
      return std::nullopt;
  }
}

// First word of a MIDI 2.0 channel-voice message (MT 0x4), group 0. `index` is the note or
// controller number.
inline uint32_t midi2Word0(uint8_t status, uint8_t channel, uint8_t index)
{
  return (0x4u << 28) | (static_cast<uint32_t>((status & 0xF0u) | (channel & 0x0Fu)) << 16) |
         (static_cast<uint32_t>(index & 0x7Fu) << 8);
}

// A bend in semitones as the 32-bit value of a MIDI 2.0 (per-note) pitch bend with this range.
inline uint32_t bendToUint32(double semitones, double range)
{
  const double value = 2147483648.0 * (1.0 + semitones / range);  // 0x80000000 is the center
  if (!(value > 0.0)) return 0;
  return value >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<uint32_t>(value);
}

// Widens a MIDI 1.0 value to MIDI 2.0 resolution the way the UMP specification asks for: minimum,
// center and maximum map onto each other, and narrowing it again gives the original value.
inline uint32_t scaleUpMidiValue(uint32_t value, uint32_t srcBits, uint32_t dstBits)
{
  const uint32_t shift = dstBits - srcBits;
  uint32_t result = value << shift;
  if (value <= (1u << (srcBits - 1))) return result;
  // above the center, fill the new bits by repeating all but the top bit of the value
  const uint32_t repeatBits = srcBits - 1;
  uint32_t repeat = value & ((1u << repeatBits) - 1);
  repeat = shift > repeatBits ? repeat << (shift - repeatBits) : repeat >> (repeatBits - shift);
  for (; repeat != 0; repeat >>= repeatBits) result |= repeat;
  return result;
}

// Translates a stream of MIDI 1.0 channel-voice messages to MIDI 2.0 ones (MT 0x4, group 0). MIDI 2.0
// has messages of their own for RPN/NRPN and carries the bank in the program change, so the
// controllers that select those are held back until the message they belong to.
class Midi1ToMidi2
{
 public:
  // Returns false if the message only changed the state held here.
  bool convert(uint8_t status, uint8_t data1, uint8_t data2, uint32_t out[2])
  {
    const uint8_t command = status & 0xF0u;
    const uint8_t channel = status & 0x0Fu;
    out[0] = midi2Word0(command, channel, data1);
    switch (command)
    {
      case 0x90:
        if (data2 == 0)  // a note off in MIDI 1.0, a note in MIDI 2.0
        {
          out[0] = midi2Word0(0x80, channel, data1);
          out[1] = 0;
          return true;
        }
        out[1] = scaleUpMidiValue(data2, 7, 16) << 16;
        return true;
      case 0x80:
        out[1] = scaleUpMidiValue(data2, 7, 16) << 16;
        return true;
      case 0xA0:
        out[1] = scaleUpMidiValue(data2, 7, 32);
        return true;
      case 0xB0:
        return convertController(_channels[channel], channel, data1, data2, out);
      case 0xC0:
      {
        const auto &c = _channels[channel];
        out[0] = midi2Word0(command, channel, 0) | (c.hasBank ? 1u : 0u);
        out[1] = (static_cast<uint32_t>(data1) << 24) |
                 (c.hasBank ? (static_cast<uint32_t>(c.bankMsb) << 8) | c.bankLsb : 0u);
        return true;
      }
      case 0xD0:
        out[0] = midi2Word0(command, channel, 0);
        out[1] = scaleUpMidiValue(data1, 7, 32);
        return true;
      case 0xE0:
        out[0] = midi2Word0(command, channel, 0);
        out[1] = scaleUpMidiValue((static_cast<uint32_t>(data2) << 7) | data1, 14, 32);
        return true;
      default:
        return false;
    }
  }

 private:
  struct Channel
  {
    uint8_t bankMsb = 0, bankLsb = 0;
    uint8_t parameterMsb = 0x7F, parameterLsb = 0x7F;  // 7F/7F: none selected
    uint8_t dataMsb = 0;
    bool hasBank = false;
    bool isNrpn = false;
  };

  static bool convertController(Channel &c, uint8_t channel, uint8_t controller, uint8_t value,
                                uint32_t out[2])
  {
    switch (controller)
    {
      case 0:
        c.bankMsb = value;
        c.bankLsb = 0;
        c.hasBank = true;
        return false;
      case 32:
        c.bankLsb = value;
        c.hasBank = true;
        return false;
      case 98:
      case 99:
      case 100:
      case 101:
      {
        const bool isNrpn = controller < 100;
        if (isNrpn != c.isNrpn) c.parameterMsb = c.parameterLsb = 0x7F;
        c.isNrpn = isNrpn;
        ((controller & 1) ? c.parameterMsb : c.parameterLsb) = value;
        c.dataMsb = 0;
        return false;
      }
      case 6:
      case 38:
      {
        // without a selected parameter it is a controller like any other
        if (c.parameterMsb == 0x7F && c.parameterLsb == 0x7F) break;
        // the coarse value goes out at once, as the fine one may never come
        if (controller == 6) c.dataMsb = value;
        const uint32_t v = (static_cast<uint32_t>(c.dataMsb) << 7) | (controller == 38 ? value : 0u);
        out[0] = midi2Word0(c.isNrpn ? 0x30 : 0x20, channel, c.parameterMsb) | c.parameterLsb;
        out[1] = scaleUpMidiValue(v, 14, 32);
        return true;
      }
      default:
        break;
    }
    out[0] = midi2Word0(0xB0, channel, controller);
    out[1] = scaleUpMidiValue(value, 7, 32);
    return true;
  }

  Channel _channels[16];
};

// Pack a SysEx payload into MT 0x3 UMP SysEx7 packets. The 0xF0/0xF7 framing is
// stripped (UMP SysEx7 carries only the content bytes), up to 6 bytes per 64-bit
// packet, with a status nibble marking complete(0)/start(1)/continue(2)/end(3).
// `emit(word0, word1)` is invoked once per packet.
template <class EmitPacket>
inline void packSysEx7(const uint8_t *data, uint32_t size, EmitPacket &&emit)
{
  if (!data || size == 0) return;

  const uint8_t *p = data;
  uint32_t n = size;
  if (n > 0 && p[0] == 0xF0)
  {
    ++p;
    --n;
  }
  if (n > 0 && p[n - 1] == 0xF7) --n;

  const uint8_t group = 0;
  uint32_t offset = 0;
  do
  {
    const uint32_t remaining = n - offset;
    const uint32_t chunk = (remaining > 6) ? 6 : remaining;
    uint8_t statusNibble;
    if (n <= 6)
      statusNibble = 0x0;  // complete in a single packet
    else if (offset == 0)
      statusNibble = 0x1;  // start
    else if (offset + chunk >= n)
      statusNibble = 0x3;  // end
    else
      statusNibble = 0x2;  // continue

    uint8_t b[6] = {0, 0, 0, 0, 0, 0};
    for (uint32_t k = 0; k < chunk; ++k) b[k] = p[offset + k];

    uint32_t word0 = (0x3u << 28) | (static_cast<uint32_t>(group) << 24) |
                     (static_cast<uint32_t>(statusNibble) << 20) | (chunk << 16) |
                     (static_cast<uint32_t>(b[0]) << 8) | static_cast<uint32_t>(b[1]);
    uint32_t word1 = (static_cast<uint32_t>(b[2]) << 24) | (static_cast<uint32_t>(b[3]) << 16) |
                     (static_cast<uint32_t>(b[4]) << 8) | static_cast<uint32_t>(b[5]);
    emit(word0, word1);

    offset += chunk;
  } while (offset < n);
}

// Reassembles a UMP SysEx7 (MT 0x3) packet stream into a complete SysEx message.
// The status nibble marks complete(0)/start(1)/continue(2)/end(3); on complete or
// end the accumulated content is wrapped in 0xF0/0xF7 framing (matching the CLAP
// SysEx convention the wrappers use) and made available via framedMessage().
class SysEx7Reassembler
{
 public:
  // Feed one SysEx7 packet (two UMP words). Returns true when a full message is
  // ready, at which point framedMessage() holds it.
  bool feed(uint32_t w0, uint32_t w1)
  {
    const uint8_t statusNibble = (w0 >> 20) & 0xFu;
    const uint8_t numBytes = (w0 >> 16) & 0xFu;
    const uint8_t bytes[6] = {
        static_cast<uint8_t>((w0 >> 8) & 0xFFu),  static_cast<uint8_t>(w0 & 0xFFu),
        static_cast<uint8_t>((w1 >> 24) & 0xFFu), static_cast<uint8_t>((w1 >> 16) & 0xFFu),
        static_cast<uint8_t>((w1 >> 8) & 0xFFu),  static_cast<uint8_t>(w1 & 0xFFu)};

    if (statusNibble == 0x0 || statusNibble == 0x1) _content.clear();
    for (uint8_t k = 0; k < numBytes && k < 6; ++k) _content.push_back(bytes[k]);

    if (statusNibble == 0x0 || statusNibble == 0x3)
    {
      _framed.clear();
      _framed.reserve(_content.size() + 2);
      _framed.push_back(0xF0);
      _framed.insert(_framed.end(), _content.begin(), _content.end());
      _framed.push_back(0xF7);
      _content.clear();
      return true;
    }
    return false;
  }

  const std::vector<uint8_t> &framedMessage() const
  {
    return _framed;
  }

  void reset()
  {
    _content.clear();
    _framed.clear();
  }

 private:
  std::vector<uint8_t> _content;
  std::vector<uint8_t> _framed;
};

// Reassembles SysEx7 packets of all 16 UMP groups, each on its own: a host may interleave
// them. Stricter than SysEx7Reassembler: a continue or end without a start is discarded,
// and so is a message that grows past maxBytes.
class SysEx7GroupReassembler
{
 public:
  SysEx7GroupReassembler(size_t reservedBytes, size_t maxBytes) : _maxBytes(maxBytes)
  {
    for (auto &g : _groups) g.message.reserve(reservedBytes);
  }

  // Feed one SysEx7 packet (two UMP words). Returns the message, framed with 0xF0/0xF7, when
  // the packet completes one, otherwise nullptr. Valid until the next packet of that group.
  const std::vector<uint8_t> *feed(uint32_t w0, uint32_t w1)
  {
    auto &group = _groups[(w0 >> 24) & 0xFu];
    const uint32_t status = (w0 >> 20) & 0xFu;
    if (status > 0x3) return nullptr;
    const uint32_t numBytes = std::min<uint32_t>((w0 >> 16) & 0xFu, 6);
    const uint8_t bytes[6] = {static_cast<uint8_t>(w0 >> 8),  static_cast<uint8_t>(w0),
                              static_cast<uint8_t>(w1 >> 24), static_cast<uint8_t>(w1 >> 16),
                              static_cast<uint8_t>(w1 >> 8),  static_cast<uint8_t>(w1)};

    if (status == 0x0 || status == 0x1)
    {
      group.message.assign(1, 0xF0);
      group.open = true;
    }
    if (!group.open) return nullptr;
    if (group.message.size() + numBytes + 1 > _maxBytes)
    {
      group.open = false;
      return nullptr;
    }
    group.message.insert(group.message.end(), bytes, bytes + numBytes);
    if (status == 0x1 || status == 0x2) return nullptr;

    group.message.push_back(0xF7);
    group.open = false;
    return &group.message;
  }

  void reset()
  {
    for (auto &g : _groups) g.open = false;
  }

 private:
  struct Group
  {
    std::vector<uint8_t> message;
    bool open = false;
  };
  std::array<Group, 16> _groups;
  size_t _maxBytes;
};

// Per-cycle pool of byte buffers owning SysEx payloads (clap_event_midi_sysex_t
// only borrows a pointer). acquire() copies into a recycled buffer whose heap
// capacity survives reset(), so steady-state audio-thread use does not allocate;
// the pool only grows when one cycle holds more SysEx messages than any before,
// or when a payload outgrows the slot it lands in.
// Handed-out payload pointers stay valid while the pool grows: growth moves the
// inner vector objects, never their heap storage.
class SysExBufferPool
{
 public:
  // Bytes reserved per slot by prepare(). Covers the control-level SysEx that
  // dominates in practice (identity replies, parameter and patch dumps); a
  // larger payload still works, it just grows its slot once and then stays put.
  static constexpr size_t defaultBytesPerEntry = 256;

  // Pre-size the pool (never shrinks), reserve each slot's payload storage and
  // mark all entries free. Reserving up front is what keeps the *first*
  // acquire() of each slot off the allocator: a default-constructed slot has no
  // capacity at all, so without this every slot allocates on first use.
  // Call only from setup, never with payloads in flight - growing a slot here
  // reallocates it and would invalidate a pointer already handed to the host.
  void prepare(size_t entries, size_t bytesPerEntry = defaultBytesPerEntry)
  {
    if (_buffers.size() < entries) _buffers.resize(entries);
    _bytesPerEntry = bytesPerEntry;
    for (auto &b : _buffers) b.reserve(bytesPerEntry);
    _used = 0;
  }

  // copy a payload into the next free buffer and return it
  const std::vector<uint8_t> &acquire(const uint8_t *data, uint32_t size)
  {
    if (_used == _buffers.size())
    {
      // Overflow: this cycle holds more messages than any before. Allocating
      // here is unavoidable, so reserve the new slot too and let it amortize.
      _buffers.emplace_back();
      _buffers.back().reserve(_bytesPerEntry);
    }
    auto &b = _buffers[_used++];
    b.assign(data, data + size);
    return b;
  }

  // number of payloads handed out since the last reset()
  size_t used() const
  {
    return _used;
  }

  size_t bytesInUse() const
  {
    size_t bytes = 0;
    for (size_t i = 0; i < _used; ++i) bytes += _buffers[i].size();
    return bytes;
  }

  // like reset(), but for the oldest entries only: the later ones, and the pointers
  // handed out for them, stay valid
  void releaseFirst(size_t entries)
  {
    entries = std::min(entries, _used);
    std::rotate(_buffers.begin(), _buffers.begin() + static_cast<std::ptrdiff_t>(entries),
                _buffers.begin() + static_cast<std::ptrdiff_t>(_used));
    _used -= entries;
  }

  // mark all entries free without releasing their storage
  void reset()
  {
    _used = 0;
  }

 private:
  std::vector<std::vector<uint8_t>> _buffers;
  size_t _bytesPerEntry = defaultBytesPerEntry;
  size_t _used = 0;
};

}  // namespace ClapWrapper::detail::shared
