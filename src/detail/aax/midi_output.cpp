#include "midi_output.h"

#include <algorithm>

using namespace ClapWrapper::detail::shared;

namespace
{
// Ports are only told apart to match a note off with its note; a note on without one means the first.
int16_t notePort(int32_t port)
{
  return port < 0 || port > INT16_MAX ? int16_t(0) : static_cast<int16_t>(port);
}

// What Pro Tools takes from a plug-in according to AAX_IMIDINode::PostMIDIPacket(). The samples of
// the SDK post other messages as well, so these are not held back here. But only for these a refusal
// can mean a lack of room: for any other it may just as well be that the host never takes it, and a
// plugin told to try again would do so for ever.
bool isSupportedByProTools(uint8_t status, uint8_t data1)
{
  switch (status & 0xF0)
  {
    case 0x80:
    case 0x90:
    case 0xA0:
    case 0xC0:
    case 0xD0:
    case 0xE0:
      return true;
    case 0xB0:
      return data1 == 0;  // bank select
    default:
      return false;
  }
}
}  // namespace

void AAXMidiOutput::beginRender(AAX_IMIDINode *node, uint32_t frames)
{
  _node = node;
  _rendering = true;
  _lastFrame = frames > 0 ? frames - 1 : 0;
  if (!_node)
  {
    // what the host has been sent so far ends once it listens again
    endAllNotes();
    return;
  }

  _notes.end([](const SoundingNote &n) { return n.ending; },
             [this](const SoundingNote &n) { return postNoteOff(0, n.channel, n.key, 0.0); });
  _pending.deliver([this](const clap_multi_event_t &event) { translate(event); },
                   [this](const clap_multi_event_t &, const clap_event_note_t &off)
                   {
                     _notes.end([&](const SoundingNote &n) { return n.matches(off); },
                                [this](const SoundingNote &n)
                                { return postNoteOff(0, n.channel, n.key, 0.0); });
                   });
}

bool AAXMidiOutput::send(const clap_event_header_t &event)
{
  const auto &e = reinterpret_cast<const clap_multi_event_t &>(event);
  if (_node) return translate(e);
  if (_rendering) return true;  // the host has no node, so there is nobody to keep it for

  // the end of a note the host is playing must arrive however late the next render is
  const auto off = asNoteOff(event);
  return _pending.add(e, off && _notes.endLater(*off));
}

bool AAXMidiOutput::translate(const clap_multi_event_t &event)
{
  switch (event.header.type)
  {
    case CLAP_EVENT_NOTE_ON:
      return noteOn(event.note);
    case CLAP_EVENT_NOTE_OFF:
    case CLAP_EVENT_NOTE_CHOKE:
      return noteOff(event.note);
    case CLAP_EVENT_NOTE_EXPRESSION:
      return noteExpression(event.noteexpression);
    case CLAP_EVENT_MIDI:
      return message(event.header.time, event.midi.port_index, event.midi.data[0], event.midi.data[1],
                     event.midi.data[2]);
    case CLAP_EVENT_MIDI_SYSEX:
      sysEx(event.header.time, event.sysex.buffer, event.sysex.size);
      return true;
    case CLAP_EVENT_MIDI2:
      return midi2(event.midi2);
    default:
      return true;
  }
}

bool AAXMidiOutput::noteOn(const clap_event_note_t &note)
{
  // wildcards are not allowed here
  if (note.channel < 0 || note.channel > 15 || note.key < 0 || note.key > 127) return true;

  // velocity 0 would be a note off in MIDI 1.0
  const uint32_t velocity = (std::max)(1u, unitToInt(note.velocity, 127));
  if (!postMessage(note.header.time, static_cast<uint8_t>(0x90 | note.channel),
                   static_cast<uint8_t>(note.key), static_cast<uint8_t>(velocity)))
    return false;
  _notes.add(notePort(note.port_index), note.channel, note.key, note.note_id);
  return true;
}

// Ends every sounding note the address matches. MIDI has no choke, so that is a note off as well.
bool AAXMidiOutput::noteOff(const clap_event_note_t &note)
{
  const bool choke = note.header.type == CLAP_EVENT_NOTE_CHOKE;
  const double velocity = choke ? 0.0 : note.velocity;
  bool sent = true;
  const bool found = _notes.end([&](const SoundingNote &n) { return n.matches(note); },
                                [&](const SoundingNote &n)
                                {
                                  const bool ok =
                                      postNoteOff(note.header.time, n.channel, n.key, velocity);
                                  sent = sent && ok;
                                  return ok;
                                });
  if (found || choke) return sent;

  // not one of ours, but it says which key it means
  if (note.channel < 0 || note.channel > 15 || note.key < 0 || note.key > 127) return true;
  return postNoteOff(note.header.time, note.channel, note.key, velocity);
}

bool AAXMidiOutput::postNoteOff(uint32_t time, int16_t channel, int16_t key, double velocity)
{
  return postMessage(time, static_cast<uint8_t>(0x80 | channel), static_cast<uint8_t>(key),
                     static_cast<uint8_t>(unitToInt(velocity, 127)));
}

// Pressure becomes poly or channel pressure and tuning a pitch bend; the others have no equivalent.
bool AAXMidiOutput::noteExpression(const clap_event_note_expression_t &expression)
{
  bool sent = true;
  _notes.resolve(expression,
                 [&](const clap_event_note_expression_t &e)
                 {
                   uint8_t bytes[3];
                   if (noteExpressionToMidi1(e, bytes) > 0)
                     sent = postMessage(e.header.time, bytes[0], bytes[1], bytes[2]) && sent;
                 });
  return sent;
}

bool AAXMidiOutput::message(uint32_t time, uint16_t port, uint8_t status, uint8_t data1, uint8_t data2)
{
  const bool sent = postMessage(time, status, data1, data2);

  const uint8_t command = status & 0xF0;
  if (command != 0x80 && command != 0x90) return sent;
  const int16_t channel = status & 0x0F;
  const int16_t key = data1 & 0x7F;
  if (command == 0x90 && (data2 & 0x7F) != 0)
  {
    if (sent) _notes.add(notePort(port), channel, key, -1);
    return sent;
  }
  // it ends the key on the one node there is, whichever port started it
  _notes.end([&](const SoundingNote &n) { return n.channel == channel && n.key == key; },
             [&](const SoundingNote &) { return sent; });
  return sent;
}

bool AAXMidiOutput::midi2(const clap_event_midi2_t &event)
{
  const uint32_t time = event.header.time;
  const uint32_t *words = event.data;
  const uint32_t type = words[0] >> 28;
  switch (type)
  {
    case 0x1:  // system common and real time
    case 0x2:  // MIDI 1.0 channel voice
    {
      const auto status = static_cast<uint8_t>(words[0] >> 16);
      if ((type == 0x1) != (status >= 0xF0)) return true;
      return message(time, event.port_index, status, static_cast<uint8_t>(words[0] >> 8),
                     static_cast<uint8_t>(words[0]));
    }
    case 0x3:
      if (const auto *complete = _sysEx7.feed(words[0], words[1]))
        sysEx(time, complete->data(), complete->size());
      return true;
    case 0x4:  // MIDI 2.0 channel voice
      break;
    default:
      return true;
  }

  uint8_t bytes[3];
  if (midi2ChannelVoiceToMidi1(words, bytes) == 0) return true;
  if ((bytes[0] & 0xF0) == 0xC0 && (words[0] & 1u) != 0)
  {
    // the bank, which MIDI 2.0 carries in the program change
    const auto controller = static_cast<uint8_t>(0xB0 | (bytes[0] & 0x0F));
    if (!message(time, event.port_index, controller, 0, static_cast<uint8_t>((words[1] >> 8) & 0x7F)) ||
        !message(time, event.port_index, controller, 32, static_cast<uint8_t>(words[1] & 0x7F)))
      return false;
  }
  return message(time, event.port_index, bytes[0], bytes[1], bytes[2]);
}

// A series of packets of up to 4 bytes at the same time, see AAX_CMidiStream. The framing belongs
// to the message there, so it is added for a plugin that leaves it out.
//
// A refused message is given up without telling the plugin: AAX_eMIDINodeType_LocalOutput promises
// that there is no limit, so it is not for lack of room.
void AAXMidiOutput::sysEx(uint32_t time, const uint8_t *data, size_t size)
{
  if (!data || size == 0) return;

  uint8_t packet[4];
  uint32_t used = 0;
  const auto put = [&](uint8_t byte)
  {
    packet[used++] = byte;
    if (used < 4) return true;
    used = 0;
    return post(time, packet, 4);
  };

  if (data[0] != 0xF0) put(0xF0);
  for (size_t i = 0; i < size; ++i)
  {
    if (!put(data[i])) return;
  }
  if (data[size - 1] != 0xF7 && !put(0xF7)) return;
  if (used > 0) post(time, packet, used);
}

bool AAXMidiOutput::postMessage(uint32_t time, uint8_t status, uint8_t data1, uint8_t data2)
{
  const uint32_t size = midi1MessageSize(status);
  if (size == 0) return true;
  const uint8_t bytes[3] = {status, static_cast<uint8_t>(data1 & 0x7F),
                            static_cast<uint8_t>(data2 & 0x7F)};
  return post(time, bytes, size) || !isSupportedByProTools(status, bytes[1]);
}

bool AAXMidiOutput::post(uint32_t time, const uint8_t *data, uint32_t size)
{
  AAX_CMidiPacket packet = {};
  packet.mTimestamp = (std::min)(time, _lastFrame);
  packet.mLength = size;
  packet.mIsImmediate = false;
  std::copy_n(data, size, packet.mData);
  // the samples of the SDK post packets from the stack, so the host copies them
  return _node->PostMIDIPacket(&packet) == AAX_SUCCESS;
}
