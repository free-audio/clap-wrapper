#include "asio_guard.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#endif

namespace freeaudio::clap_wrapper::standalone::asio
{
namespace
{
struct OperationName
{
  Operation operation;
  const char *name;
};

const OperationName operationNames[]{
    {Operation::None, "none"},
    {Operation::Load, "load"},
    {Operation::Init, "init"},
    {Operation::Describe, "describe"},
    {Operation::SetSampleRate, "setSampleRate"},
    {Operation::CreateBuffers, "createBuffers"},
    {Operation::Start, "start"},
    {Operation::Stop, "stop"},
    {Operation::DisposeBuffers, "disposeBuffers"},
    {Operation::Release, "release"},
    {Operation::ControlPanel, "controlPanel"},
    {Operation::Streaming, "streaming"},
};

const char *stateName(DriverRecord::State state)
{
  switch (state)
  {
    case DriverRecord::State::Isolated:
      return "isolated";
    case DriverRecord::State::Trusted:
      return "trusted";
    default:
      return "vetted";
  }
}

DriverRecord::State stateNamed(const std::string &name)
{
  if (name == "isolated") return DriverRecord::State::Isolated;
  if (name == "trusted") return DriverRecord::State::Trusted;
  return DriverRecord::State::Vetted;
}

std::string joinPath(const std::string &folder, const char *name)
{
  if (folder.empty()) return {};
  const auto last{folder.back()};
#ifdef _WIN32
  const char *separator{"\\"};
#else
  const char *separator{"/"};
#endif
  return folder + (last == '/' || last == '\\' ? "" : separator) + name;
}

Json stringArray(const std::vector<std::string> &values)
{
  auto res{Json::array()};
  for (const auto &value : values) res.push(value);
  return res;
}

Json numberArray(const std::vector<uint32_t> &values)
{
  auto res{Json::array()};
  for (auto value : values) res.push(value);
  return res;
}
}  // namespace

const char *operationName(Operation operation)
{
  for (const auto &entry : operationNames)
  {
    if (entry.operation == operation) return entry.name;
  }
  return "none";
}

Operation operationNamed(const std::string &name)
{
  for (const auto &entry : operationNames)
  {
    if (name == entry.name) return entry.operation;
  }
  return Operation::None;
}

std::string exceptionName(uint32_t code)
{
  switch (code)
  {
    case 0xC0000005:
      return "access violation";
    case 0xC000001D:
      return "illegal instruction";
    case 0xC0000094:
      return "integer division by zero";
    case 0xC00000FD:
      return "stack overflow";
    case 0xC0000409:
      return "stack buffer overrun";
    case 0xC0000374:
      return "heap corruption";
    case 0xC0000096:
      return "privileged instruction";
    case 0xC0000006:
      return "in-page error";
    case 0x80000003:
      return "breakpoint";
    case 0xE06D7363:
      return "C++ exception";
    default:
    {
      char text[24];
      std::snprintf(text, sizeof(text), "exception 0x%08X", code);
      return text;
    }
  }
}

std::string today()
{
  const auto now{std::time(nullptr)};
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &now);
#else
  localtime_r(&now, &local);
#endif
  char text[16];
  std::strftime(text, sizeof(text), "%Y-%m-%d", &local);
  return text;
}

Json DriverIdentity::toJson() const
{
  auto res{Json::object()};
  res.set("name", name);
  res.set("clsid", clsid);
  res.set("dll", dll);
  res.set("fingerprint", fingerprint.toJson());
  return res;
}

DriverIdentity DriverIdentity::fromJson(const Json &json)
{
  DriverIdentity res;
  res.name = json["name"].asString();
  res.clsid = json["clsid"].asString();
  res.dll = json["dll"].asString();
  res.fingerprint = Fingerprint::fromJson(json["fingerprint"]);
  return res;
}

Json JournalRecord::toJson() const
{
  auto res{Json::object()};
  res.set("session", clean ? "clean" : "running");
  res.set("inFlight", operationName(inFlight));
  if (!driver.empty()) res.set("driver", driver.toJson());
  if (caught)
  {
    auto c{Json::object()};
    c.set("kind", caughtKind);
    c.set("code", caughtCode);
    c.set("operation", operationName(caughtOperation));
    c.set("driver", caughtDriver.toJson());
    c.set("module", caughtModule);
    res.set("caught", c);
  }
  if (faulted)
  {
    auto f{Json::object()};
    f.set("code", faultCode);
    f.set("module", faultModule);
    f.set("inDriver", faultInDriver);
    f.set("dump", dumpPath);
    res.set("fault", f);
  }
  if (!dirtyDriver.empty())
  {
    auto d{Json::object()};
    d.set("driver", dirtyDriver);
    d.set("faults", faultCount);
    d.set("unexplained", unexplainedCount);
    res.set("dirtyExits", d);
  }
  return res;
}

JournalRecord JournalRecord::fromJson(const Json &json)
{
  JournalRecord res;
  // a journal that is missing or unreadable is a clean one: nothing to hold against a driver
  res.clean = json["session"].asString() != "running";
  res.inFlight = operationNamed(json["inFlight"].asString());
  res.driver = DriverIdentity::fromJson(json["driver"]);
  if (json.has("caught"))
  {
    const auto &c{json["caught"]};
    res.caught = true;
    res.caughtKind = c["kind"].asString();
    res.caughtCode = static_cast<uint32_t>(c["code"].asNumber());
    res.caughtOperation = operationNamed(c["operation"].asString());
    res.caughtDriver = DriverIdentity::fromJson(c["driver"]);
    res.caughtModule = c["module"].asString();
  }
  if (json.has("fault"))
  {
    const auto &f{json["fault"]};
    res.faulted = true;
    res.faultCode = static_cast<uint32_t>(f["code"].asNumber());
    res.faultModule = f["module"].asString();
    res.faultInDriver = f["inDriver"].asBool();
    res.dumpPath = f["dump"].asString();
  }
  res.dirtyDriver = json["dirtyExits"]["driver"].asString();
  res.faultCount = static_cast<int>(json["dirtyExits"]["faults"].asInt());
  res.unexplainedCount = static_cast<int>(json["dirtyExits"]["unexplained"].asInt());
  return res;
}

LaunchVerdict attribute(const JournalRecord &previous)
{
  LaunchVerdict res;

  // a crash or hang a guarded call caught, which nobody answered yet: certain, ended
  // cleanly or not
  if (previous.caught && !previous.caughtDriver.empty())
  {
    res.kind = LaunchVerdict::Kind::DriverFault;
    res.driver = previous.caughtDriver;
    res.operation = previous.caughtOperation;
    res.caught = true;
    res.caughtKind = previous.caughtKind;
    res.code = previous.caughtCode;
    res.module = previous.caughtModule;
    return res;
  }

  if (previous.clean || previous.inFlight == Operation::None || previous.driver.empty()) return res;

  res.driver = previous.driver;
  res.operation = previous.inFlight;
  res.code = previous.faultCode;
  res.module = previous.faultModule;
  res.dumpPath = previous.dumpPath;

  const bool same{previous.dirtyDriver == previous.driver.name};
  if (previous.inFlight != Operation::Streaming || previous.faultInDriver)
  {
    // inside a call into the driver, or in its DLL; the second time, isolated
    res.kind = LaunchVerdict::Kind::DriverFault;
    res.isolated = same && previous.faultCount >= 2;
  }
  else if (same && previous.unexplainedCount >= 2)
  {
    // while it streamed, nobody knows where, twice in a row: the user decides
    res.kind = LaunchVerdict::Kind::RepeatedUnexplained;
  }
  else
  {
    // while the driver streamed, but elsewhere or nobody knows where: maybe ours
    res.kind = LaunchVerdict::Kind::MaybeDriver;
  }
  return res;
}

JournalRecord nextSessionRecord(const JournalRecord &previous)
{
  JournalRecord res;
  res.clean = false;
  res.dirtyDriver = previous.dirtyDriver;
  res.faultCount = previous.faultCount;
  res.unexplainedCount = previous.unexplainedCount;
  return res;
}

void mergeFaultText(JournalRecord &record, const std::string &text)
{
  std::istringstream lines(text);
  std::string line;
  bool any{false};
  while (std::getline(lines, line))
  {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const auto tab{line.find('\t')};
    if (tab == std::string::npos) continue;
    const auto key{line.substr(0, tab)};
    const auto value{line.substr(tab + 1)};
    any = true;
    if (key == "code")
      record.faultCode = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 0));
    else if (key == "module")
      record.faultModule = value;
    else if (key == "inDriver")
      record.faultInDriver = value == "1";
    else if (key == "dump")
      record.dumpPath = value;
  }
  record.faulted = record.faulted || any;
}

Json descriptionToJson(const AudioDevice &device, long preferredBuffer, long granularity,
                       long sampleType)
{
  auto res{Json::object()};
  res.set("inputs", device.inputChannels);
  res.set("outputs", device.outputChannels);
  res.set("inputNames", stringArray(device.inputChannelNames));
  res.set("outputNames", stringArray(device.outputChannelNames));
  res.set("rates", numberArray(device.sampleRates));
  res.set("currentRate", device.currentSampleRate);
  res.set("rateSettable", device.sampleRateSettable);
  res.set("minBuffer", device.minBufferFrames);
  res.set("maxBuffer", device.maxBufferFrames);
  res.set("preferredBuffer", static_cast<int64_t>(preferredBuffer));
  res.set("granularity", static_cast<int64_t>(granularity));
  res.set("sampleType", static_cast<int64_t>(sampleType));
  return res;
}

bool descriptionFromJson(const Json &json, AudioDevice &device)
{
  if (json.type() != Json::Kind::Object || !json.has("outputs")) return false;
  device.inputChannels = static_cast<uint32_t>(json["inputs"].asInt());
  device.outputChannels = static_cast<uint32_t>(json["outputs"].asInt());
  device.inputChannelNames.clear();
  device.outputChannelNames.clear();
  for (const auto &name : json["inputNames"].elements())
    device.inputChannelNames.push_back(name.asString());
  for (const auto &name : json["outputNames"].elements())
    device.outputChannelNames.push_back(name.asString());
  device.sampleRates.clear();
  for (const auto &rate : json["rates"].elements())
    device.sampleRates.push_back(static_cast<uint32_t>(rate.asInt()));
  device.currentSampleRate = static_cast<uint32_t>(json["currentRate"].asInt());
  device.sampleRateSettable = json["rateSettable"].asBool(true);
  device.minBufferFrames = static_cast<uint32_t>(json["minBuffer"].asInt());
  device.maxBufferFrames = static_cast<uint32_t>(json["maxBuffer"].asInt());
  device.described = true;
  return true;
}

Json DriverRecord::toJson() const
{
  auto res{Json::object()};
  res.set("name", name);
  res.set("clsid", clsid);
  res.set("fingerprint", fingerprint.toJson());
  res.set("state", stateName(state));
  if (!reason.empty()) res.set("reason", reason);
  res.set("date", date);
  if (code) res.set("code", code);
  if (operation != Operation::None) res.set("operation", operationName(operation));
  if (!module.empty()) res.set("module", module);
  if (!description.isNull()) res.set("description", description);
  return res;
}

DriverRecord DriverRecord::fromJson(const Json &json)
{
  DriverRecord res;
  res.name = json["name"].asString();
  res.clsid = json["clsid"].asString();
  res.fingerprint = Fingerprint::fromJson(json["fingerprint"]);
  res.state = stateNamed(json["state"].asString());
  res.reason = json["reason"].asString();
  res.date = json["date"].asString();
  res.code = static_cast<uint32_t>(json["code"].asNumber());
  res.operation = operationNamed(json["operation"].asString());
  res.module = json["module"].asString();
  res.description = json["description"];
  return res;
}

DriverList::Standing DriverList::standing(const std::string &name, const Fingerprint &fingerprint) const
{
  const auto *record{find(name)};
  if (!record) return Standing::Unknown;
  const bool same{record->fingerprint == fingerprint};
  switch (record->state)
  {
    case DriverRecord::State::Isolated:
      return same ? Standing::Isolated : Standing::UpdatedIsolated;
    case DriverRecord::State::Trusted:
      return same ? Standing::Trusted : Standing::Unknown;
    default:
      return same ? Standing::Vetted : Standing::Unknown;
  }
}

const DriverRecord *DriverList::find(const std::string &name) const
{
  for (const auto &record : records)
  {
    if (record.name == name) return &record;
  }
  return nullptr;
}

DriverRecord &DriverList::recordFor(const DriverIdentity &driver)
{
  for (auto &record : records)
  {
    if (record.name == driver.name)
    {
      record = {};
      record.name = driver.name;
      record.clsid = driver.clsid;
      record.fingerprint = driver.fingerprint;
      return record;
    }
  }
  records.emplace_back();
  auto &record{records.back()};
  record.name = driver.name;
  record.clsid = driver.clsid;
  record.fingerprint = driver.fingerprint;
  return record;
}

void DriverList::isolate(const DriverIdentity &driver, const std::string &reason, uint32_t code,
                         Operation operation, const std::string &module)
{
  auto &record{recordFor(driver)};
  record.state = DriverRecord::State::Isolated;
  record.reason = reason;
  record.date = today();
  record.code = code;
  record.operation = operation;
  record.module = module;
}

void DriverList::vet(const DriverIdentity &driver, Json description)
{
  auto &record{recordFor(driver)};
  record.state = DriverRecord::State::Vetted;
  record.date = today();
  record.description = std::move(description);
}

void DriverList::trust(const DriverIdentity &driver)
{
  auto &record{recordFor(driver)};
  record.state = DriverRecord::State::Trusted;
  record.reason = "used without a test";
  record.date = today();
}

void DriverList::allow(const std::string &name)
{
  records.erase(std::remove_if(records.begin(), records.end(),
                               [&name](const DriverRecord &record) { return record.name == name; }),
                records.end());
}

Json DriverList::toJson() const
{
  auto drivers{Json::array()};
  for (const auto &record : records) drivers.push(record.toJson());
  auto res{Json::object()};
  res.set("drivers", drivers);
  return res;
}

void DriverList::fromJson(const Json &json)
{
  records.clear();
  for (const auto &entry : json["drivers"].elements())
  {
    auto record{DriverRecord::fromJson(entry)};
    if (!record.name.empty()) records.push_back(std::move(record));
  }
}

#ifdef _WIN32
void pruneDumps(const std::wstring &folder, size_t keep);

namespace
{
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
}  // namespace

bool writeFileAtomically(const std::string &path, const std::string &content)
{
  const auto target{widen(path)};
  const auto temporary{target + L".tmp"};
  HANDLE file{::CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD written{0};
  const bool ok{
      ::WriteFile(file, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) &&
      written == content.size() && ::FlushFileBuffers(file)};
  ::CloseHandle(file);
  if (!ok)
  {
    ::DeleteFileW(temporary.c_str());
    return false;
  }
  return ::MoveFileExW(temporary.c_str(), target.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

std::string readFile(const std::string &path)
{
  std::ifstream in(widen(path).c_str(), std::ios::binary);
  if (!in) return {};
  std::ostringstream content;
  content << in.rdbuf();
  return content.str();
}
#else
bool writeFileAtomically(const std::string &path, const std::string &content)
{
  const auto temporary{path + ".tmp"};
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) return false;
  }
  return std::rename(temporary.c_str(), path.c_str()) == 0;
}

std::string readFile(const std::string &path)
{
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream content;
  content << in.rdbuf();
  return content.str();
}
#endif

void Guard::open(const std::string &folder)
{
  std::lock_guard<std::mutex> guard(lock);
  base = folder;
  if (base.empty()) return;

  auto previous{JournalRecord::fromJson(Json::parse(readFile(joinPath(base, "asio-journal.json"))))};

  // what the exception filter left behind for the previous session, once
  const auto faultPath{joinPath(base, "asio-fault.txt")};
  const auto faultText{readFile(faultPath)};
  if (!faultText.empty()) mergeFaultText(previous, faultText);
  std::remove(faultPath.c_str());
#ifdef _WIN32
  ::DeleteFileW(widen(faultPath).c_str());
#endif

  // the dirty exits in a row with one driver, the previous session's counted in
  if (!previous.clean && previous.inFlight != Operation::None && !previous.driver.empty())
  {
    if (previous.dirtyDriver != previous.driver.name)
    {
      previous.faultCount = 0;
      previous.unexplainedCount = 0;
    }
    previous.dirtyDriver = previous.driver.name;
    // the driver's evidence counts towards isolating it; an exit without only asks, and
    // neither counts nor breaks the run of those with
    if (previous.inFlight != Operation::Streaming || previous.faultInDriver)
    {
      ++previous.faultCount;
      previous.unexplainedCount = 0;
    }
    else
    {
      ++previous.unexplainedCount;
    }
  }
  else
  {
    previous.dirtyDriver.clear();
    previous.faultCount = 0;
    previous.unexplainedCount = 0;
  }

  list.fromJson(Json::parse(readFile(joinPath(base, "asio-drivers.json"))));

#ifdef _WIN32
  // where the filter writes, for this session; the oldest dumps go
  setFaultPaths(widen(faultPath), widen(joinPath(base, "crashdumps")));
  pruneDumps(widen(joinPath(base, "crashdumps")), 5);
#endif

  launch = attribute(previous);
  if (launch.isolated)
  {
    list.isolate(launch.driver, "closed the standalone twice in a row", launch.code, launch.operation,
                 launch.module);
    writeDrivers();
  }

  current = nextSessionRecord(previous);
  writeJournal();
}

bool Guard::isOpen() const
{
  std::lock_guard<std::mutex> guard(lock);
  return !base.empty();
}

const LaunchVerdict &Guard::verdict() const
{
  return launch;
}

void Guard::begin(Operation operation, const DriverIdentity &driver)
{
  std::lock_guard<std::mutex> guard(lock);
  current.inFlight = operation;
  current.driver = driver;
  writeJournal();
}

void Guard::end()
{
  std::lock_guard<std::mutex> guard(lock);
  current.inFlight = Operation::None;
  current.driver = {};
  writeJournal();
}

void Guard::streaming(const DriverIdentity &driver)
{
  begin(Operation::Streaming, driver);
}

void Guard::caught(Operation operation, const DriverIdentity &driver, const std::string &kind,
                   uint32_t code, const std::string &module, const std::string &message)
{
  std::lock_guard<std::mutex> guard(lock);
  current.caught = true;
  current.caughtKind = kind;
  current.caughtCode = code;
  current.caughtOperation = operation;
  current.caughtDriver = driver;
  current.caughtModule = module;
  current.inFlight = Operation::None;
  current.driver = {};
  abandoned = true;
  failure = DriverFailure{driver, operation, kind, code, module, message};
  writeJournal();
}

void Guard::forgetCaught()
{
  std::lock_guard<std::mutex> guard(lock);
  current.caught = false;
  current.caughtDriver = {};
  writeJournal();
}

void Guard::keepUsing(const std::string &name)
{
  std::lock_guard<std::mutex> guard(lock);
  if (current.dirtyDriver != name) return;
  current.dirtyDriver.clear();
  current.faultCount = 0;
  current.unexplainedCount = 0;
  writeJournal();
}

void Guard::endSession()
{
  std::lock_guard<std::mutex> guard(lock);
  current.clean = true;
  current.inFlight = Operation::None;
  current.driver = {};
  writeJournal();
}

DriverList::Standing Guard::standing(const std::string &name, const Fingerprint &fingerprint)
{
  std::lock_guard<std::mutex> guard(lock);
  return list.standing(name, fingerprint);
}

std::optional<DriverRecord> Guard::record(const std::string &name)
{
  std::lock_guard<std::mutex> guard(lock);
  const auto *record{list.find(name)};
  if (!record) return std::nullopt;
  return *record;
}

void Guard::isolate(const DriverIdentity &driver, const std::string &reason, uint32_t code,
                    Operation operation, const std::string &module)
{
  std::lock_guard<std::mutex> guard(lock);
  list.isolate(driver, reason, code, operation, module);
  writeDrivers();
}

void Guard::vet(const DriverIdentity &driver, Json description)
{
  std::lock_guard<std::mutex> guard(lock);
  list.vet(driver, std::move(description));
  writeDrivers();
}

void Guard::trust(const DriverIdentity &driver)
{
  std::lock_guard<std::mutex> guard(lock);
  list.trust(driver);
  writeDrivers();
}

void Guard::allow(const std::string &name)
{
  std::lock_guard<std::mutex> guard(lock);
  list.allow(name);
  writeDrivers();
}

bool Guard::anyAbandoned() const
{
  std::lock_guard<std::mutex> guard(lock);
  return abandoned;
}

std::optional<DriverFailure> Guard::takeFailure()
{
  std::lock_guard<std::mutex> guard(lock);
  auto res{failure};
  failure.reset();
  return res;
}

void Guard::troubled(DriverTrouble next)
{
  std::lock_guard<std::mutex> guard(lock);
  trouble = std::move(next);
}

std::optional<DriverTrouble> Guard::takeTrouble(const std::string &message)
{
  std::lock_guard<std::mutex> guard(lock);
  if (!trouble || trouble->message != message) return std::nullopt;
  auto res{std::move(trouble)};
  trouble.reset();
  return res;
}

bool ResetStorm::request(int64_t nowMs)
{
  times.push_back(nowMs);
  while (!times.empty() && nowMs - times.front() > windowMs) times.pop_front();
  return times.size() > limit;
}

void ResetStorm::clear()
{
  times.clear();
}

bool Guard::failurePending() const
{
  std::lock_guard<std::mutex> guard(lock);
  return failure.has_value();
}

std::string Guard::folder() const
{
  std::lock_guard<std::mutex> guard(lock);
  return base;
}

void Guard::writeJournal()
{
  // without a folder there is no journal: the standalone runs on, unguarded across launches
  if (base.empty()) return;
  writeFileAtomically(joinPath(base, "asio-journal.json"), current.toJson().dump());
}

void Guard::writeDrivers()
{
  if (base.empty()) return;
  writeFileAtomically(joinPath(base, "asio-drivers.json"), list.toJson().dump());
}

Guard &guard()
{
  // never destroyed: an abandoned driver's thread may still reach it while the process ends
  static auto *instance{new Guard};
  return *instance;
}

#ifdef _WIN32
/*
 * The unhandled exception filter. It runs on the thread that faulted, with whatever state
 * the fault left, so it allocates nothing: the paths it needs are copied into fixed buffers
 * beforehand, and what it writes is formatted on its stack.
 */
namespace
{
constexpr size_t maxKnownDlls{64};
wchar_t faultFilePath[MAX_PATH]{};
wchar_t dumpFolderPath[MAX_PATH]{};
wchar_t knownDlls[maxKnownDlls][MAX_PATH]{};
volatile LONG knownDllCount{0};
LPTOP_LEVEL_EXCEPTION_FILTER previousFilter{nullptr};

using MiniDumpWriteDumpFn = BOOL(WINAPI *)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                           PMINIDUMP_EXCEPTION_INFORMATION,
                                           PMINIDUMP_USER_STREAM_INFORMATION,
                                           PMINIDUMP_CALLBACK_INFORMATION);
MiniDumpWriteDumpFn miniDumpWriteDump{nullptr};

bool isKnownDll(const wchar_t *path)
{
  const auto count{knownDllCount};
  for (LONG i = 0; i < count; ++i)
  {
    if (::CompareStringOrdinal(path, -1, knownDlls[i], -1, TRUE) == CSTR_EQUAL) return true;
  }
  return false;
}

bool moduleAt(const void *address, wchar_t *path, DWORD size)
{
  HMODULE module{nullptr};
  path[0] = L'\0';
  if (!::GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          static_cast<LPCWSTR>(address), &module))
    return false;
  return ::GetModuleFileNameW(module, path, size) > 0;
}

const wchar_t *fileNameOf(const wchar_t *path)
{
  const wchar_t *res{path};
  for (const wchar_t *c = path; *c; ++c)
  {
    if (*c == L'\\' || *c == L'/') res = c + 1;
  }
  return res;
}

// one "key\tvalue\n" line into buffer at used, value converted to UTF-8; no allocation
void appendLine(char *buffer, size_t size, size_t &used, const char *key, const wchar_t *value)
{
  for (const char *k = key; *k && used + 1 < size; ++k) buffer[used++] = *k;
  if (used + 1 < size) buffer[used++] = '\t';
  if (used < size)
  {
    const auto written{::WideCharToMultiByte(CP_UTF8, 0, value, -1, buffer + used,
                                             static_cast<int>(size - used), nullptr, nullptr)};
    if (written > 0) used += static_cast<size_t>(written - 1);  // without the terminator
  }
  if (used + 1 < size) buffer[used++] = '\n';
}

LONG WINAPI crashFilter(EXCEPTION_POINTERS *info)
{
  static volatile LONG entered{0};
  if (::InterlockedExchange(&entered, 1) != 0 || faultFilePath[0] == L'\0' || !info ||
      !info->ExceptionRecord)
    return previousFilter ? previousFilter(info) : EXCEPTION_CONTINUE_SEARCH;

  const auto code{info->ExceptionRecord->ExceptionCode};
  const void *address{info->ExceptionRecord->ExceptionAddress};

  // the module the fault is in, or the first driver DLL on the stack: a driver that hands
  // a bad pointer to the system faults in the system's code
  wchar_t module[MAX_PATH];
  moduleAt(address, module, MAX_PATH);
  bool inDriver{module[0] != L'\0' && isKnownDll(module)};
  if (!inDriver)
  {
    void *frames[32];
    const auto count{::RtlCaptureStackBackTrace(0, 32, frames, nullptr)};
    wchar_t frameModule[MAX_PATH];
    for (USHORT i = 0; i < count && !inDriver; ++i)
    {
      if (moduleAt(frames[i], frameModule, MAX_PATH) && isKnownDll(frameModule))
      {
        inDriver = true;
        ::lstrcpynW(module, frameModule, MAX_PATH);
      }
    }
  }

  wchar_t dump[MAX_PATH]{};
  if (dumpFolderPath[0] != L'\0' && miniDumpWriteDump)
  {
    ::CreateDirectoryW(dumpFolderPath, nullptr);
    ::wsprintfW(dump, L"%s\\crash-%lu-%lu.dmp", dumpFolderPath, ::GetCurrentProcessId(),
                ::GetTickCount());
    HANDLE file{
        ::CreateFileW(dump, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file != INVALID_HANDLE_VALUE)
    {
      MINIDUMP_EXCEPTION_INFORMATION exception{::GetCurrentThreadId(), info, FALSE};
      if (!miniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), file,
                             static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo), &exception, nullptr,
                             nullptr))
        dump[0] = L'\0';
      ::CloseHandle(file);
    }
    else
    {
      dump[0] = L'\0';
    }
  }

  char text[4 * MAX_PATH + 128];
  size_t used{0};
  wchar_t number[16];
  ::wsprintfW(number, L"0x%08lX", static_cast<unsigned long>(code));
  appendLine(text, sizeof(text), used, "code", number);
  appendLine(text, sizeof(text), used, "module", fileNameOf(module));
  appendLine(text, sizeof(text), used, "inDriver", inDriver ? L"1" : L"0");
  appendLine(text, sizeof(text), used, "dump", dump);

  HANDLE file{::CreateFileW(faultFilePath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (file != INVALID_HANDLE_VALUE)
  {
    DWORD written{0};
    ::WriteFile(file, text, static_cast<DWORD>(used), &written, nullptr);
    ::FlushFileBuffers(file);
    ::CloseHandle(file);
  }

  // and the process ends as it would have: windows error reporting, or a filter before ours
  return previousFilter ? previousFilter(info) : EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void installCrashFilter()
{
  // loaded now, not in the filter
  if (auto *dbghelp{::LoadLibraryW(L"dbghelp.dll")})
    miniDumpWriteDump = reinterpret_cast<MiniDumpWriteDumpFn>(
        reinterpret_cast<void *>(::GetProcAddress(dbghelp, "MiniDumpWriteDump")));
  previousFilter = ::SetUnhandledExceptionFilter(&crashFilter);
}

void setFaultPaths(const std::wstring &faultFile, const std::wstring &dumpFolder)
{
  ::lstrcpynW(faultFilePath, faultFile.c_str(), MAX_PATH);
  ::lstrcpynW(dumpFolderPath, dumpFolder.c_str(), MAX_PATH);
}

void setKnownDriverDlls(const std::vector<std::wstring> &dlls)
{
  // grows only: a path the filter may be reading is never changed under it
  for (const auto &dll : dlls)
  {
    if (dll.empty() || isKnownDll(dll.c_str())) continue;
    const auto count{knownDllCount};
    if (count >= static_cast<LONG>(maxKnownDlls)) break;
    ::lstrcpynW(knownDlls[count], dll.c_str(), MAX_PATH);
    ::InterlockedExchange(&knownDllCount, count + 1);
  }
}

void pruneDumps(const std::wstring &folder, size_t keep)
{
  struct Dump
  {
    std::wstring path;
    uint64_t written;
  };
  std::vector<Dump> dumps;
  WIN32_FIND_DATAW found{};
  HANDLE search{::FindFirstFileW((folder + L"\\*.dmp").c_str(), &found)};
  if (search == INVALID_HANDLE_VALUE) return;
  do
  {
    dumps.push_back({folder + L"\\" + found.cFileName,
                     (static_cast<uint64_t>(found.ftLastWriteTime.dwHighDateTime) << 32) |
                         found.ftLastWriteTime.dwLowDateTime});
  } while (::FindNextFileW(search, &found));
  ::FindClose(search);

  if (dumps.size() <= keep) return;
  std::sort(dumps.begin(), dumps.end(),
            [](const Dump &a, const Dump &b) { return a.written > b.written; });
  for (size_t i = keep; i < dumps.size(); ++i) ::DeleteFileW(dumps[i].path.c_str());
}

std::string moduleOf(const void *address)
{
  wchar_t path[MAX_PATH];
  if (!moduleAt(address, path, MAX_PATH)) return {};
  return narrow(fileNameOf(path));
}
#endif
}  // namespace freeaudio::clap_wrapper::standalone::asio
