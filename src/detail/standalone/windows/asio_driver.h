#pragma once

/*
 * One ASIO driver, loaded and talked to without the SDK's host glue (asio.cpp,
 * asiodrivers.cpp), whose process-wide singleton is what this replaces.
 *
 * The driver lives on a thread of its own (DriverThread): an STA thread with a message loop
 * and a hidden top-level window. CoCreateInstance, every IASIO call and Release happen on
 * it and nowhere else, which is what COM wants for a driver registered as "Apartment". The
 * caller posts a call and waits for it with a timeout; each call goes through the
 * structured exception guard (asio_seh.h) and is written to the crash journal around it
 * (asio_guard.h). A call that faults or does not return in time abandons the driver: it is
 * never called again, not even Release, and its thread and memory are left where they are.
 *
 * While waiting, the caller handles the messages sent to its windows, as a driver may send
 * some from init() or its control panel; the control panel's wait handles every message,
 * since the panel may be modal and owned by the caller's window.
 *
 * Lifecycle, torn down backwards and idempotently:
 *   loaded (CoCreateInstance) > initialised (init) > prepared (createBuffers) > running (start)
 *
 * The callbacks carry no context, so one set of static functions reaches the single loaded
 * driver through an atomic pointer. bufferSwitch converts to and from float (asio_formats.h),
 * calls the stream's callback and outputReady() where the driver has it, and makes no other
 * driver call. Messages that ask for a reset are passed on (onEvent), never acted on inside
 * the callback, which may run inside a driver call.
 *
 * Windows only. Nothing in here throws.
 */

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "asio_guard.h"

struct IASIO;

namespace freeaudio::clap_wrapper::standalone::asio
{
// how long a call may take before the driver is taken for hung
constexpr uint32_t loadTimeoutMs{10000};     // CoCreateInstance and init
constexpr uint32_t callTimeoutMs{5000};      // createBuffers, start, setSampleRate, queries
constexpr uint32_t teardownTimeoutMs{3000};  // stop, disposeBuffers, Release

// the window drivers get as their owner (init's sysHandle): the standalone's main window,
// set by the frontend; the driver thread's own hidden window until then
void setOwnerWindow(void *hwnd);

class DriverThread;

// what describe() found out
struct Description
{
  AudioDevice device;  // channels and their names, rates, current rate, buffer range
  long preferredBuffer{0};
  long granularity{0};  // -1: powers of two between min and max
  long sampleType{0};   // of the first output channel, else the first input
  std::string driverName;
  long driverVersion{0};
};

struct PrepareRequest
{
  uint32_t inputFirst{0}, inputCount{0};
  uint32_t outputFirst{0}, outputCount{0};
  uint32_t sampleRate{0};    // 0 keeps the driver's
  uint32_t bufferFrames{0};  // 0 takes the driver's preferred size
  // after a reset: the driver's preferred size when the stream opened, 0 otherwise. a
  // preferred size that differs now wins over bufferFrames (bufferSizeAfterReset)
  long preferredAtOpen{0};
  // after a reset: the rate the driver has now wins over sampleRate, as its panel may
  // have changed it
  bool keepDriverRate{false};
};

struct Prepared
{
  uint32_t sampleRate{0};
  uint32_t bufferFrames{0};
  uint32_t inputLatency{0}, outputLatency{0};  // without the buffer
  bool latenciesKnown{false};                  // getLatencies answered: a 0 above is a known 0
  bool rateSettable{true};
  // the driver was set to another rate: a device locking its clock to it (an AVB
  // interface) may take more than a second before its first callback
  bool rateChanged{false};
  long preferredBuffer{0};  // the driver's, as getBufferSize said it for this stream
};

// what the driver tells, from its own threads
enum class DriverEvent
{
  ResetRequested,  // kAsioResetRequest or kAsioResyncRequest: close and open again
  RateChanged,     // sampleRateDidChange, to a rate (value) other than the stream's
  ClockLost,       // sampleRateDidChange with 0
  LatenciesChanged,
  Abandoned,  // it crashed on its own thread, outside any call: the stream is gone
};

class Driver
{
 public:
  explicit Driver(DriverIdentity identity);
  ~Driver();
  Driver(const Driver &) = delete;
  Driver &operator=(const Driver &) = delete;

  const DriverIdentity &identity() const
  {
    return id;
  }

  // CoCreateInstance and init(). false, with a message naming the driver, where it fails
  bool load(std::string &error);
  bool loaded() const
  {
    return iasio != nullptr;
  }

  bool describe(Description &description, std::string &error);

  // the rate, the buffers and the latencies for a stream on these channels
  bool prepare(const PrepareRequest &request, Prepared &prepared, std::string &error);
  bool isPrepared() const
  {
    return prepared.load();
  }

  // process() calls begin
  bool start(AudioStreamCallback *callback, std::string &error);
  bool isRunning() const
  {
    return running.load();
  }

  // stops and disposes the buffers; the driver stays loaded and initialised
  void stop();

  // Release; the object is then done with
  void release();

  bool showControlPanel(std::string &error);
  bool inControlPanel() const
  {
    return panelOpen.load();
  }

  // a call crashed or hung: the driver is never called again
  bool abandoned() const;

  // the stream's health, for a watchdog [any-thread]
  uint64_t callbacks() const
  {
    return callbackCount.load();
  }
  // steady clock milliseconds at the last callback
  int64_t lastCallbackAt() const
  {
    return lastCallback.load();
  }
  uint32_t xruns()
  {
    return overloads.exchange(0);
  }
  // the latencies as the driver reported them last, without the buffer
  uint32_t inputLatency() const
  {
    return latencyIn.load();
  }
  uint32_t outputLatency() const
  {
    return latencyOut.load();
  }

  // [driver-threads] set before load()
  std::function<void(DriverEvent, uint32_t value)> onEvent;

  // a driver that is done with: deleted, or, abandoned, left alive for good, since its
  // threads may still call back into it
  static void discard(std::unique_ptr<Driver> driver);

  // the static callbacks' way in
  void bufferSwitch(long index);
  void rateChanged(double rate);
  long message(long selector, long value);

 private:
  // runs work on the driver thread, guarded and journaled; false with error set where the
  // driver crashed or hung, which abandons it
  bool call(Operation operation, uint32_t timeoutMs, const std::function<long(IASIO *)> &work,
            long &result, std::string &error, bool allMessages = false);
  void abandon(Operation operation, const std::string &kind, uint32_t code, const void *address,
               std::string &error);
  // message: the driver's own words, copied in the call that failed (errorMessageOf)
  std::string driverError(const std::string &what, long result, const std::string &message);
  void refreshLatencies();
  // released and loaded again, as when the stream opens; false where that fails
  bool reload(std::string &error);

  DriverIdentity id;
  std::unique_ptr<DriverThread> thread;
  IASIO *iasio{nullptr};
  bool initialised{false};

  // the stream, set up by prepare() and read by bufferSwitch
  struct Stream;
  std::unique_ptr<Stream> stream;
  std::atomic<bool> prepared{false}, running{false}, panelOpen{false};
  std::atomic<AudioStreamCallback *> callback{nullptr};
  std::atomic<uint64_t> callbackCount{0};
  std::atomic<int64_t> lastCallback{0};
  std::atomic<uint32_t> overloads{0};
  std::atomic<uint32_t> latencyIn{0}, latencyOut{0};
  std::atomic<bool> latencyKnown{false};
  std::atomic<uint32_t> streamRate{0};
};
}  // namespace freeaudio::clap_wrapper::standalone::asio
