#pragma once

// utilities that are needed all over the different code parts

// #include "AAX.h"
#include "clap/clap.h"
#include <vector>
#include <string>
#include <atomic>
#include <cstdint>

std::string createAAXId(clap_id id);
uint32_t AAXIDfromString(const char *str);
uint32_t AAXIDfromString(const std::string &str);
std::vector<std::string> generateShortStrings(const std::string &input);

#pragma once
#include <atomic>
#include <cstdint>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>

struct ParamChange
{
  clap_id paramID;  // we are using the clap_id
  double value;     // applied to clap value range
  void *cookie;     // cookie from param_info
};

// The host's parameter changes on their way to the render. A ring takes them in order. When
// it is full, or a value of the parameter already waits in its overflow slot, the newest value
// replaces the one in the slot, which the render takes after the parameter's older values in
// the ring: a burst loses values in between, never the last one. Host threads push one at a
// time; the render or a flush pops, never both at once.
class ParamChangeQueue
{
 public:
  ParamChangeQueue() : _buffer(nullptr), _capacity(0), _indexMask(0), _writeIndex(0), _readIndex(0)
  {
  }

  ~ParamChangeQueue()
  {
    delete[] _buffer;
  }

  // Must be called before first use, with a slot for each parameter
  bool init(size_t capacity, size_t slots)
  {
    if (capacity < 2) return false;

    // Round up to next power of two
    size_t pow2 = 1;
    while (pow2 < capacity) pow2 <<= 1;

    _capacity = pow2;
    _indexMask = pow2 - 1;

    _buffer = new ParamChange[_capacity];

    if (!_buffer) return false;

    _writeIndex.store(0, std::memory_order_relaxed);
    _readIndex.store(0, std::memory_order_relaxed);

    _slots.reset(new Slot[slots]);
    _numSlots = slots;
    _scan = slots;

    return true;
  }

  // Names the parameter of a slot; before the first push
  void setSlot(size_t slot, clap_id paramID, void *cookie)
  {
    if (slot >= _numSlots) return;
    _slots[slot].paramID = paramID;
    _slots[slot].cookie = cookie;
  }

  // Producer threads (the host's); false only for a slot that does not exist
  bool push(const ParamChange &change, size_t slot)
  {
    if (slot >= _numSlots) return false;
    std::lock_guard<std::mutex> lock(_pushLock);

    auto &s = _slots[slot];
    const uint64_t write = _writeIndex.load(std::memory_order_relaxed);
    const uint64_t nextWrite = write + 1;

    if (!std::isnan(s.value.load(std::memory_order_acquire)))
    {
      // a value waits in the slot, and a newer one must not overtake it through the ring;
      // if the render takes the old one just now, this one waits on its own
      s.value.store(change.value, std::memory_order_release);
      _overflowPending.store(true, std::memory_order_release);
      return true;
    }

    // Full? (one slot is always left empty)
    if (nextWrite - _readIndex.load(std::memory_order_acquire) > _capacity)
    {
      // the parameter's older values in the ring go to the plugin first
      s.ringPosition.store(write, std::memory_order_relaxed);
      s.value.store(change.value, std::memory_order_release);
      _overflowPending.store(true, std::memory_order_release);
      return true;
    }

    _buffer[write & _indexMask] = change;
    _writeIndex.store(nextWrite, std::memory_order_release);
    return true;
  }

  // Consumer thread (Audio thread)
  bool pop(ParamChange &outChange)
  {
    while (true)
    {
      const uint64_t read = _readIndex.load(std::memory_order_relaxed);
      if (read != _writeIndex.load(std::memory_order_acquire))
      {
        outChange = _buffer[read & _indexMask];
        _readIndex.store(read + 1, std::memory_order_release);
        return true;
      }

      // the ring is empty: the values that did not fit
      if (_scan >= _numSlots)
      {
        if (!_overflowPending.exchange(false, std::memory_order_acq_rel)) return false;
        _scan = 0;
      }
      auto &s = _slots[_scan];
      if (std::isnan(s.value.load(std::memory_order_acquire)))
      {
        ++_scan;
        continue;
      }
      // filled while this ran: the ring has the parameter's older values now, take them first
      if (read < s.ringPosition.load(std::memory_order_relaxed)) continue;

      ++_scan;
      const double value = s.value.exchange(kEmpty, std::memory_order_acq_rel);
      outChange = {s.paramID, value, s.cookie};
      return true;
    }
  }

  // Optional: clear queue (not realtime-safe)
  void clear()
  {
    _readIndex.store(_writeIndex.load(std::memory_order_relaxed), std::memory_order_relaxed);
    _overflowPending.store(false, std::memory_order_relaxed);
    for (size_t i = 0; i < _numSlots; ++i) _slots[i].value.store(kEmpty, std::memory_order_relaxed);
    _scan = _numSlots;
  }

 private:
  // a slot's value while it holds none; taking the value empties the slot in one step
  static constexpr double kEmpty = std::numeric_limits<double>::quiet_NaN();
  struct Slot
  {
    clap_id paramID = CLAP_INVALID_ID;
    void *cookie = nullptr;
    std::atomic<double> value{kEmpty};
    // the ring's write position when the slot was filled: what came before is older
    std::atomic<uint64_t> ringPosition{0};
  };

  ParamChange *_buffer = nullptr;
  size_t _capacity;
  size_t _indexMask;

  std::atomic<uint64_t> _writeIndex;
  std::atomic<uint64_t> _readIndex;

  // SPSC: the host's threads take turns to produce
  std::mutex _pushLock;
  std::unique_ptr<Slot[]> _slots;
  size_t _numSlots = 0;
  std::atomic<bool> _overflowPending{false};
  size_t _scan = 0;  // the consumer's position in _slots
};
