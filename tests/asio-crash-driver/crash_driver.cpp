/*
 * An ASIO driver that fails on purpose, to check what the standalone's ASIO backend makes of
 * it. Otherwise a plain driver: 2 inputs and 2 outputs of Int32LSB silence, 44.1 and 48 kHz,
 * buffers of 32 to 1024 frames in powers of two, called back from a thread of its own by a
 * multimedia timer's period.
 *
 * HKCU\Software\clap-wrapper\AsioCrashDriver, read at init:
 *   FailMode (DWORD)
 *     0  none
 *     1  access violation in init
 *     2  access violation in createBuffers
 *     3  hang in init
 *     4  hang in stop
 *     5  access violation on its own thread after AfterCallbacks callbacks
 *     6  calls bufferSwitchTimeInfo even when the host gave none (a NULL one)
 *     7  a storm of kAsioResetRequest from its own thread
 *     8  abort() in start
 *     9  stack overflow in createBuffers
 *    10  a heap block's header written over in start, which shows when the block is freed
 *        on its own thread after AfterCallbacks callbacks
 *    11  stops calling back after AfterCallbacks callbacks
 *    12  never calls back at all
 *   AfterCallbacks (DWORD): for modes 5, 7, 10 and 11; 100 if not set
 *
 * For a test machine only. Built against the ASIO SDK's driver base (combase, dllentry),
 * which stays in the SDK; it registers itself for the current user (see DllRegisterServer).
 */

#include <windows.h>
#include <mmsystem.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "asiosys.h"
#include "combase.h"
#include "iasiodrv.h"

namespace
{
// {9C1E1A4E-6C1B-4C0A-9B7A-0C1A5E2D0F11}
const CLSID crashDriverClsid{
    0x9c1e1a4e, 0x6c1b, 0x4c0a, {0x9b, 0x7a, 0x0c, 0x1a, 0x5e, 0x2d, 0x0f, 0x11}};

enum FailMode : DWORD
{
  None = 0,
  CrashInInit,
  CrashInCreateBuffers,
  HangInInit,
  HangInStop,
  CrashOnOwnThread,
  NullTimeInfo,
  ResetStorm,
  AbortInStart,
  StackOverflow,
  HeapOverwrite,
  GoQuiet,
  NeverCallBack,
};

DWORD readValue(const wchar_t *name, DWORD fallback)
{
  DWORD value{fallback}, size{sizeof(value)};
  if (::RegGetValueW(HKEY_CURRENT_USER, L"Software\\clap-wrapper\\AsioCrashDriver", name,
                     RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
    return fallback;
  return value;
}

void crash()
{
  volatile int *nowhere{nullptr};
  *nowhere = 42;
}

void hang()
{
  while (true) ::Sleep(1000);
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4717)  // recursive on all paths, which is the point
#endif
int overflow(int depth)
{
  volatile char pad[4096];
  pad[0] = static_cast<char>(depth);
  return overflow(depth + 1) + pad[0];
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif
}  // namespace

class CrashDriver : public IASIO, public CUnknown
{
 public:
  CrashDriver(LPUNKNOWN outer, HRESULT *result)
    : CUnknown(TEXT("ClapWrapperAsioCrashDriver"), outer, result)
  {
  }
  ~CrashDriver()
  {
    stopThread();
    disposeBuffers();
  }

  DECLARE_IUNKNOWN

  static CUnknown *CreateInstance(LPUNKNOWN outer, HRESULT *result)
  {
    return static_cast<CUnknown *>(new CrashDriver(outer, result));
  }

  STDMETHODIMP NonDelegatingQueryInterface(REFIID riid, void **object) override
  {
    if (riid == crashDriverClsid) return GetInterface(this, object);
    return CUnknown::NonDelegatingQueryInterface(riid, object);
  }

  ASIOBool init(void *) override
  {
    mode = readValue(L"FailMode", None);
    after = readValue(L"AfterCallbacks", 100);
    if (mode == CrashInInit) crash();
    if (mode == HangInInit) hang();
    return ASIOTrue;
  }

  void getDriverName(char *name) override
  {
    std::strcpy(name, "Crash Test");
  }
  long getDriverVersion() override
  {
    return 1;
  }
  void getErrorMessage(char *text) override
  {
    std::strcpy(text, "the crash test driver has no error");
  }

  ASIOError start() override
  {
    if (!callbacks) return ASE_InvalidMode;
    if (mode == AbortInStart) std::abort();
    if (mode == HeapOverwrite)
    {
      // the header in front of the block, as an overrun from the block before it leaves it:
      // mapped for sure, so nothing faults here, and the heap finds it when the block is freed
      corrupted = static_cast<char *>(std::malloc(64));
      if (corrupted) std::memset(corrupted - 16, 0x5a, 16);
    }
    running = true;
    thread = std::thread([this] { loop(); });
    return ASE_OK;
  }

  ASIOError stop() override
  {
    if (mode == HangInStop) hang();
    stopThread();
    return ASE_OK;
  }

  ASIOError getChannels(long *inputs, long *outputs) override
  {
    *inputs = 2;
    *outputs = 2;
    return ASE_OK;
  }
  ASIOError getLatencies(long *input, long *output) override
  {
    *input = frames + 32;
    *output = frames + 64;
    return ASE_OK;
  }
  ASIOError getBufferSize(long *minimum, long *maximum, long *preferred, long *granularity) override
  {
    *minimum = 32;
    *maximum = 1024;
    *preferred = 256;
    *granularity = -1;
    return ASE_OK;
  }
  ASIOError canSampleRate(ASIOSampleRate value) override
  {
    return value == 44100.0 || value == 48000.0 ? ASE_OK : ASE_NoClock;
  }
  ASIOError getSampleRate(ASIOSampleRate *value) override
  {
    *value = rate;
    return ASE_OK;
  }
  ASIOError setSampleRate(ASIOSampleRate value) override
  {
    if (canSampleRate(value) != ASE_OK) return ASE_NoClock;
    rate = value;
    return ASE_OK;
  }
  ASIOError getClockSources(ASIOClockSource *clocks, long *count) override
  {
    std::memset(clocks, 0, sizeof(*clocks));
    clocks->isCurrentSource = ASIOTrue;
    std::strcpy(clocks->name, "Internal");
    *count = 1;
    return ASE_OK;
  }
  ASIOError setClockSource(long) override
  {
    return ASE_OK;
  }
  ASIOError getSamplePosition(ASIOSamples *position, ASIOTimeStamp *stamp) override
  {
    position->hi = 0;
    position->lo = static_cast<unsigned long>(samples);
    stamp->hi = 0;
    stamp->lo = ::timeGetTime() * 1000000u;
    return ASE_OK;
  }
  ASIOError getChannelInfo(ASIOChannelInfo *info) override
  {
    if (info->channel < 0 || info->channel > 1) return ASE_InvalidParameter;
    info->type = ASIOSTInt32LSB;
    info->channelGroup = 0;
    info->isActive = ASIOFalse;
    std::strcpy(info->name,
                info->isInput ? (info->channel ? "In R" : "In L") : (info->channel ? "Out R" : "Out L"));
    return ASE_OK;
  }

  ASIOError createBuffers(ASIOBufferInfo *infos, long count, long size, ASIOCallbacks *host) override
  {
    if (mode == CrashInCreateBuffers) crash();
    if (mode == StackOverflow) overflow(0);
    disposeBuffers();
    frames = size;
    for (long i = 0; i < count; ++i)
    {
      for (int half = 0; half < 2; ++half)
        infos[i].buffers[half] = std::calloc(static_cast<size_t>(size), sizeof(int32_t));
      buffers[i] = infos[i];
    }
    bufferCount = count;
    callbacks = host;
    // asked as the sdk's host would
    timeInfo = host->asioMessage &&
               host->asioMessage(kAsioSelectorSupported, kAsioSupportsTimeInfo, nullptr, nullptr) == 1 &&
               host->asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr) == 1;
    return ASE_OK;
  }

  ASIOError disposeBuffers() override
  {
    stopThread();
    for (long i = 0; i < bufferCount; ++i)
    {
      std::free(buffers[i].buffers[0]);
      std::free(buffers[i].buffers[1]);
    }
    bufferCount = 0;
    callbacks = nullptr;
    return ASE_OK;
  }

  ASIOError controlPanel() override
  {
    ::MessageBoxW(nullptr, L"Nothing to set.", L"Crash Test", MB_OK);
    return ASE_OK;
  }
  ASIOError future(long, void *) override
  {
    return ASE_InvalidParameter;
  }
  ASIOError outputReady() override
  {
    return ASE_NotPresent;
  }

 private:
  void loop()
  {
    ::timeBeginPeriod(1);
    uint64_t count{0};
    long index{0};
    while (running)
    {
      ::Sleep(static_cast<DWORD>(1000.0 * frames / rate));
      if (mode == NeverCallBack) continue;
      if (mode == GoQuiet && count >= after) continue;
      if (mode == CrashOnOwnThread && count >= after) crash();
      if (mode == HeapOverwrite && corrupted && count >= after)
      {
        std::free(corrupted);
        corrupted = nullptr;
      }
      if (mode == ResetStorm && count >= after && callbacks && callbacks->asioMessage)
      {
        for (int i = 0; i < 50; ++i) callbacks->asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
      }

      ASIOTime time{};
      time.timeInfo.sampleRate = rate;
      time.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
      if (mode == NullTimeInfo || timeInfo)
      {
        // a host that gave none hands over a null pointer here, as a real driver did
        callbacks->bufferSwitchTimeInfo(&time, index, ASIOTrue);
      }
      else
      {
        callbacks->bufferSwitch(index, ASIOTrue);
      }
      samples += static_cast<uint64_t>(frames);
      index = 1 - index;
      ++count;
    }
    ::timeEndPeriod(1);
  }

  void stopThread()
  {
    running = false;
    if (thread.joinable() && thread.get_id() != std::this_thread::get_id()) thread.join();
  }

  DWORD mode{None};
  DWORD after{100};
  char *corrupted{nullptr};  // HeapOverwrite: the block whose header was written over
  ASIOSampleRate rate{48000.0};
  long frames{256};
  ASIOBufferInfo buffers[4]{};
  long bufferCount{0};
  ASIOCallbacks *callbacks{nullptr};
  bool timeInfo{false};
  std::atomic<bool> running{false};
  std::thread thread;
  uint64_t samples{0};
};

// the factory the sdk's dllentry.cpp serves
CFactoryTemplate g_Templates[1]{
    {L"ClapWrapperAsioCrashDriver", &crashDriverClsid, CrashDriver::CreateInstance}};
int g_cTemplates{1};

// registered for the current user only, so that regsvr32 needs no administrator rights: the
// class under HKCU\Software\Classes, which HKCR merges in, and the driver under
// HKCU\Software\ASIO, where the standalone lists per-user drivers
namespace
{
const wchar_t *const driverName{L"Clap Wrapper Crash Test"};

std::wstring clsidString()
{
  wchar_t text[64]{};
  ::StringFromGUID2(crashDriverClsid, text, 64);
  return text;
}

bool setString(const std::wstring &path, const wchar_t *name, const std::wstring &value)
{
  HKEY key{nullptr};
  if (::RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS)
    return false;
  const auto status{::RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()),
                                     static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)))};
  ::RegCloseKey(key);
  return status == ERROR_SUCCESS;
}
}  // namespace

HRESULT __stdcall DllRegisterServer()
{
  HMODULE self{nullptr};
  wchar_t dll[MAX_PATH]{};
  if (!::GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(&DllRegisterServer), &self) ||
      !::GetModuleFileNameW(self, dll, MAX_PATH))
    return E_FAIL;

  const auto clsid{clsidString()};
  const std::wstring server{L"Software\\Classes\\CLSID\\" + clsid + L"\\InprocServer32"};
  const std::wstring asio{std::wstring{L"Software\\ASIO\\"} + driverName};
  const bool ok{setString(L"Software\\Classes\\CLSID\\" + clsid, nullptr, driverName) &&
                setString(server, nullptr, dll) && setString(server, L"ThreadingModel", L"Apartment") &&
                setString(asio, L"CLSID", clsid) && setString(asio, L"description", driverName)};
  return ok ? S_OK : E_FAIL;
}

HRESULT __stdcall DllUnregisterServer()
{
  ::RegDeleteTreeW(HKEY_CURRENT_USER, (L"Software\\Classes\\CLSID\\" + clsidString()).c_str());
  ::RegDeleteTreeW(HKEY_CURRENT_USER, (std::wstring{L"Software\\ASIO\\"} + driverName).c_str());
  return S_OK;
}
