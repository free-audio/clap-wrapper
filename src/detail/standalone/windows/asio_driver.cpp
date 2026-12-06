#include "asio_driver.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "asio_formats.h"
#include "asio_seh.h"
#include "detail/os/log.h"

// the ASIO SDK's interface and types only, never its host glue. its asiosys.h defines MAC
// and friends for itself, which are not ours to keep
#pragma push_macro("MAC")
#pragma push_macro("LINUX")
#include <iasiodrv.h>
#pragma pop_macro("LINUX")
#pragma pop_macro("MAC")

namespace freeaudio::clap_wrapper::standalone::asio
{
// asio_formats.h has the sdk's sample types without the sdk
constexpr bool sameType(long ours, long sdk)
{
  return ours == sdk;
}
static_assert(sameType(Int16MSB, ASIOSTInt16MSB) && sameType(Int24LSB, ASIOSTInt24LSB) &&
                  sameType(Int32LSB, ASIOSTInt32LSB) && sameType(Float32LSB, ASIOSTFloat32LSB) &&
                  sameType(Float64LSB, ASIOSTFloat64LSB) && sameType(Int32LSB24, ASIOSTInt32LSB24) &&
                  sameType(Int32MSB24, ASIOSTInt32MSB24) && sameType(DSDInt8NER8, ASIOSTDSDInt8NER8),
              "asio_formats.h and the ASIO SDK disagree on the sample types");

namespace
{
std::atomic<void *> ownerWindow{nullptr};

// the one driver the static callbacks reach: asio has one loaded driver per process
std::atomic<Driver *> currentDriver{nullptr};

int64_t nowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::wstring widen(const std::string &text)
{
  if (text.empty()) return {};
  const auto length{
      ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0)};
  std::wstring res(static_cast<size_t>(length), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), res.data(), length);
  return res;
}

// the driver's own strings are in the system's ANSI code page
std::string fromAnsi(const char *text)
{
  if (!text || !*text) return {};
  const auto wideLength{::MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0)};
  if (wideLength <= 1) return {};
  std::wstring wide(static_cast<size_t>(wideLength), L'\0');
  ::MultiByteToWideChar(CP_ACP, 0, text, -1, wide.data(), wideLength);
  const auto length{::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr)};
  std::string res(static_cast<size_t>(length), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, res.data(), length, nullptr, nullptr);
  res.resize(std::strlen(res.c_str()));
  return res;
}

// the callbacks, which carry no context
void onBufferSwitch(long index, ASIOBool)
{
  if (auto *driver{currentDriver.load(std::memory_order_acquire)}) driver->bufferSwitch(index);
}

ASIOTime *onBufferSwitchTimeInfo(ASIOTime *params, long index, ASIOBool directProcess)
{
  onBufferSwitch(index, directProcess);
  return params;
}

void onSampleRateDidChange(ASIOSampleRate rate)
{
  if (auto *driver{currentDriver.load(std::memory_order_acquire)}) driver->rateChanged(rate);
}

long onAsioMessage(long selector, long value, void *, double *)
{
  if (auto *driver{currentDriver.load(std::memory_order_acquire)})
    return driver->message(selector, value);

  // asked before a driver is current, which some do from inside CoCreateInstance or init
  switch (selector)
  {
    case kAsioSelectorSupported:
      return value == kAsioEngineVersion || value == kAsioSupportsTimeInfo ? 1 : 0;
    case kAsioEngineVersion:
      return 2;
    case kAsioSupportsTimeInfo:
      return 1;
    default:
      return 0;
  }
}

// none of them null: a driver that calls one anyway must not take the process down (a
// null bufferSwitchTimeInfo did, with a driver that calls it whatever the host gave)
ASIOCallbacks asioCallbacks{&onBufferSwitch, &onSampleRateDidChange, &onAsioMessage,
                            &onBufferSwitchTimeInfo};
}  // namespace

void setOwnerWindow(void *hwnd)
{
  ownerWindow.store(hwnd);
}

/*
 * The thread a driver lives on.
 */
class DriverThread
{
 public:
  enum class Outcome
  {
    Done,
    Crashed,
    TimedOut,
    Abandoned,  // refused: an earlier call crashed or hung
  };

  DriverThread()
  {
    wake = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE ready{::CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    thread = std::thread([this, ready] { loop(ready); });
    ::WaitForSingleObject(ready, 5000);
    ::CloseHandle(ready);
  }

  ~DriverThread()
  {
    if (dead.load())
    {
      // stuck in the driver, or parked after a crash in it: left as it is
      thread.detach();
      return;
    }
    quit = true;
    ::SetEvent(wake);
    if (thread.joinable()) thread.join();
    ::CloseHandle(wake);
  }

  HWND window() const
  {
    return hidden;
  }

  bool isDead() const
  {
    return dead.load();
  }

  // work on the thread, guarded, waited for up to timeoutMs (0: without a limit). what the
  // work writes must be its own: a call that times out may still return, much later
  Outcome run(std::function<long()> work, uint32_t timeoutMs, bool allMessages, long &result,
              uint32_t &code, const void *&address)
  {
    if (dead.load()) return Outcome::Abandoned;

    auto task{std::make_shared<Task>()};
    task->work = std::move(work);
    task->done = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    {
      std::lock_guard<std::mutex> guard(lock);
      queue.push_back(task);
    }
    ::SetEvent(wake);

    if (!waitFor(task->done, timeoutMs, allMessages))
    {
      dead = true;
      return Outcome::TimedOut;
    }
    result = task->result;
    code = task->code;
    address = task->address;
    return task->crashed ? Outcome::Crashed : Outcome::Done;
  }

  // work on the thread, guarded, without waiting; crashed is told of a fault in it
  void post(std::function<long()> work)
  {
    if (dead.load()) return;
    auto task{std::make_shared<Task>()};
    task->work = std::move(work);
    {
      std::lock_guard<std::mutex> guard(lock);
      queue.push_back(task);
    }
    ::SetEvent(wake);
  }

  // [driver-thread] a fault in posted work, or in a message the driver's own windows got
  std::function<void(uint32_t code, const void *address)> crashedOutside;

 private:
  struct Task
  {
    std::function<long()> work;
    HANDLE done{nullptr};
    long result{0};
    unsigned long code{0};
    const void *address{nullptr};
    int crashed{0};

    ~Task()
    {
      if (done) ::CloseHandle(done);
    }
  };

  static long runTask(void *context)
  {
    return static_cast<Task *>(context)->work();
  }

  struct Dispatch
  {
    MSG *message;
  };
  static long dispatch(void *context)
  {
    auto *msg{static_cast<Dispatch *>(context)->message};
    ::TranslateMessage(msg);
    return static_cast<long>(::DispatchMessageW(msg));
  }

  // the waiting thread handles the messages sent to its windows, which a driver may send
  // from init or its control panel; with allMessages it dispatches everything, for a modal
  // panel owned by its window
  static bool waitFor(HANDLE done, uint32_t timeoutMs, bool allMessages)
  {
    const auto deadline{nowMs() + timeoutMs};
    while (true)
    {
      DWORD wait{INFINITE};
      if (timeoutMs > 0)
      {
        const auto left{deadline - nowMs()};
        if (left <= 0) return ::WaitForSingleObject(done, 0) == WAIT_OBJECT_0;
        wait = static_cast<DWORD>(left);
      }
      const auto res{::MsgWaitForMultipleObjectsEx(
          1, &done, wait, allMessages ? QS_ALLINPUT : QS_SENDMESSAGE, MWMO_INPUTAVAILABLE)};
      if (res == WAIT_OBJECT_0) return true;
      if (res == WAIT_OBJECT_0 + 1)
      {
        MSG msg;
        if (allMessages)
        {
          while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
          {
            if (msg.message == WM_QUIT)
            {
              // for the loop outside, once this is done
              ::PostQuitMessage(static_cast<int>(msg.wParam));
              break;
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
          }
        }
        else
        {
          // delivers the sent messages, and nothing posted
          ::PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        continue;
      }
      if (res == WAIT_TIMEOUT) return ::WaitForSingleObject(done, 0) == WAIT_OBJECT_0;
      return false;
    }
  }

  void park()
  {
    // after a fault in the driver: this thread is never used again, and does not end,
    // since ending it would uninitialise COM with the driver's objects in it
    while (true) ::Sleep(INFINITE);
  }

  void loop(HANDLE ready)
  {
    ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // the owner of a driver's windows when the standalone has given none (setOwnerWindow)
    hidden = ::CreateWindowExW(0, L"STATIC", L"ASIO driver", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                               ::GetModuleHandleW(nullptr), nullptr);
    ::SetEvent(ready);

    while (true)
    {
      ::MsgWaitForMultipleObjectsEx(1, &wake, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

      while (true)
      {
        std::shared_ptr<Task> task;
        {
          std::lock_guard<std::mutex> guard(lock);
          if (queue.empty()) break;
          task = queue.front();
          queue.pop_front();
        }
        void *address{nullptr};
        task->result = guardedCall(&runTask, task.get(), &task->code, &address, &task->crashed);
        task->address = address;
        if (task->crashed)
        {
          dead = true;
          if (task->done)
            ::SetEvent(task->done);
          else if (crashedOutside)
            crashedOutside(static_cast<uint32_t>(task->code), task->address);
          park();
        }
        if (task->done) ::SetEvent(task->done);
      }

      // the driver's own windows, a hidden one of its own above all, get their messages here
      MSG msg;
      while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
      {
        Dispatch context{&msg};
        unsigned long code{0};
        void *address{nullptr};
        int crashed{0};
        guardedCall(&dispatch, &context, &code, &address, &crashed);
        if (crashed)
        {
          dead = true;
          if (crashedOutside) crashedOutside(static_cast<uint32_t>(code), address);
          park();
        }
      }

      if (quit.load())
      {
        std::lock_guard<std::mutex> guard(lock);
        if (queue.empty()) break;
      }
    }

    if (hidden) ::DestroyWindow(hidden);
    ::CoUninitialize();
  }

  std::thread thread;
  HANDLE wake{nullptr};
  HWND hidden{nullptr};
  std::mutex lock;
  std::deque<std::shared_ptr<Task>> queue;
  std::atomic<bool> quit{false}, dead{false};
};

/*
 * The stream's buffers: the driver's, and the float ones the callback gets.
 */
struct Driver::Stream
{
  std::vector<ASIOBufferInfo> buffers;  // the inputs first, then the outputs
  std::vector<long> types;
  uint32_t inputs{0}, outputs{0};
  uint32_t frames{0};
  bool outputReady{false};
  std::vector<std::vector<float>> scratch;
  std::vector<const float *> inputPointers;
  std::vector<float *> outputPointers;
};

Driver::Driver(DriverIdentity identity) : id(std::move(identity))
{
}

Driver::~Driver()
{
  release();
}

void Driver::discard(std::unique_ptr<Driver> driver)
{
  if (!driver) return;
  if (driver->abandoned())
  {
    // its threads may still call back into it, and its thread may still return
    (void)driver.release();
    return;
  }
  driver->release();
}

bool Driver::abandoned() const
{
  return thread && thread->isDead();
}

namespace
{
// the driver's own words on what failed just now: copied in the call that failed, as what it
// gives later may be gone (one whose device was unplugged gave freed memory) [driver-thread]
std::string errorMessageOf(IASIO *driver)
{
  char buffer[128]{};
  driver->getErrorMessage(buffer);
  buffer[sizeof(buffer) - 1] = '\0';
  return plausibleMessage(buffer) ? fromAnsi(buffer) : std::string{};
}
}  // namespace

std::string Driver::driverError(const std::string &what, long result, const std::string &message)
{
  std::string text{"The ASIO driver " + id.name + " " + what};
  // without its full stop, which the callers add where a sentence ends
  auto words{message};
  while (!words.empty() && (words.back() == '.' || words.back() == ' ')) words.pop_back();
  if (!words.empty()) text += ": " + words;
  if (result != 0 && result != ASE_OK)
  {
    char code[32];
    std::snprintf(code, sizeof(code), " (error %ld)", result);
    text += code;
  }
  return text;
}

void Driver::abandon(Operation operation, const std::string &kind, uint32_t code, const void *address,
                     std::string &error)
{
  // no callback reaches it any more, and nothing calls it
  Driver *self{this};
  currentDriver.compare_exchange_strong(self, nullptr);
  running = false;
  prepared = false;
  callback = nullptr;

  const auto module{address ? moduleOf(address) : std::string{}};
  if (kind == "crash")
  {
    error = "The ASIO driver " + id.name + " crashed in " + operationName(operation) + " (" +
            exceptionName(code) + (module.empty() ? "" : " in " + module) +
            "). It is no longer used; restart before using ASIO again.";
  }
  else
  {
    error = "The ASIO driver " + id.name + " stopped responding in " + operationName(operation) +
            ". It is no longer used; restart before using ASIO again.";
  }
  LOGINFO("[ERROR] {}", error);
  guard().caught(operation, id, kind, code, module, error);
}

bool Driver::call(Operation operation, uint32_t timeoutMs, const std::function<long(IASIO *)> &work,
                  long &result, std::string &error, bool allMessages)
{
  if (!thread)
  {
    thread = std::make_unique<DriverThread>();
    thread->crashedOutside = [this](uint32_t code, const void *address)
    {
      std::string ignored;
      abandon(running.load() ? Operation::Streaming : Operation::None, "crash", code, address, ignored);
      if (onEvent) onEvent(DriverEvent::Abandoned, 0);
    };
  }
  if (thread->isDead())
  {
    error = "The ASIO driver " + id.name + " is no longer used; restart before using ASIO again.";
    return false;
  }

  // the journal names the driver and the call if the process ends inside it. a query is
  // journaled as the operation it is part of
  const bool journaled{operation != Operation::None};
  if (journaled) guard().begin(operation, id);

  auto *driver{iasio};
  uint32_t code{0};
  const void *address{nullptr};
  const auto outcome{thread->run([work, driver]() { return work(driver); }, timeoutMs, allMessages,
                                 result, code, address)};

  switch (outcome)
  {
    case DriverThread::Outcome::Done:
      if (journaled) guard().end();
      if (running.load()) guard().streaming(id);
      return true;
    case DriverThread::Outcome::Crashed:
      abandon(operation, "crash", code, address, error);
      return false;
    case DriverThread::Outcome::TimedOut:
      abandon(operation, "hang", 0, nullptr, error);
      return false;
    default:
      error = "The ASIO driver " + id.name + " is no longer used; restart before using ASIO again.";
      return false;
  }
}

bool Driver::load(std::string &error)
{
  if (iasio) return true;

  CLSID clsid{};
  if (FAILED(::CLSIDFromString(widen(id.clsid).c_str(), &clsid)))
  {
    error = "The ASIO driver " + id.name + " has no valid CLSID in the registry";
    return false;
  }

  // the sdk passes the CLSID as the interface id too, and drivers expect that
  auto created{std::make_shared<IASIO *>(nullptr)};
  long hr{0};
  if (!call(
          Operation::Load, loadTimeoutMs,
          [clsid, created](IASIO *) -> long
          {
            return static_cast<long>(::CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, clsid,
                                                        reinterpret_cast<void **>(created.get())));
          },
          hr, error))
    return false;

  if (FAILED(hr) || !*created)
  {
    char code[16];
    std::snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(hr));
    error = "The ASIO driver " + id.name + " could not be loaded (" + code + ")";
    return false;
  }
  iasio = *created;
  currentDriver.store(this, std::memory_order_release);

  // its windows' owner: the standalone's main window, else this driver thread's own
  auto *owner{ownerWindow.load()};
  if (!owner) owner = thread->window();
  long ok{0};
  auto message{std::make_shared<std::string>()};
  if (!call(
          Operation::Init, loadTimeoutMs,
          [owner, message](IASIO *driver) -> long
          {
            const auto result{driver->init(owner)};
            if (result != ASIOTrue) *message = errorMessageOf(driver);
            return result;
          },
          ok, error))
    return false;

  if (ok != ASIOTrue)
  {
    // some drivers say why; it may be another application holding it, which the codes
    // the drivers give do not tell apart (unverified)
    error = driverError("did not start", 0, *message) + ". It may be in use by another application.";
    release();
    return false;
  }
  initialised = true;
  return true;
}

bool Driver::describe(Description &description, std::string &error)
{
  if (!iasio && !load(error)) return false;

  struct Found
  {
    long inputs{0}, outputs{0};
    std::vector<std::string> inputNames, outputNames;
    std::vector<long> inputTypes, outputTypes;
    long minimum{0}, maximum{0}, preferred{0}, granularity{0};
    double rate{0};
    std::vector<uint32_t> rates;
    std::string name;
    std::string message;  // the driver's words where getChannels failed
    long version{0};
    long result{ASE_OK};
  };
  auto found{std::make_shared<Found>()};
  const auto standard{standardSampleRates()};

  long result{0};
  if (!call(
          Operation::Describe, callTimeoutMs,
          [found, standard](IASIO *driver) -> long
          {
            auto &f{*found};
            f.result = driver->getChannels(&f.inputs, &f.outputs);
            if (f.result != ASE_OK)
            {
              f.message = errorMessageOf(driver);
              return f.result;
            }
            for (int input = 1; input >= 0; --input)
            {
              const auto count{input ? f.inputs : f.outputs};
              for (long ch = 0; ch < count; ++ch)
              {
                ASIOChannelInfo info{};
                info.channel = ch;
                info.isInput = input ? ASIOTrue : ASIOFalse;
                std::string name;
                long type{-1};
                if (driver->getChannelInfo(&info) == ASE_OK)
                {
                  info.name[sizeof(info.name) - 1] = '\0';
                  name = fromAnsi(info.name);
                  type = info.type;
                }
                (input ? f.inputNames : f.outputNames).push_back(name);
                (input ? f.inputTypes : f.outputTypes).push_back(type);
              }
            }
            driver->getBufferSize(&f.minimum, &f.maximum, &f.preferred, &f.granularity);
            driver->getSampleRate(&f.rate);
            for (auto rate : standard)
            {
              if (driver->canSampleRate(static_cast<ASIOSampleRate>(rate)) == ASE_OK)
                f.rates.push_back(rate);
            }
            char name[64]{};
            driver->getDriverName(name);
            name[sizeof(name) - 1] = '\0';
            f.name = fromAnsi(name);
            f.version = driver->getDriverVersion();
            return ASE_OK;
          },
          result, error))
    return false;

  if (found->result != ASE_OK)
  {
    error = driverError("reports no channels", found->result, found->message) +
            (found->result == ASE_NotPresent ? ". Is its device connected?" : "");
    return false;
  }
  if (found->inputs <= 0 && found->outputs <= 0)
  {
    // a driver loaded while its device is unplugged may report none
    error = "The ASIO driver " + id.name + " reports no channels. Is its device connected?";
    return false;
  }

  auto &device{description.device};
  device.inputChannels = static_cast<uint32_t>(std::max<long>(found->inputs, 0));
  device.outputChannels = static_cast<uint32_t>(std::max<long>(found->outputs, 0));
  device.inputChannelNames = found->inputNames;
  device.outputChannelNames = found->outputNames;
  device.currentSampleRate = static_cast<uint32_t>(found->rate + 0.5);
  device.sampleRates = found->rates;
  if (device.currentSampleRate > 0 && std::find(device.sampleRates.begin(), device.sampleRates.end(),
                                                device.currentSampleRate) == device.sampleRates.end())
  {
    device.sampleRates.push_back(device.currentSampleRate);
    std::sort(device.sampleRates.begin(), device.sampleRates.end());
  }
  // a driver that takes no rate but its own is clocked from elsewhere, or fixed
  device.sampleRateSettable = device.sampleRates.size() > 1;
  device.minBufferFrames = static_cast<uint32_t>(std::max<long>(found->minimum, 0));
  device.maxBufferFrames = static_cast<uint32_t>(std::max<long>(found->maximum, 0));
  device.isInterface = true;
  device.described = true;

  description.preferredBuffer = found->preferred;
  description.granularity = found->granularity;
  description.sampleType = !found->outputTypes.empty()  ? found->outputTypes.front()
                           : !found->inputTypes.empty() ? found->inputTypes.front()
                                                        : -1;
  description.driverName = found->name;
  description.driverVersion = found->version;

  if (isDsd(description.sampleType))
  {
    error = "The ASIO driver " + id.name + " is set to DSD (" + sampleTypeName(description.sampleType) +
            "), which the standalone does not play. Set it to PCM in its control panel.";
    return false;
  }
  if (bytesPerSample(description.sampleType) == 0 && (device.inputChannels || device.outputChannels))
  {
    error = "The ASIO driver " + id.name + " uses a sample format the standalone does not know (" +
            std::to_string(description.sampleType) + ")";
    return false;
  }
  return true;
}

bool Driver::prepare(const PrepareRequest &request, Prepared &result, std::string &error)
{
  if (!iasio && !load(error)) return false;
  stop();

  // the rate: set only where it differs, and kept where the driver will not have it
  auto rate{std::make_shared<double>(0)};
  long status{0};
  if (!call(
          Operation::SetSampleRate, callTimeoutMs,
          [rate](IASIO *driver) -> long { return driver->getSampleRate(rate.get()); }, status, error))
    return false;
  result.rateSettable = true;
  if (request.sampleRate > 0 && !request.keepDriverRate &&
      static_cast<uint32_t>(*rate + 0.5) != request.sampleRate)
  {
    const auto wanted{static_cast<ASIOSampleRate>(request.sampleRate)};
    // a driver clocked from elsewhere refuses the rate, and the stream runs at the one it
    // has; whether getClockSources() would tell that earlier is not checked (unverified)
    if (!call(
            Operation::SetSampleRate, callTimeoutMs,
            [wanted, rate](IASIO *driver) -> long
            {
              if (driver->canSampleRate(wanted) != ASE_OK) return ASE_NoClock;
              const auto res{driver->setSampleRate(wanted)};
              driver->getSampleRate(rate.get());
              return res;
            },
            status, error))
      return false;
    if (status != ASE_OK)
    {
      result.rateSettable = false;
    }
    else if (static_cast<uint32_t>(*rate + 0.5) == request.sampleRate)
    {
      // some drivers go on giving the old rate's buffer size, and take it in createBuffers,
      // until they are loaded again: released and loaded once more. some keep the rate then;
      // others are back on their own, and are set again, without another reload
      result.rateChanged = true;
      if (!reload(error)) return false;
      if (!call(
              Operation::SetSampleRate, callTimeoutMs,
              [wanted, rate](IASIO *driver) -> long
              {
                driver->getSampleRate(rate.get());
                if (static_cast<uint32_t>(*rate + 0.5) == static_cast<uint32_t>(wanted)) return ASE_OK;
                const auto res{driver->setSampleRate(wanted)};
                driver->getSampleRate(rate.get());
                return res;
              },
              status, error))
        return false;
      if (status != ASE_OK) result.rateSettable = false;
    }
  }
  result.sampleRate = static_cast<uint32_t>(*rate + 0.5);

  // the buffer size the driver takes
  struct Sizes
  {
    long minimum{0}, maximum{0}, preferred{0}, granularity{0};
  };
  auto sizes{std::make_shared<Sizes>()};
  auto message{std::make_shared<std::string>()};
  if (!call(
          Operation::CreateBuffers, callTimeoutMs,
          [sizes, message](IASIO *driver) -> long
          {
            const auto result{driver->getBufferSize(&sizes->minimum, &sizes->maximum, &sizes->preferred,
                                                    &sizes->granularity)};
            if (result != ASE_OK) *message = errorMessageOf(driver);
            return result;
          },
          status, error))
    return false;
  auto frames{bufferSizeAfterReset(sizes->minimum, sizes->maximum, sizes->preferred, sizes->granularity,
                                   request.bufferFrames, request.preferredAtOpen)};
  result.preferredBuffer = sizes->preferred;
  if (frames == 0)
  {
    error = driverError("reports no buffer size", status, *message);
    return false;
  }

  // the opened channels' formats
  auto next{std::make_unique<Stream>()};
  next->inputs = request.inputCount;
  next->outputs = request.outputCount;
  next->frames = frames;
  auto types{std::make_shared<std::vector<long>>()};
  const auto inFirst{request.inputFirst}, inCount{request.inputCount};
  const auto outFirst{request.outputFirst}, outCount{request.outputCount};
  if (!call(
          Operation::CreateBuffers, callTimeoutMs,
          [types, inFirst, inCount, outFirst, outCount](IASIO *driver) -> long
          {
            for (uint32_t i = 0; i < inCount + outCount; ++i)
            {
              ASIOChannelInfo info{};
              const bool input{i < inCount};
              info.channel = static_cast<long>(input ? inFirst + i : outFirst + i - inCount);
              info.isInput = input ? ASIOTrue : ASIOFalse;
              types->push_back(driver->getChannelInfo(&info) == ASE_OK ? info.type : -1);
            }
            return ASE_OK;
          },
          status, error))
    return false;
  next->types = *types;
  for (auto type : next->types)
  {
    if (isDsd(type) || bytesPerSample(type) == 0)
    {
      error = "The ASIO driver " + id.name + " uses a sample format the standalone does not play (" +
              sampleTypeName(type) + ")";
      return false;
    }
  }

  // the buffers
  auto infos{std::make_shared<std::vector<ASIOBufferInfo>>(inCount + outCount)};
  for (uint32_t i = 0; i < inCount + outCount; ++i)
  {
    const bool input{i < inCount};
    (*infos)[i].isInput = input ? ASIOTrue : ASIOFalse;
    (*infos)[i].channelNum = static_cast<long>(input ? inFirst + i : outFirst + i - inCount);
  }
  auto createBuffers = [&](uint32_t bufferFrames) -> bool
  {
    const auto size{static_cast<long>(bufferFrames)};
    return call(
        Operation::CreateBuffers, callTimeoutMs,
        [infos, size, message](IASIO *driver) -> long
        {
          const auto result{driver->createBuffers(infos->data(), static_cast<long>(infos->size()), size,
                                                  &asioCallbacks)};
          if (result != ASE_OK) *message = errorMessageOf(driver);
          return result;
        },
        status, error);
  };
  if (!createBuffers(frames)) return false;
  // a range with granularity 0, which the SDK leaves open, is taken for any size in it (as
  // RtAudio does); a driver that meant its preferred size only gets that instead
  if (status != ASE_OK && sizes->granularity == 0 && sizes->preferred > 0 &&
      frames != static_cast<uint32_t>(sizes->preferred))
  {
    frames = static_cast<uint32_t>(sizes->preferred);
    next->frames = frames;
    message->clear();
    if (!createBuffers(frames)) return false;
  }
  if (status != ASE_OK)
  {
    error = driverError("could not prepare its buffers", status, *message) +
            ". It may be in use by another application.";
    return false;
  }
  next->buffers = *infos;

  // what the callback works in
  next->scratch.assign(inCount + outCount, std::vector<float>(frames, 0.f));
  for (uint32_t i = 0; i < inCount; ++i) next->inputPointers.push_back(next->scratch[i].data());
  for (uint32_t i = 0; i < outCount; ++i)
    next->outputPointers.push_back(next->scratch[inCount + i].data());

  // outputReady() is a promise the driver may use to cut its latency; only where it says
  // it has it
  auto ready{std::make_shared<long>(0)};
  if (!call(
          Operation::CreateBuffers, callTimeoutMs,
          [ready](IASIO *driver) -> long { return *ready = driver->outputReady(); }, status, error))
    return false;
  next->outputReady = *ready == ASE_OK;

  stream = std::move(next);
  streamRate = result.sampleRate;
  prepared = true;

  result.bufferFrames = frames;
  refreshLatencies();
  result.inputLatency = latencyIn.load();
  result.outputLatency = latencyOut.load();
  result.latenciesKnown = latencyKnown.load();
  return !abandoned();
}

void Driver::refreshLatencies()
{
  latencyIn = 0;
  latencyOut = 0;
  latencyKnown = false;
  if (!stream) return;
  struct Latencies
  {
    long in{0}, out{0};
  };
  auto latencies{std::make_shared<Latencies>()};
  long status{0};
  std::string error;
  if (!call(
          Operation::None, callTimeoutMs, [latencies](IASIO *driver) -> long
          { return driver->getLatencies(&latencies->in, &latencies->out); }, status, error) ||
      status != ASE_OK)
    return;

  // asio's figures have the buffer in them, which the stream's latencies leave out
  const auto frames{static_cast<long>(stream->frames)};
  latencyIn = static_cast<uint32_t>(std::max<long>(latencies->in - frames, 0));
  latencyOut = static_cast<uint32_t>(std::max<long>(latencies->out - frames, 0));
  latencyKnown = true;
}

bool Driver::start(AudioStreamCallback *cb, std::string &error)
{
  if (!prepared.load() || !stream)
  {
    error = "The ASIO driver " + id.name + " has no stream prepared";
    return false;
  }
  callback = cb;
  callbackCount = 0;
  lastCallback = nowMs();

  long status{0};
  auto message{std::make_shared<std::string>()};
  if (!call(
          Operation::Start, callTimeoutMs,
          [message](IASIO *driver) -> long
          {
            const auto result{driver->start()};
            if (result != ASE_OK) *message = errorMessageOf(driver);
            return result;
          },
          status, error))
    return false;
  if (status != ASE_OK)
  {
    callback = nullptr;
    error = driverError("did not start", status, *message);
    return false;
  }
  running = true;
  guard().streaming(id);
  return true;
}

void Driver::stop()
{
  if (!iasio || abandoned()) return;
  callback = nullptr;

  long status{0};
  std::string error;
  if (running.exchange(false))
  {
    if (!call(
            Operation::Stop, teardownTimeoutMs, [](IASIO *driver) -> long { return driver->stop(); },
            status, error))
      return;
  }
  if (prepared.exchange(false))
  {
    if (!call(
            Operation::DisposeBuffers, teardownTimeoutMs,
            [](IASIO *driver) -> long { return driver->disposeBuffers(); }, status, error))
      return;
  }
  guard().end();
}

bool Driver::reload(std::string &error)
{
  release();
  if (iasio)
  {
    error = "The ASIO driver " + id.name + " is no longer used; restart before using ASIO again.";
    return false;
  }
  return load(error);
}

void Driver::release()
{
  if (!iasio || abandoned()) return;
  stop();
  if (abandoned()) return;

  auto *driver{iasio};
  long status{0};
  std::string error;
  if (!call(
          Operation::Release, teardownTimeoutMs,
          [](IASIO *d) -> long { return static_cast<long>(d->Release()); }, status, error))
    return;
  (void)driver;
  iasio = nullptr;
  initialised = false;
  stream.reset();
  Driver *self{this};
  currentDriver.compare_exchange_strong(self, nullptr);
  thread.reset();
}

bool Driver::showControlPanel(std::string &error)
{
  if (!iasio && !load(error)) return false;

  // modal in many drivers, and owned by the standalone's window: waited for without a
  // limit, every message handled meanwhile
  panelOpen = true;
  long status{0};
  const auto ok{call(
      Operation::ControlPanel, 0, [](IASIO *driver) -> long { return driver->controlPanel(); }, status,
      error, true)};
  panelOpen = false;
  if (!ok) return false;
  if (status != ASE_OK)
  {
    error = "The ASIO driver " + id.name + " has no control panel";
    return false;
  }
  return true;
}

void Driver::bufferSwitch(long index)
{
  // [driver's thread] nothing but the conversion, the plugin and outputReady
  auto *s{stream.get()};
  if (!prepared.load(std::memory_order_acquire) || !s || index < 0 || index > 1) return;

  const auto frames{s->frames};
  for (uint32_t i = 0; i < s->inputs; ++i)
    toFloat(s->types[i], s->buffers[i].buffers[index], s->scratch[i].data(), frames);

  auto *cb{callback.load(std::memory_order_acquire)};
  if (cb)
  {
    cb->process(s->inputs ? s->inputPointers.data() : nullptr, s->inputs,
                s->outputs ? s->outputPointers.data() : nullptr, s->outputs, frames);
  }
  else
  {
    for (uint32_t i = 0; i < s->outputs; ++i)
      std::fill(s->scratch[s->inputs + i].begin(), s->scratch[s->inputs + i].end(), 0.f);
  }

  for (uint32_t i = 0; i < s->outputs; ++i)
  {
    const auto ch{s->inputs + i};
    fromFloat(s->types[ch], s->scratch[ch].data(), s->buffers[ch].buffers[index], frames);
  }

  if (s->outputReady && iasio) iasio->outputReady();

  callbackCount.fetch_add(1, std::memory_order_relaxed);
  lastCallback.store(nowMs(), std::memory_order_relaxed);
}

void Driver::rateChanged(double rate)
{
  const auto now{static_cast<uint32_t>(rate + 0.5)};
  if (now == 0)
  {
    if (onEvent) onEvent(DriverEvent::ClockLost, 0);
    return;
  }
  // some drivers report the rate they were set to, which is no change
  if (now != streamRate.load() && onEvent) onEvent(DriverEvent::RateChanged, now);
}

long Driver::message(long selector, long value)
{
  switch (selector)
  {
    case kAsioSelectorSupported:
      return value == kAsioEngineVersion || value == kAsioResetRequest || value == kAsioResyncRequest ||
                     value == kAsioLatenciesChanged || value == kAsioSupportsTimeInfo ||
                     value == kAsioOverload
                 ? 1
                 : 0;
    case kAsioEngineVersion:
      return 2;
    case kAsioSupportsTimeInfo:
      return 1;
    case kAsioSupportsTimeCode:
      return 0;
    case kAsioResetRequest:
    case kAsioResyncRequest:
      // passed on, and acted on later on the main thread: this may run inside a driver call
      if (onEvent) onEvent(DriverEvent::ResetRequested, 0);
      return 1;
    case kAsioBufferSizeChange:
      // the sdk has hosts answer 0 here, and drivers then ask for a reset instead
      return 0;
    case kAsioLatenciesChanged:
      // read again on the driver's thread, once this call is done
      if (thread)
      {
        thread->post(
            [this]() -> long
            {
              struct Latencies
              {
                long in{0}, out{0};
              } latencies;
              if (iasio && stream && iasio->getLatencies(&latencies.in, &latencies.out) == ASE_OK)
              {
                const auto frames{static_cast<long>(stream->frames)};
                latencyIn = static_cast<uint32_t>(std::max<long>(latencies.in - frames, 0));
                latencyOut = static_cast<uint32_t>(std::max<long>(latencies.out - frames, 0));
                latencyKnown = true;
              }
              return 0;
            });
      }
      if (onEvent) onEvent(DriverEvent::LatenciesChanged, 0);
      return 1;
    case kAsioOverload:
      overloads.fetch_add(1, std::memory_order_relaxed);
      return 1;
    default:
      return 0;
  }
}
}  // namespace freeaudio::clap_wrapper::standalone::asio
