#include "asio_probe.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "asio_driver.h"
#include "detail/os/log.h"

namespace freeaudio::clap_wrapper::standalone::asio
{
namespace
{
constexpr DWORD probeTimeoutMs{15000};
constexpr int exitFailed{2};
constexpr int exitHung{3};

std::wstring widen(const std::string &text)
{
  if (text.empty()) return {};
  const auto length{
      ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0)};
  std::wstring res(static_cast<size_t>(length), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), res.data(), length);
  return res;
}

std::string narrow(const std::wstring &text)
{
  if (text.empty()) return {};
  const auto length{::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                          nullptr, 0, nullptr, nullptr)};
  std::string res(static_cast<size_t>(length), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), res.data(), length,
                        nullptr, nullptr);
  return res;
}

// one argument for CreateProcess's command line, quoted as CommandLineToArgvW reads it
std::wstring quoted(const std::wstring &argument)
{
  std::wstring res{L"\""};
  size_t backslashes{0};
  for (auto c : argument)
  {
    if (c == L'\\')
    {
      ++backslashes;
      continue;
    }
    if (c == L'"')
      res.append(backslashes * 2 + 1, L'\\');
    else
      res.append(backslashes, L'\\');
    backslashes = 0;
    res += c;
  }
  res.append(backslashes * 2, L'\\');
  res += L"\"";
  return res;
}

bool isExceptionCode(uint32_t code)
{
  // an NTSTATUS error or warning: what a process that died of an exception exits with
  return (code & 0xC0000000u) == 0xC0000000u || code == 0x80000003u || code == 0xE06D7363u;
}

// waits for the child while the windows of this thread are painted and get what is sent
// to them, so that the standalone does not look hung while a driver is tested. input waits
bool waitForChild(HANDLE process, DWORD timeoutMs)
{
  const auto deadline{::GetTickCount64() + timeoutMs};
  while (true)
  {
    const auto now{::GetTickCount64()};
    if (now >= deadline) return ::WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    const auto res{::MsgWaitForMultipleObjectsEx(1, &process, static_cast<DWORD>(deadline - now),
                                                 QS_SENDMESSAGE | QS_PAINT, MWMO_INPUTAVAILABLE)};
    if (res == WAIT_OBJECT_0) return true;
    if (res != WAIT_OBJECT_0 + 1) return ::WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    MSG msg;
    ::PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    while (::PeekMessageW(&msg, nullptr, WM_PAINT, WM_PAINT, PM_REMOVE)) ::DispatchMessageW(&msg);
  }
}

// counts what the driver delivers, and plays silence
class SilentCallback final : public AudioStreamCallback
{
 public:
  void process(const float *const *, uint32_t, float *const *outputs, uint32_t outputChannels,
               uint32_t frames) override
  {
    for (uint32_t ch = 0; outputs && ch < outputChannels; ++ch)
    {
      for (uint32_t i = 0; i < frames; ++i) outputs[ch][i] = 0.f;
    }
    calls.fetch_add(1);
    lastFrames = frames;
  }
  std::atomic<uint64_t> calls{0};
  std::atomic<uint32_t> lastFrames{0};
};

std::string argument(const std::vector<std::string> &args, const char *name)
{
  for (size_t i = 0; i + 1 < args.size(); ++i)
  {
    if (args[i] == name) return args[i + 1];
  }
  return {};
}
}  // namespace

std::string ProbeResult::summary(const std::string &driverName) const
{
  switch (outcome)
  {
    case Outcome::Passed:
    {
      char text[160];
      std::snprintf(text, sizeof(text), ": %u Hz, %u frames, %llu callbacks in a second", sampleRate,
                    bufferFrames, static_cast<unsigned long long>(callbacks));
      return driverName + " works" + text + ".";
    }
    case Outcome::Failed:
      return error.empty() ? driverName + " could not be tested." : error;
    case Outcome::Crashed:
      return driverName + " crashed while being tested (" + exceptionName(exitCode) +
             (module.empty() ? "" : " in " + module) +
             (operation != Operation::None ? std::string{", in "} + operationName(operation) : "") +
             ").";
    case Outcome::Hung:
      return driverName + " stopped responding while being tested" +
             (operation != Operation::None ? std::string{" (in "} + operationName(operation) + ")"
                                           : "") +
             ".";
    default:
      return driverName + " could not be tested: the test could not be started.";
  }
}

ProbeResult runProbe(const DriverIdentity &driver, uint32_t sampleRate, uint32_t bufferFrames)
{
  ProbeResult res;

  wchar_t exe[MAX_PATH];
  if (!::GetModuleFileNameW(nullptr, exe, MAX_PATH)) return res;
  wchar_t folder[MAX_PATH];
  if (!::GetTempPathW(MAX_PATH, folder)) return res;
  wchar_t out[MAX_PATH];
  ::swprintf(out, MAX_PATH, L"%lsasio-probe-%lu-%llu.json", folder, ::GetCurrentProcessId(),
             static_cast<unsigned long long>(::GetTickCount64()));
  const std::wstring report{out}, fault{report + L".fault"};

  std::wstring command{quoted(exe)};
  command += L" --asio-probe " + quoted(widen(driver.name));
  command += L" --clsid " + quoted(widen(driver.clsid));
  command += L" --dll " + quoted(widen(driver.dll));
  command += L" --rate " + std::to_wstring(sampleRate);
  command += L" --buffer " + std::to_wstring(bufferFrames);
  command += L" --out " + quoted(report);

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!::CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                        &startup, &process))
  {
    LOGINFO("[WARNING] The ASIO driver test could not be started ({})", ::GetLastError());
    return res;
  }
  ::CloseHandle(process.hThread);

  const bool ended{waitForChild(process.hProcess, probeTimeoutMs)};
  DWORD exitCode{0};
  if (!ended)
  {
    ::TerminateProcess(process.hProcess, 1);
    ::WaitForSingleObject(process.hProcess, 2000);
  }
  else
  {
    ::GetExitCodeProcess(process.hProcess, &exitCode);
  }
  ::CloseHandle(process.hProcess);

  const auto json{Json::parse(readFile(narrow(report)))};
  JournalRecord faultRecord;
  mergeFaultText(faultRecord, readFile(narrow(fault)));
  ::DeleteFileW(report.c_str());
  ::DeleteFileW((report + L".tmp").c_str());
  ::DeleteFileW(fault.c_str());

  res.exitCode = exitCode;
  res.operation = operationNamed(json["operation"].asString());
  res.error = json["error"].asString();
  res.module = faultRecord.faultModule;
  res.callbacks = static_cast<uint64_t>(json["callbacks"].asNumber());
  res.sampleRate = static_cast<uint32_t>(json["sampleRate"].asInt());
  res.bufferFrames = static_cast<uint32_t>(json["bufferFrames"].asInt());
  res.inputLatency = static_cast<uint32_t>(json["inputLatency"].asInt());
  res.outputLatency = static_cast<uint32_t>(json["outputLatency"].asInt());
  res.description = json["description"];

  if (!ended || exitCode == exitHung)
    res.outcome = ProbeResult::Outcome::Hung;
  else if (exitCode == 0 && json["ok"].asBool() && !res.description.isNull())
    res.outcome = ProbeResult::Outcome::Passed;
  else if (isExceptionCode(exitCode))
    res.outcome = ProbeResult::Outcome::Crashed;
  else
    res.outcome = ProbeResult::Outcome::Failed;

  LOGINFO("ASIO driver test of '{}': exit code 0x{:08X}, {}", driver.name, exitCode,
          res.summary(driver.name));
  return res;
}

int mainAsioProbe(const std::vector<std::string> &args)
{
  bool asked{false};
  for (const auto &arg : args) asked = asked || arg == "--asio-probe";
  if (!asked) return -1;

  // no error box for the crash this is here to catch: the parent reads the exit code
  ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

  DriverIdentity identity;
  identity.name = argument(args, "--asio-probe");
  identity.clsid = argument(args, "--clsid");
  identity.dll = argument(args, "--dll");
  const auto rate{static_cast<uint32_t>(std::strtoul(argument(args, "--rate").c_str(), nullptr, 10))};
  const auto frames{
      static_cast<uint32_t>(std::strtoul(argument(args, "--buffer").c_str(), nullptr, 10))};
  const auto out{argument(args, "--out")};
  if (identity.name.empty() || identity.clsid.empty() || out.empty()) return exitFailed;

  // the module of a crash on the driver's own threads, for the parent
  installCrashFilter();
  setFaultPaths(widen(out + ".fault"), L"");
  setKnownDriverDlls({widen(identity.dll)});

  auto report{Json::object()};
  report.set("name", identity.name);
  report.set("ok", false);
  // written before each step, so that a crash or a hang leaves the step it happened in
  auto step = [&](Operation operation)
  {
    report.set("operation", operationName(operation));
    writeFileAtomically(out, report.dump());
  };
  // the driver's own thread is stuck or parked: ending the process is all there is left,
  // and it must not wait for that thread or unload the driver's DLL under it
  auto finish = [&](int code) -> int
  {
    writeFileAtomically(out, report.dump());
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
    return code;
  };
  auto failed = [&](const std::string &error, Driver &driver) -> int
  {
    report.set("error", error);
    if (!driver.abandoned()) return finish(exitFailed);
    // a guarded call caught it: the exit code says what, as if it had not been caught
    const auto record{guard().takeFailure()};
    if (record && record->kind == "crash") return finish(static_cast<int>(record->code));
    return finish(exitHung);
  };

  auto driver{std::make_unique<Driver>(identity)};
  std::string error;

  step(Operation::Load);
  if (!driver->load(error)) return failed(error, *driver);

  step(Operation::Describe);
  Description description;
  if (!driver->describe(description, error)) return failed(error, *driver);
  report.set("description", descriptionToJson(description.device, description.preferredBuffer,
                                              description.granularity, description.sampleType));

  // every channel, as a stream on any of them would have them
  step(Operation::CreateBuffers);
  PrepareRequest request;
  request.inputCount = description.device.inputChannels;
  request.outputCount = description.device.outputChannels;
  request.sampleRate = rate;
  request.bufferFrames = frames;
  Prepared prepared;
  if (!driver->prepare(request, prepared, error)) return failed(error, *driver);
  report.set("sampleRate", prepared.sampleRate);
  report.set("bufferFrames", prepared.bufferFrames);
  report.set("inputLatency", prepared.inputLatency);
  report.set("outputLatency", prepared.outputLatency);

  step(Operation::Start);
  SilentCallback callback;
  if (!driver->start(&callback, error)) return failed(error, *driver);
  step(Operation::Streaming);
  std::this_thread::sleep_for(std::chrono::seconds(1));
  report.set("callbacks", callback.calls.load());

  // stop and release report nothing but abandoning the driver
  auto unresponsive = [&](Operation operation)
  {
    return "The ASIO driver " + identity.name + " stopped responding in " + operationName(operation) +
           ".";
  };
  step(Operation::Stop);
  driver->stop();
  if (driver->abandoned()) return failed(unresponsive(Operation::Stop), *driver);
  step(Operation::Release);
  driver->release();
  if (driver->abandoned()) return failed(unresponsive(Operation::Release), *driver);

  if (callback.calls.load() == 0)
  {
    report.set("error", "The ASIO driver " + identity.name +
                            " started but delivered no audio. Is its device connected, and free?");
    return finish(exitFailed);
  }
  if (callback.lastFrames.load() != prepared.bufferFrames)
    report.set("note", "the driver called back with another buffer size than it granted");

  report.set("operation", operationName(Operation::None));
  report.set("ok", true);
  return finish(0);
}
}  // namespace freeaudio::clap_wrapper::standalone::asio
