#pragma once

/*
    CoreMIDI for the AUv3 host apps (macOS and iOS)

    This file is part of the clap-wrappers project which is released under MIT License.
    See file LICENSE or go to https://github.com/free-audio/clap-wrapper for full license details.
*/

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreMIDI/CoreMIDI.h>
#import <Foundation/Foundation.h>

#include <mach/mach_time.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "../shared/midi_translation.h"

namespace free_audio::auv3_host
{

// Cuts the packets of one MIDI source into messages. CoreMIDI puts messages with the same time
// stamp into one packet, and a long SysEx into several.
class MIDIParser
{
 public:
  // AUMIDIEvent counts the bytes of a message in 16 bits. A longer SysEx is left out.
  static constexpr size_t kMaxMessage = 65535;

  template <class Emit>
  void feed(const uint8_t *data, size_t size, Emit &&emit)
  {
    for (size_t i = 0; i < size;)
    {
      const uint8_t byte = data[i];
      if (byte >= 0xF8)  // realtime, allowed inside a SysEx
      {
        if (ClapWrapper::detail::shared::midi1MessageSize(byte) == 1) emit(&data[i], size_t{1});
        ++i;
        continue;
      }
      if (byte == 0xF0)
      {
        _sysEx.assign(1, byte);
        _inSysEx = true;
        ++i;
        continue;
      }
      if (_inSysEx && (byte < 0x80 || byte == 0xF7))
      {
        if (_sysEx.size() <= kMaxMessage) _sysEx.push_back(byte);
        if (byte == 0xF7)
        {
          _inSysEx = false;
          if (_sysEx.size() <= kMaxMessage) emit(_sysEx.data(), _sysEx.size());
        }
        ++i;
        continue;
      }

      _inSysEx = false;  // any other status byte ends an unfinished one
      const size_t length = ClapWrapper::detail::shared::midi1MessageSize(byte);
      if (length == 0 || i + length > size)
      {
        ++i;
        continue;
      }
      emit(&data[i], length);
      i += length;
    }
  }

 private:
  std::vector<uint8_t> _sysEx;
  bool _inSysEx = false;
};

// Byte queue from the render thread, the only writer, to one reader. Takes messages of any size
// that fits, and never a part of one.
class MIDIOutputQueue
{
 public:
  explicit MIDIOutputQueue(uint32_t capacity = 128 * 1024) : _data(capacity)
  {
  }

  bool push(const uint8_t *message, uint32_t size)
  {
    const uint32_t write = _write.load(std::memory_order_relaxed);
    const uint32_t used = distance(_read.load(std::memory_order_acquire), write);
    // one byte stays free, which tells a full queue from an empty one
    if (size == 0 || size > _data.size() || used + sizeof(size) + size >= _data.size()) return false;
    const auto next =
        copyIn(copyIn(write, reinterpret_cast<const uint8_t *>(&size), sizeof(size)), message, size);
    _write.store(next, std::memory_order_release);
    return true;
  }

  // false if there is none
  bool pop(std::vector<uint8_t> &message)
  {
    const uint32_t read = _read.load(std::memory_order_relaxed);
    if (read == _write.load(std::memory_order_acquire)) return false;
    uint32_t size = 0;
    const uint32_t start = copyOut(read, reinterpret_cast<uint8_t *>(&size), sizeof(size));
    message.resize(size);
    _read.store(copyOut(start, message.data(), size), std::memory_order_release);
    return true;
  }

 private:
  uint32_t capacity() const
  {
    return static_cast<uint32_t>(_data.size());
  }
  uint32_t distance(uint32_t from, uint32_t to) const
  {
    return to >= from ? to - from : to + capacity() - from;
  }
  uint32_t copyIn(uint32_t at, const uint8_t *bytes, uint32_t size)
  {
    const uint32_t first = std::min(size, capacity() - at);
    std::memcpy(_data.data() + at, bytes, first);
    std::memcpy(_data.data(), bytes + first, size - first);
    return (at + size) % capacity();
  }
  uint32_t copyOut(uint32_t at, uint8_t *bytes, uint32_t size) const
  {
    const uint32_t first = std::min(size, capacity() - at);
    std::memcpy(bytes, _data.data() + at, first);
    std::memcpy(bytes + first, _data.data(), size - first);
    return (at + size) % capacity();
  }

  std::vector<uint8_t> _data;
  std::atomic<uint32_t> _read{0}, _write{0};
};

// All MIDI sources of the system to the audio unit.
class MIDIInput
{
 public:
  ~MIDIInput()
  {
    close();
  }

  OSStatus open(MIDIClientRef client, AUScheduleMIDIEventBlock schedule)
  {
    _receiver->schedule = schedule;
    return MIDIInputPortCreate(client, CFSTR("Input"), receive, _receiver.get(), &_port);
  }

  // Connects what is not connected yet. Call again when the MIDI setup changes. `except` is the
  // app's own source, which would send the audio unit its own output.
  size_t connectAll(MIDIEndpointRef except)
  {
    if (!_port) return 0;
    std::set<MIDIEndpointRef> present;
    for (ItemCount i = 0; i < MIDIGetNumberOfSources(); ++i)
    {
      const MIDIEndpointRef source = MIDIGetSource(i);
      if (source == 0 || source == except) continue;
      // the reference tells the sources apart in receive()
      if (_connected.count(source) != 0 ||
          MIDIPortConnectSource(_port, source, reinterpret_cast<void *>(uintptr_t{source})) == noErr)
        present.insert(source);
    }
    _connected = std::move(present);
    return _connected.size();
  }

  void close()
  {
    if (!_port) return;
    MIDIPortDispose(_port);
    _port = 0;
    _connected.clear();
    // Nobody says that the port waits for receive() to return, so that gets a second to do so.
    const auto receiver = _receiver;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                     (void)receiver;
                   });
  }

 private:
  // only used on CoreMIDI's thread once the port is open
  struct Receiver
  {
    AUScheduleMIDIEventBlock schedule = nil;
    std::map<void *, MIDIParser> parsers;
  };

  static void receive(const MIDIPacketList *list, void *context, void *source)
  {
    auto &receiver = *static_cast<Receiver *>(context);
    auto &parser = receiver.parsers[source];
    const MIDIPacket *packet = &list->packet[0];
    for (UInt32 i = 0; i < list->numPackets; ++i, packet = MIDIPacketNext(packet))
    {
      parser.feed(
          packet->data, packet->length, [&](const uint8_t *message, size_t size)
          { receiver.schedule(AUEventSampleTimeImmediate, 0, static_cast<NSInteger>(size), message); });
    }
  }

  MIDIPortRef _port = 0;
  std::shared_ptr<Receiver> _receiver = std::make_shared<Receiver>();
  std::set<MIDIEndpointRef> _connected;
};

// The MIDI output of the audio unit as a virtual source that other apps can connect to.
class MIDIOutput
{
 public:
  ~MIDIOutput()
  {
    close();
  }

  OSStatus open(MIDIClientRef client, NSString *name)
  {
    const OSStatus status = MIDISourceCreate(client, (__bridge CFStringRef)name, &_source);
    if (status != noErr) return status;

    // MIDIReceived() takes locks, so it is kept off the render thread. Messages are stamped with
    // the time they are taken from the queue, which makes for up to 1 ms of jitter.
    _dispatchQueue = dispatch_queue_create("clap-wrapper.midi-out", DISPATCH_QUEUE_SERIAL);
    dispatch_set_target_queue(_dispatchQueue, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    _timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _dispatchQueue);
    dispatch_source_set_timer(_timer, DISPATCH_TIME_NOW, 1 * NSEC_PER_MSEC, 100 * NSEC_PER_USEC);
    dispatch_source_set_event_handler(_timer, ^{
      this->drain();
    });
    dispatch_resume(_timer);
    return noErr;
  }

  // For the audio unit, which may keep it longer than this object lives
  AUMIDIOutputEventBlock block() const
  {
    const auto queue = _queue;
    auto *const target = queue.get();
    return ^OSStatus(AUEventSampleTime, uint8_t, NSInteger size, const uint8_t *data) {
      (void)queue;  // keeps it alive
      if (size <= 0) return noErr;
      return target->push(data, static_cast<uint32_t>(size)) ? noErr
                                                             : kAudioUnitErr_MIDIOutputBufferFull;
    };
  }

  MIDIEndpointRef source() const
  {
    return _source;
  }

  void close()
  {
    if (_timer)
    {
      dispatch_source_cancel(_timer);
      // wait for a handler that is still running
      dispatch_sync(_dispatchQueue, ^{
                    });
      _timer = nil;
    }
    if (_source) MIDIEndpointDispose(_source);
    _source = 0;
  }

 private:
  void drain()
  {
    constexpr size_t maxPacket =
        65536 - offsetof(MIDIPacketList, packet) - offsetof(MIDIPacket, data) - 4;
    while (_queue->pop(_message))
    {
      for (size_t at = 0; at < _message.size(); at += maxPacket)
      {
        auto *list = reinterpret_cast<MIDIPacketList *>(_list);
        MIDIPacket *packet = MIDIPacketListInit(list);
        packet = MIDIPacketListAdd(list, sizeof(_list), packet, mach_absolute_time(),
                                   std::min(maxPacket, _message.size() - at), _message.data() + at);
        if (packet) MIDIReceived(_source, list);
      }
    }
  }

  std::shared_ptr<MIDIOutputQueue> _queue = std::make_shared<MIDIOutputQueue>();
  MIDIEndpointRef _source = 0;
  dispatch_queue_t _dispatchQueue = nil;
  dispatch_source_t _timer = nil;
  // only used by drain()
  std::vector<uint8_t> _message;
  alignas(8) uint8_t _list[65536];
};

// A source node that renders one output bus of an audio unit. For one without audio outputs, such
// as a MIDI processor, `bus` is 0 and the node is silent: the audio unit only gets and sends MIDI
// while somebody renders it.
API_AVAILABLE(macos(10.15), ios(13.0))
inline AVAudioSourceNode *makeSourceNode(AUAudioUnit *audioUnit, NSUInteger bus, AVAudioFormat *format)
{
  // renderBlock, not internalRenderBlock: the latter does not deliver scheduled events
  AURenderBlock render = audioUnit.renderBlock;
  const bool hasOutput = bus < audioUnit.outputBusses.count;
  return [[AVAudioSourceNode alloc]
      initWithFormat:format
         renderBlock:^OSStatus(BOOL *isSilence, const AudioTimeStamp *timestamp,
                               AVAudioFrameCount frameCount, AudioBufferList *outputData) {
           AudioUnitRenderActionFlags flags = 0;
           const OSStatus status =
               render(&flags, timestamp, frameCount, static_cast<NSInteger>(bus), outputData, nil);
           if (hasOutput) return status;
           for (UInt32 i = 0; i < outputData->mNumberBuffers; ++i)
             std::memset(outputData->mBuffers[i].mData, 0, outputData->mBuffers[i].mDataByteSize);
           *isSilence = YES;
           return noErr;
         }];
}

}  // namespace free_audio::auv3_host
