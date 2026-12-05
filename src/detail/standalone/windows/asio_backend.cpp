/*
 * The standalone's own ASIO backend, in place of RtAudio's.
 *
 * The drivers are listed from the registry without loading any (asio_registry.h): a
 * device per driver, by the SDK's name for it, which is what settings saved by an RtAudio
 * build hold. A driver is loaded only when it is chosen, and only that one: describeDevice()
 * asks it for its channels, rates and buffer sizes, after a first test of each version of
 * it in a child process (asio_probe.h) whose findings are kept, so that a later launch
 * fills the menus from them without loading anything. The driver then stays loaded for the
 * stream, since some do not survive being loaded again at once.
 *
 * Every driver call is guarded and journaled (asio_driver.h, asio_guard.h). A driver that
 * crashed or hung is abandoned, and no ASIO driver is loaded again until a restart; one
 * isolated after a crash, or by hand, is listed and never loaded until it is allowed again
 * or updated.
 *
 * A running stream is watched: no first callback within a second of start (five after a
 * change of rate, which a device may take a while to lock to), or none for half a second
 * after that, stops it with a message naming the driver. A reset the driver asks
 * for (its control panel changed the buffer size or the rate) is passed to the host, which
 * closes and opens the stream again on the main thread (closesStreamOnReset() is false):
 * never from inside the driver's own call. A driver that keeps asking (ResetStorm) has its
 * stream given up instead. Either trouble is left with the guard (DriverTrouble), so that
 * the window can offer to isolate the driver; neither isolates it on its own.
 *
 * Nothing in here throws.
 */

#include "detail/standalone/standalone_backends.h"
#include "detail/standalone/standalone_details.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

#include "asio_driver.h"
#include "asio_guard.h"
#include "asio_probe.h"
#include "asio_registry.h"

namespace freeaudio::clap_wrapper::standalone
{
namespace
{
using namespace asio;

std::wstring widen(const std::string &text)
{
  if (text.empty()) return {};
  const auto length{
      ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0)};
  std::wstring res(static_cast<size_t>(length), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), res.data(), length);
  return res;
}

DriverIdentity identityOf(const DriverEntry &entry)
{
  return {entry.name, entry.clsid, entry.dllPath, entry.fingerprint};
}

std::string isolationText(const DriverRecord &record)
{
  std::string text{record.reason.empty() ? "isolated" : record.reason};
  if (record.code)
    text +=
        " (" + exceptionName(record.code) + (record.module.empty() ? "" : " in " + record.module) + ")";
  if (!record.date.empty()) text += " on " + record.date;
  return text;
}

class AsioBackend final : public AudioBackend
{
 public:
  AsioBackend()
  {
    registryWatch.start(
        [this]
        {
          // listed again by refreshDevices(), on the main thread
          if (onEvent) onEvent(AudioBackendEvent::DevicesChanged, {});
        });
  }

  ~AsioBackend() override
  {
    registryWatch.stop();
    stop();
    Driver::discard(std::move(driver));
  }

  std::string apiId() const override
  {
    return "asio";
  }

  std::string apiDisplayName() const override
  {
    return "ASIO";
  }

  const std::vector<AudioDevice> &devices() override
  {
    if (!listValid) listDevices();
    return deviceCache;
  }

  void refreshDevices() override
  {
    listValid = false;
    describeFailures.clear();
    // what a driver without a stream said of itself may be about a device since unplugged
    // or plugged in: asked again
    if (!streamOpen) forgetDescription();
  }

  // ASIO has no system default: the driver in use, else the first that can be used
  std::string defaultInputDevice() override
  {
    return defaultOutputDevice();
  }

  std::string defaultOutputDevice() override
  {
    if (driver && !driver->abandoned()) return driver->identity().name;
    for (const auto &device : devices())
    {
      if (device.unavailableReason.empty()) return device.id;
    }
    return {};
  }

  bool describeDevice(const std::string &id, std::string &error) override
  {
    auto *device{deviceNamed(id)};
    const auto *entry{entryNamed(id)};
    if (!device || !entry)
    {
      error = "The ASIO driver '" + id + "' is not installed";
      return false;
    }
    if (device->described) return true;
    if (!device->unavailableReason.empty())
    {
      error = "The ASIO driver " + id + " cannot be used: " + device->unavailableReason;
      return false;
    }
    if (guard().anyAbandoned())
    {
      error = restartText();
      return false;
    }
    if (driver && driver->inControlPanel())
    {
      error = "Close the control panel of " + driver->identity().name + " first";
      return false;
    }
    if (auto failed{describeFailures.find(id)}; failed != describeFailures.end())
    {
      error = failed->second;
      return false;
    }

    const auto identity{identityOf(*entry)};
    const auto standing{guard().standing(id, entry->fingerprint)};

    // the first contact of this version of the driver: in a child process, unless the
    // user said to use it untested
    if (standing != DriverList::Standing::Trusted && standing != DriverList::Standing::Vetted)
    {
      // a driver taking one client only fails in the child while it is loaded here
      if (driver && driver->identity().name == id)
      {
        stop();
        Driver::discard(std::move(driver));
      }

      LOGINFO("Testing the ASIO driver '{}' in a child process", id);
      const auto probe{runProbe(identity, 0, 0)};
      switch (probe.outcome)
      {
        case ProbeResult::Outcome::Passed:
          guard().vet(identity, probe.description);
          if (descriptionFromJson(probe.description, *device)) return true;
          break;  // a report without a description: described here instead
        case ProbeResult::Outcome::Crashed:
        case ProbeResult::Outcome::Hung:
        {
          const bool crashed{probe.outcome == ProbeResult::Outcome::Crashed};
          guard().isolate(identity, crashed ? "crashed while being tested" : "hung while being tested",
                          crashed ? probe.exitCode : 0, probe.operation, probe.module);
          device->unavailableReason = isolationText(*guard().record(id));
          error = probe.summary("The ASIO driver " + id) + " It has been isolated.";
          return false;
        }
        case ProbeResult::Outcome::Failed:
          error = probe.summary("The ASIO driver " + id);
          describeFailures[id] = error;
          return false;
        case ProbeResult::Outcome::NotRun:
          LOGINFO("[WARNING] The ASIO driver '{}' is described without a test", id);
          break;
      }
    }
    else if (const auto record{guard().record(id)};
             record && descriptionFromJson(record->description, *device))
    {
      return true;
    }

    // in this process: a trusted driver, or one the child could not tell about
    if (!loadDriver(*entry, error)) return failDescribe(id, error);
    if (!openDescription.described)
    {
      Description description;
      if (!driver->describe(description, error)) return failDescribe(id, error);
      openDescription = description.device;
    }
    takeDescription(*device, openDescription);
    return true;
  }

  bool open(const AudioStreamRequest &request, AudioStreamInfo &granted, std::string &error) override
  {
    stop();

    if (guard().anyAbandoned())
    {
      error = restartText();
      return false;
    }
    if (driver && driver->inControlPanel())
    {
      error = "Close the control panel of " + driver->identity().name + " first";
      return false;
    }

    const bool useOutput{!request.outputDevice.empty() && request.outputChannels > 0};
    const bool useInput{!request.inputDevice.empty() && request.inputChannels > 0};
    if (!useOutput && !useInput)
    {
      error = "No ASIO channels to open";
      return false;
    }
    if (useOutput && useInput && request.outputDevice != request.inputDevice)
    {
      error = "ASIO opens one driver for both input and output: " + request.outputDevice + " and " +
              request.inputDevice + " cannot be opened together";
      return false;
    }
    const auto &id{useOutput ? request.outputDevice : request.inputDevice};

    // an open the user made, rather than one after a reset: the resets are counted afresh
    if (!resetSinceOpen)
    {
      std::lock_guard<std::mutex> lock(stormLock);
      resetStorm.clear();
    }

    if (!describeDevice(id, error)) return false;
    const auto *entry{entryNamed(id)};
    auto *device{deviceNamed(id)};
    if (!entry || !device) return false;

    // after a reset the driver asked for, it is unloaded and loaded again, as the ASIO SDK
    // has hosts do: some drivers give the buffer size chosen in their panel only
    // then, and deliver nothing at the old one. what it says of itself then is the device's
    const bool reload{resetSinceOpen && driver && driver->identity().name == id};
    if (reload) Driver::discard(std::move(driver));
    if (!loadDriver(*entry, error)) return false;
    if (reload && openDescription.described) takeDescription(*device, openDescription);

    PrepareRequest prepare;
    prepare.inputFirst = useInput ? request.inputFirstChannel : 0;
    prepare.inputCount = useInput ? request.inputChannels : 0;
    prepare.outputFirst = useOutput ? request.outputFirstChannel : 0;
    prepare.outputCount = useOutput ? request.outputChannels : 0;
    prepare.sampleRate = request.sampleRate;
    prepare.bufferFrames = request.bufferFrames;
    // after a reset the driver asked for: the size the user chose in its panel, if the
    // driver's preferred size changed, else the one it ran at
    prepare.preferredAtOpen = reload ? preferredAtOpen : 0;
    prepare.keepDriverRate = reload;
    resetSinceOpen = false;
    resetPending = false;

    Prepared prepared;
    if (!driver->prepare(prepare, prepared, error))
    {
      unloadFailed();
      return false;
    }
    preferredAtOpen = prepared.preferredBuffer;
    slowStartAtOpen = prepared.rateChanged || reload;

    device->currentSampleRate = prepared.sampleRate;
    if (!prepared.rateSettable) device->sampleRateSettable = false;

    granted = {};
    granted.sampleRate = prepared.sampleRate;
    granted.bufferFrames = prepared.bufferFrames;
    granted.maxFramesPerCallback = prepared.bufferFrames;
    granted.inputChannels = prepare.inputCount;
    granted.outputChannels = prepare.outputCount;
    granted.inputLatency = prepared.inputLatency;
    granted.outputLatency = prepared.outputLatency;
    // a driver's figure that is the buffer alone leaves 0, which is then a known 0
    granted.inputLatencyKnown = prepared.latenciesKnown;
    granted.outputLatencyKnown = prepared.latenciesKnown;
    streamOpen = true;
    return true;
  }

  bool start(AudioStreamCallback &callback, std::string &error) override
  {
    if (!driver || !driver->isPrepared())
    {
      error = "No audio stream is open";
      return false;
    }
    if (!driver->start(&callback, error))
    {
      stop();
      unloadFailed();
      return false;
    }
    startWatchdog();
    return true;
  }

  void stop() override
  {
    stopWatchdog();
    streamOpen = false;
    if (!driver) return;

    if (driver->inControlPanel())
    {
      // a driver call now would wait behind the panel's: the panel is waited for first
      // (showControlPanel), and the callback plays silence until then
      stopAfterPanel = true;
      return;
    }
    driver->stop();
    const auto count{driver->xruns()};
    (void)count;  // with logging compiled out
    if (count) LOGINFO("[WARNING] {} ASIO overloads", count);
  }

  bool isOpen() const override
  {
    return streamOpen && driver && driver->isPrepared() && !stopAfterPanel;
  }

  bool isRunning() const override
  {
    return streamOpen && driver && driver->isRunning() && !stopAfterPanel;
  }

  bool sharesOneDevice() const override
  {
    return true;
  }

  bool hasControlPanel() const override
  {
    return true;
  }

  bool showControlPanel() override
  {
    if (!driver || !driver->loaded() || driver->abandoned()) return false;
    std::string error;
    const auto ok{driver->showControlPanel(error)};
    if (stopAfterPanel)
    {
      stopAfterPanel = false;
      driver->stop();
    }
    if (!ok) LOGINFO("[WARNING] {}", error);
    return ok;
  }

  bool closesStreamOnReset() const override
  {
    return false;
  }

  std::vector<AudioDriverEntry> drivers() override
  {
    devices();
    std::vector<AudioDriverEntry> res;
    for (const auto &entry : registry)
    {
      AudioDriverEntry item;
      item.id = entry.name;
      item.name = entry.name;
      item.vendor = entry.fingerprint.company;
      item.version = entry.fingerprint.fileVersion;
      item.path = entry.dllPath;

      const auto record{guard().record(entry.name)};
      if (!entry.unusableReason.empty())
      {
        item.state = AudioDriverEntry::State::NotUsable;
        item.detail = entry.unusableReason;
      }
      else
      {
        switch (guard().standing(entry.name, entry.fingerprint))
        {
          case DriverList::Standing::Isolated:
            item.state = AudioDriverEntry::State::Isolated;
            item.detail = isolationText(*record);
            break;
          case DriverList::Standing::UpdatedIsolated:
            item.state = AudioDriverEntry::State::NotTested;
            item.detail = "updated since it was isolated; tested before its next use";
            break;
          case DriverList::Standing::Vetted:
            item.state = AudioDriverEntry::State::Works;
            item.detail = "tested on " + record->date;
            break;
          case DriverList::Standing::Trusted:
            item.state = AudioDriverEntry::State::Works;
            item.detail = "used without a test since " + record->date;
            break;
          default:
            item.state = AudioDriverEntry::State::NotTested;
            item.detail = "not tested yet";
            break;
        }
      }
      res.push_back(std::move(item));
    }
    return res;
  }

  bool setDriverIsolated(const std::string &id, bool isolated) override
  {
    const auto *entry{entryNamed(id)};
    if (!entry) return false;
    if (isolated)
    {
      if (driver && driver->identity().name == id)
      {
        stop();
        Driver::discard(std::move(driver));
      }
      guard().isolate(identityOf(*entry), "isolated by hand", 0, Operation::None, {});
    }
    else
    {
      guard().allow(id);
    }
    changed();
    return true;
  }

  bool testDriver(const std::string &id, std::string &result) override
  {
    const auto *entry{entryNamed(id)};
    if (!entry)
    {
      result = "The ASIO driver '" + id + "' is not installed";
      return false;
    }
    if (!entry->unusableReason.empty())
    {
      result = "The ASIO driver " + id + " cannot be used: " + entry->unusableReason;
      return false;
    }
    if (driver && driver->identity().name == id)
    {
      if (driver->inControlPanel())
      {
        result = "Close the control panel of " + id + " first";
        return false;
      }
      stop();
      Driver::discard(std::move(driver));
    }

    const auto identity{identityOf(*entry)};
    const auto probe{runProbe(identity, 0, 0)};
    result = probe.summary("The ASIO driver " + id);
    switch (probe.outcome)
    {
      case ProbeResult::Outcome::Passed:
        guard().vet(identity, probe.description);
        break;
      case ProbeResult::Outcome::Crashed:
      case ProbeResult::Outcome::Hung:
      {
        const bool crashed{probe.outcome == ProbeResult::Outcome::Crashed};
        guard().isolate(identity, crashed ? "crashed while being tested" : "hung while being tested",
                        crashed ? probe.exitCode : 0, probe.operation, probe.module);
        result += " It has been isolated.";
        break;
      }
      default:
        break;
    }
    changed();
    return probe.outcome == ProbeResult::Outcome::Passed;
  }

  bool trustDriver(const std::string &id) override
  {
    const auto *entry{entryNamed(id)};
    if (!entry || !entry->unusableReason.empty()) return false;
    guard().trust(identityOf(*entry));
    changed();
    return true;
  }

 private:
  static std::string restartText()
  {
    return "An ASIO driver stopped working in this session. Restart before using ASIO again.";
  }

  void listDevices()
  {
    registry = listDrivers();

    // the paths the crash filter looks for on a faulting stack, taken before any driver
    // is loaded
    std::vector<std::wstring> dlls;
    for (const auto &entry : registry) dlls.push_back(widen(entry.dllPath));
    setKnownDriverDlls(dlls);

    const bool abandoned{guard().anyAbandoned()};
    deviceCache.clear();
    deviceCache.reserve(registry.size());
    for (const auto &entry : registry)
    {
      AudioDevice device;
      device.id = entry.name;
      device.name = entry.name;
      device.legacyName = entry.legacyName;
      device.described = false;
      device.isInterface = true;
      device.unavailableReason = entry.unusableReason;

      if (device.unavailableReason.empty())
      {
        const auto standing{guard().standing(entry.name, entry.fingerprint)};
        const auto record{guard().record(entry.name)};
        if (standing == DriverList::Standing::Isolated && record)
          device.unavailableReason = isolationText(*record);
        else if (abandoned)
          device.unavailableReason = "not until a restart";
        else if (standing == DriverList::Standing::Vetted && record)
          descriptionFromJson(record->description, device);
      }

      // the driver open now: what it told this session, which is newer than the cache
      if (driver && driver->identity().name == entry.name && openDescription.described)
      {
        takeDescription(device, openDescription);
        if (const auto rate{rateFromDriver.exchange(0)}; rate > 0) device.currentSampleRate = rate;
      }
      deviceCache.push_back(std::move(device));
    }
    listValid = true;
  }

  AudioDevice *deviceNamed(const std::string &id)
  {
    devices();
    for (auto &device : deviceCache)
    {
      if (device.id == id) return &device;
    }
    return nullptr;
  }

  const DriverEntry *entryNamed(const std::string &id)
  {
    devices();
    for (const auto &entry : registry)
    {
      if (entry.name == id) return &entry;
    }
    return nullptr;
  }

  static void takeDescription(AudioDevice &device, const AudioDevice &from)
  {
    device.inputChannels = from.inputChannels;
    device.outputChannels = from.outputChannels;
    device.inputChannelNames = from.inputChannelNames;
    device.outputChannelNames = from.outputChannelNames;
    device.sampleRates = from.sampleRates;
    device.currentSampleRate = from.currentSampleRate;
    device.sampleRateSettable = from.sampleRateSettable;
    device.minBufferFrames = from.minBufferFrames;
    device.maxBufferFrames = from.maxBufferFrames;
    device.described = true;
  }

  // a driver that loaded but did not open is loaded afresh the next time: one whose device
  // was plugged back in may deliver only then
  void unloadFailed()
  {
    if (!driver || driver->inControlPanel()) return;
    Driver::discard(std::move(driver));
    forgetDescription();
  }

  bool failDescribe(const std::string &id, const std::string &error)
  {
    // asked again only after the list is made again: a driver that is unplugged or in use
    // stays so for a while, and every menu would load it once more
    if (!guard().anyAbandoned()) describeFailures[id] = error;
    return false;
  }

  // the driver of this entry loaded, and only it: asio has one per process
  bool loadDriver(const DriverEntry &entry, std::string &error)
  {
    if (driver && driver->identity().name == entry.name && driver->loaded() && !driver->abandoned())
      return true;

    if (driver)
    {
      stop();
      Driver::discard(std::move(driver));
    }
    forgetDescription();

    driver = std::make_unique<Driver>(identityOf(entry));
    driver->onEvent = [this, identity = identityOf(entry)](DriverEvent event, uint32_t value)
    { driverEvent(identity, event, value); };
    if (!driver->load(error)) return false;

    Description description;
    if (driver->describe(description, error)) openDescription = description.device;
    return driver->loaded() && !driver->abandoned();
  }

  void changed()
  {
    listValid = false;
    describeFailures.clear();
    if (onEvent) onEvent(AudioBackendEvent::DevicesChanged, {});
  }

  // [driver-threads]
  void driverEvent(const DriverIdentity &identity, DriverEvent event, uint32_t value)
  {
    if (!onEvent) return;
    const auto &name{identity.name};
    switch (event)
    {
      case DriverEvent::ResetRequested:
      {
        const bool stalled{restartForStall.exchange(false)};
        // once per open: a driver may ask several times in a row
        if (!resetPending.exchange(true))
        {
          bool storm{false};
          {
            using namespace std::chrono;
            std::lock_guard<std::mutex> lock(stormLock);
            storm = resetStorm.request(
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
          }
          if (storm)
          {
            // misbehaviour, not a crash: the stream stays closed until the user says, and
            // the driver is isolated only if the user says so. resetPending stays set, which
            // keeps the watchdog quiet and the next requests unanswered
            const std::string message{"The ASIO driver " + name +
                                      (stalled ? " keeps stopping" : " keeps asking to be restarted")};
            LOGINFO("[ERROR] {}", message);
            guard().troubled(
                {identity,
                 stalled ? DriverTrouble::Kind::KeepsStopping : DriverTrouble::Kind::ResetStorm,
                 message});
            onEvent(AudioBackendEvent::StreamGivenUp, message);
            break;
          }
          resetSinceOpen = true;
          onEvent(AudioBackendEvent::ResetRequested, "The ASIO driver " + name + " asked for a reset");
        }
        break;
      }
      case DriverEvent::RateChanged:
        rateFromDriver = value;
        onEvent(AudioBackendEvent::RateChanged,
                "The ASIO driver " + name + " now runs at " + std::to_string(value) + " Hz");
        break;
      case DriverEvent::ClockLost:
        onEvent(AudioBackendEvent::StreamStopped, "The ASIO driver " + name + " lost its clock");
        break;
      case DriverEvent::Abandoned:
        onEvent(AudioBackendEvent::StreamStopped,
                "The ASIO driver " + name + " crashed. Restart before using ASIO again.");
        break;
      case DriverEvent::LatenciesChanged:
        LOGINFO("The ASIO driver '{}' reports new latencies: in {}, out {}", name,
                driver ? driver->inputLatency() : 0, driver ? driver->outputLatency() : 0);
        break;
    }
  }

  void startWatchdog()
  {
    stopWatchdog();
    auto *watched{driver.get()};
    const auto name{watched->identity().name};
    const auto firstCallbackWithin{slowStartAtOpen ? std::chrono::seconds(5) : std::chrono::seconds(1)};
    watching = true;
    watchdog = std::thread(
        [this, watched, name, firstCallbackWithin]
        {
          using namespace std::chrono;
          const auto started{steady_clock::now()};
          std::unique_lock<std::mutex> lock(watchLock);
          while (watching)
          {
            watchWake.wait_for(lock, milliseconds(50));
            if (!watching) break;

            // a driver may go quiet while its panel is open or it waits for its reset
            // (unverified which do): not taken for one that stopped
            if (watched->inControlPanel() || resetPending.load() || watched->abandoned()) continue;

            const auto now{duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count()};
            const auto calls{watched->callbacks()};
            std::string message;
            if (calls == 0 && steady_clock::now() - started > firstCallbackWithin)
              message = "The ASIO driver " + name +
                        " does not deliver audio. Is its device connected, and not in use by another "
                        "application?";
            else if (calls > 0 && now - watched->lastCallbackAt() > 500)
            {
              // a device reconfigured from its own panel (on a rate change, for one) may stop
              // without a word: opened again as if it had asked, the reset storm limiting
              // how often. one that is gone or stays quiet then fails that open
              restartForStall = true;
              driverEvent(watched->identity(), DriverEvent::ResetRequested, 0);
              continue;
            }
            if (message.empty()) continue;

            LOGINFO("[ERROR] {}", message);
            guard().troubled({watched->identity(), DriverTrouble::Kind::NoAudio, message});
            if (onEvent) onEvent(AudioBackendEvent::StreamStopped, message);
            break;
          }
        });
  }

  void stopWatchdog()
  {
    {
      std::lock_guard<std::mutex> lock(watchLock);
      watching = false;
    }
    watchWake.notify_all();
    if (watchdog.joinable()) watchdog.join();
  }

  std::vector<DriverEntry> registry;
  std::vector<AudioDevice> deviceCache;
  bool listValid{false};
  // why a driver could not be described, until the list is made again
  std::map<std::string, std::string> describeFailures;

  std::unique_ptr<Driver> driver;
  // what the loaded driver said of itself; not described while it said nothing (an
  // AudioDevice is described by default, which would be one without channels)
  AudioDevice openDescription{undescribed()};
  static AudioDevice undescribed()
  {
    AudioDevice device;
    device.described = false;
    return device;
  }
  void forgetDescription()
  {
    openDescription = undescribed();
  }
  bool streamOpen{false};
  bool stopAfterPanel{false};
  std::atomic<bool> resetPending{false}, resetSinceOpen{false};
  // the reset is the watchdog's, for a driver whose callbacks stopped, not one it asked for
  std::atomic<bool> restartForStall{false};
  long preferredAtOpen{0};  // the driver's preferred buffer size when the stream opened
  // the driver's rate was changed, or it was loaded again after a reset: its device may
  // take seconds to deliver
  bool slowStartAtOpen{false};
  std::mutex stormLock;
  ResetStorm resetStorm;
  std::atomic<uint32_t> rateFromDriver{0};

  std::thread watchdog;
  std::mutex watchLock;
  std::condition_variable watchWake;
  bool watching{false};

  RegistryWatch registryWatch;
};
}  // namespace

std::unique_ptr<AudioBackend> createAsioBackend()
{
  return std::make_unique<AsioBackend>();
}
}  // namespace freeaudio::clap_wrapper::standalone
