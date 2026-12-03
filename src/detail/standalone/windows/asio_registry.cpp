#include "asio_registry.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <windows.h>

#include <atomic>
#include <thread>
#endif

namespace freeaudio::clap_wrapper::standalone::asio
{
Json Fingerprint::toJson() const
{
  auto res{Json::object()};
  res.set("fileVersion", fileVersion);
  res.set("company", company);
  res.set("product", product);
  res.set("size", size);
  res.set("writeTime", writeTime);
  return res;
}

Fingerprint Fingerprint::fromJson(const Json &json)
{
  Fingerprint res;
  res.fileVersion = json["fileVersion"].asString();
  res.company = json["company"].asString();
  res.product = json["product"].asString();
  res.size = static_cast<uint64_t>(json["size"].asNumber());
  res.writeTime = static_cast<uint64_t>(json["writeTime"].asNumber());
  return res;
}

std::string legacyDriverName(const std::string &sdkName)
{
  // asioGetDriverName(id, name, 32): copied whole when shorter than 32, else cut to 28
  // characters and "..."
  constexpr size_t size{32};
  if (sdkName.size() < size) return sdkName;
  return sdkName.substr(0, size - 4) + "...";
}

std::string machineName(uint16_t machine)
{
  switch (machine)
  {
    case machineAmd64:
      return "x64";
    case machineArm64:
      return "ARM64";
    case machineI386:
      return "x86";
    default:
    {
      char text[16];
      std::snprintf(text, sizeof(text), "0x%04X", machine);
      return text;
    }
  }
}

std::string machineMismatch(uint16_t processMachine, bool arm64ec, uint16_t nativeMachine,
                            uint16_t imageMachine)
{
  if (imageMachine == 0) return "its DLL cannot be read";

  bool loads{imageMachine == processMachine};
  if (arm64ec)
  {
    // an ARM64EC process runs x64 code too; an ARM64 image is an ARM64X one or nothing it
    // can load, which CoCreateInstance then says without harm (unverified)
    loads = imageMachine == machineAmd64 || imageMachine == machineArm64;
  }
  else if (processMachine == machineAmd64 && imageMachine == machineArm64 &&
           nativeMachine == machineArm64)
  {
    // an x64 process on ARM64 Windows loads an ARM64X image through its x64 half. a plain
    // ARM64 one fails to load, cleanly (unverified)
    loads = true;
  }

  if (loads) return {};
  return machineName(imageMachine) + " driver, not usable in the " + machineName(processMachine) +
         " build";
}

uint16_t peMachine(const uint8_t *data, size_t size)
{
  if (!data || size < 0x40 || data[0] != 'M' || data[1] != 'Z') return 0;
  const uint32_t offset{static_cast<uint32_t>(data[0x3c]) | (static_cast<uint32_t>(data[0x3d]) << 8) |
                        (static_cast<uint32_t>(data[0x3e]) << 16) |
                        (static_cast<uint32_t>(data[0x3f]) << 24)};
  if (offset > size || size - offset < 6) return 0;
  if (std::memcmp(data + offset, "PE\0\0", 4) != 0) return 0;
  return static_cast<uint16_t>(data[offset + 4] | (data[offset + 5] << 8));
}

void makeNamesUnique(std::vector<DriverEntry> &drivers)
{
  // the n-th driver of a name gets " (n)" from the second on, as deviceMenuTitles() does,
  // counted among the names as the registry gave them
  std::vector<std::string> original;
  original.reserve(drivers.size());
  for (const auto &driver : drivers) original.push_back(driver.name);
  for (size_t i = 0; i < drivers.size(); ++i)
  {
    int seen{0};
    for (size_t j = 0; j < i; ++j)
    {
      if (original[j] == original[i]) ++seen;
    }
    if (seen > 0) drivers[i].name = original[i] + " (" + std::to_string(seen + 1) + ")";
  }
}

#ifdef _WIN32
namespace
{
std::string toUtf8(const std::wstring &text)
{
  if (text.empty()) return {};
  const auto length{::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                          nullptr, 0, nullptr, nullptr)};
  std::string res(static_cast<size_t>(length), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), res.data(), length,
                        nullptr, nullptr);
  return res;
}

// a string value of an open key: REG_SZ as it is, REG_EXPAND_SZ expanded. false if there
// is none
bool readString(HKEY key, const wchar_t *name, std::wstring &value)
{
  DWORD type{0}, bytes{0};
  if (::RegQueryValueExW(key, name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS) return false;
  if ((type != REG_SZ && type != REG_EXPAND_SZ) || bytes == 0) return false;

  std::wstring raw(bytes / sizeof(wchar_t) + 1, L'\0');
  if (::RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(raw.data()), &bytes) !=
      ERROR_SUCCESS)
    return false;
  raw.resize(wcsnlen(raw.c_str(), raw.size()));

  if (type == REG_EXPAND_SZ)
  {
    const auto needed{::ExpandEnvironmentStringsW(raw.c_str(), nullptr, 0)};
    if (needed > 0)
    {
      std::wstring expanded(needed, L'\0');
      ::ExpandEnvironmentStringsW(raw.c_str(), expanded.data(), needed);
      expanded.resize(wcsnlen(expanded.c_str(), expanded.size()));
      raw = expanded;
    }
  }
  value = raw;
  return true;
}

// the description as the SDK reads it: ANSI, in a buffer of 256 bytes, so that a longer one
// is the key's name
std::string sdkAnsiName(HKEY driverKey, const std::wstring &keyName)
{
  char buffer[256]{};
  DWORD type{REG_SZ}, bytes{sizeof(buffer)};
  if (::RegQueryValueExA(driverKey, "description", nullptr, &type, reinterpret_cast<LPBYTE>(buffer),
                         &bytes) == ERROR_SUCCESS)
  {
    buffer[sizeof(buffer) - 1] = '\0';
    return buffer;
  }

  const auto length{::WideCharToMultiByte(CP_ACP, 0, keyName.c_str(), -1, nullptr, 0, nullptr, nullptr)};
  if (length <= 1) return {};
  std::string res(static_cast<size_t>(length - 1), '\0');
  ::WideCharToMultiByte(CP_ACP, 0, keyName.c_str(), -1, res.data(), length, nullptr, nullptr);
  return res;
}

std::string versionString(const VS_FIXEDFILEINFO &info)
{
  char text[64];
  std::snprintf(text, sizeof(text), "%u.%u.%u.%u", HIWORD(info.dwFileVersionMS),
                LOWORD(info.dwFileVersionMS), HIWORD(info.dwFileVersionLS),
                LOWORD(info.dwFileVersionLS));
  return text;
}
}  // namespace

uint16_t processMachine()
{
#if defined(_M_ARM64EC) || defined(_M_X64) || defined(__x86_64__)
  return machineAmd64;
#elif defined(_M_ARM64) || defined(__aarch64__)
  return machineArm64;
#elif defined(_M_IX86) || defined(__i386__)
  return machineI386;
#else
  return 0;
#endif
}

bool processIsArm64ec()
{
#if defined(_M_ARM64EC)
  return true;
#else
  return false;
#endif
}

uint16_t nativeMachine()
{
  // IsWow64Process2 is Windows 10 1511 and later
  using IsWow64Process2Fn = BOOL(WINAPI *)(HANDLE, USHORT *, USHORT *);
  auto *kernel{::GetModuleHandleW(L"kernel32.dll")};
  auto fn{kernel ? reinterpret_cast<IsWow64Process2Fn>(
                       reinterpret_cast<void *>(::GetProcAddress(kernel, "IsWow64Process2")))
                 : nullptr};
  USHORT process{0}, native{0};
  if (fn && fn(::GetCurrentProcess(), &process, &native)) return native;
  return processMachine();
}

uint16_t imageMachine(const std::wstring &path)
{
  HANDLE file{::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (file == INVALID_HANDLE_VALUE) return 0;
  uint8_t header[4096];
  DWORD read{0};
  const auto ok{::ReadFile(file, header, sizeof(header), &read, nullptr)};
  ::CloseHandle(file);
  return ok ? peMachine(header, read) : 0;
}

Fingerprint fingerprintOf(const std::wstring &path)
{
  Fingerprint res;
  WIN32_FILE_ATTRIBUTE_DATA attributes{};
  if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) return res;
  res.size = (static_cast<uint64_t>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
  res.writeTime = (static_cast<uint64_t>(attributes.ftLastWriteTime.dwHighDateTime) << 32) |
                  attributes.ftLastWriteTime.dwLowDateTime;

  DWORD handle{0};
  const auto bytes{::GetFileVersionInfoSizeW(path.c_str(), &handle)};
  if (bytes == 0) return res;
  std::vector<uint8_t> data(bytes);
  if (!::GetFileVersionInfoW(path.c_str(), 0, bytes, data.data())) return res;

  VS_FIXEDFILEINFO *fixed{nullptr};
  UINT length{0};
  if (::VerQueryValueW(data.data(), L"\\", reinterpret_cast<void **>(&fixed), &length) && fixed &&
      length >= sizeof(VS_FIXEDFILEINFO))
    res.fileVersion = versionString(*fixed);

  struct Translation
  {
    WORD language, codePage;
  } *translations{nullptr};
  if (!::VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation",
                        reinterpret_cast<void **>(&translations), &length) ||
      !translations || length < sizeof(Translation))
    return res;

  auto text = [&](const wchar_t *name)
  {
    wchar_t query[128];
    swprintf(query, 128, L"\\StringFileInfo\\%04x%04x\\%ls", translations[0].language,
             translations[0].codePage, name);
    wchar_t *value{nullptr};
    UINT chars{0};
    if (!::VerQueryValueW(data.data(), query, reinterpret_cast<void **>(&value), &chars) || !value)
      return std::string{};
    return toUtf8(std::wstring(value, wcsnlen(value, chars)));
  };
  res.company = text(L"CompanyName");
  res.product = text(L"ProductName");
  return res;
}

std::vector<DriverEntry> listDrivers(void *asioRoot, const std::wstring &asioPath, void *clsidRoot,
                                     const std::wstring &clsidPath)
{
  std::vector<DriverEntry> res;

  HKEY asio{nullptr};
  if (::RegOpenKeyExW(static_cast<HKEY>(asioRoot), asioPath.c_str(), 0, KEY_READ, &asio) !=
      ERROR_SUCCESS)
    return res;

  const auto process{processMachine()};
  const auto arm64ec{processIsArm64ec()};
  const auto native{nativeMachine()};

  for (DWORD index = 0;; ++index)
  {
    wchar_t keyName[256];
    DWORD keyChars{256};
    const auto status{
        ::RegEnumKeyExW(asio, index, keyName, &keyChars, nullptr, nullptr, nullptr, nullptr)};
    if (status == ERROR_NO_MORE_ITEMS) break;
    if (status != ERROR_SUCCESS) continue;

    HKEY driverKey{nullptr};
    if (::RegOpenKeyExW(asio, keyName, 0, KEY_READ, &driverKey) != ERROR_SUCCESS) continue;

    DriverEntry entry;
    entry.keyName = toUtf8(keyName);
    std::wstring description, clsid;
    entry.name = readString(driverKey, L"description", description) && !description.empty()
                     ? toUtf8(description)
                     : entry.keyName;
    entry.legacyName = legacyDriverName(sdkAnsiName(driverKey, keyName));
    if (readString(driverKey, L"CLSID", clsid)) entry.clsid = toUtf8(clsid);
    ::RegCloseKey(driverKey);

    if (entry.clsid.empty())
    {
      entry.unusableReason = "its registry entry has no CLSID";
      res.push_back(std::move(entry));
      continue;
    }

    HKEY server{nullptr};
    const auto serverPath{clsidPath + L"\\" + clsid + L"\\InprocServer32"};
    std::wstring dll, threading;
    if (::RegOpenKeyExW(static_cast<HKEY>(clsidRoot), serverPath.c_str(), 0, KEY_READ, &server) ==
        ERROR_SUCCESS)
    {
      readString(server, nullptr, dll);
      if (readString(server, L"ThreadingModel", threading)) entry.threadingModel = toUtf8(threading);
      ::RegCloseKey(server);
    }
    entry.dllPath = toUtf8(dll);

    if (dll.empty())
    {
      entry.unusableReason = "its COM class is not registered";
    }
    else if (::GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
      entry.unusableReason = "its DLL is missing";
    }
    else
    {
      entry.machine = imageMachine(dll);
      entry.fingerprint = fingerprintOf(dll);
      entry.unusableReason = machineMismatch(process, arm64ec, native, entry.machine);
    }
    res.push_back(std::move(entry));
  }
  ::RegCloseKey(asio);

  makeNamesUnique(res);
  return res;
}

std::vector<DriverEntry> listDrivers()
{
  return listDrivers(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", HKEY_CLASSES_ROOT, L"CLSID");
}

struct RegistryWatch::State
{
  HANDLE stopEvent{nullptr};
  std::thread thread;
};

RegistryWatch::~RegistryWatch()
{
  stop();
}

void RegistryWatch::start(std::function<void()> changed)
{
  stop();
  state = new State;
  state->stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
  const auto stopEvent{state->stopEvent};
  state->thread = std::thread(
      [stopEvent, changed = std::move(changed)]
      {
        HKEY key{nullptr};
        if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_NOTIFY | KEY_READ, &key) !=
            ERROR_SUCCESS)
          return;  // no driver installed at all; one installed now shows after a restart
        HANDLE changeEvent{::CreateEventW(nullptr, FALSE, FALSE, nullptr)};
        while (true)
        {
          // asynchronous: the event is set on a change, and the registration ends with
          // this thread
          if (::RegNotifyChangeKeyValue(key, TRUE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET,
                                        changeEvent, TRUE) != ERROR_SUCCESS)
            break;
          HANDLE events[2]{stopEvent, changeEvent};
          if (::WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) break;

          // an installer writes several values one after the other: once it is quiet
          while (::WaitForSingleObject(changeEvent, 0) == WAIT_OBJECT_0)
          {
          }
          if (::WaitForSingleObject(stopEvent, 300) == WAIT_OBJECT_0) break;
          if (changed) changed();
        }
        ::CloseHandle(changeEvent);
        ::RegCloseKey(key);
      });
}

void RegistryWatch::stop()
{
  if (!state) return;
  ::SetEvent(state->stopEvent);
  if (state->thread.joinable()) state->thread.join();
  ::CloseHandle(state->stopEvent);
  delete state;
  state = nullptr;
}
#endif
}  // namespace freeaudio::clap_wrapper::standalone::asio
