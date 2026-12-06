#pragma once

/*
 * The ASIO drivers installed, as the registry lists them, without loading any: each one's
 * name, CLSID, DLL, the DLL's architecture and the version resource that fingerprints it.
 *
 * The name is the SDK's: the "description" value of the driver's key under
 * HKLM\SOFTWARE\ASIO, else the key's name (asiolist.cpp). The legacy name is what RtAudio
 * called the driver, which settings saved by an RtAudio build hold: the SDK's
 * asioGetDriverName() cuts a name of 32 characters or more to its first 28 and "...",
 * and RtAudio asked it for 32 (RtAudio.cpp, char tmp[32]).
 *
 * The helpers at the top have no platform api in them and are tested everywhere; the rest
 * is Windows only. Nothing in here throws.
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "asio_json.h"

namespace freeaudio::clap_wrapper::standalone::asio
{
// what tells one build of a driver from another without loading it: its DLL's version
// resource, size and time of last write. a driver updated since it was isolated or vetted
// has another, and is isolated or vetted no more
struct Fingerprint
{
  std::string fileVersion;  // "1.2.3.4", from the fixed file info
  std::string company, product;
  uint64_t size{0};
  uint64_t writeTime{0};  // a FILETIME, in 100 ns since 1601

  bool operator==(const Fingerprint &other) const
  {
    return fileVersion == other.fileVersion && company == other.company && product == other.product &&
           size == other.size && writeTime == other.writeTime;
  }
  bool operator!=(const Fingerprint &other) const
  {
    return !(*this == other);
  }
  bool empty() const
  {
    return size == 0 && writeTime == 0 && fileVersion.empty();
  }

  Json toJson() const;
  static Fingerprint fromJson(const Json &json);
};

struct DriverEntry
{
  std::string name;        // the SDK's name, UTF-8; " (2)" after a repeat
  std::string legacyName;  // RtAudio's name for it
  std::string keyName;     // the subkey under SOFTWARE\ASIO
  std::string clsid;       // "{...}", as the registry has it
  std::string dllPath;     // the InprocServer32 path, environment variables expanded, UTF-8
  std::string threadingModel;
  uint16_t machine{0};  // the DLL's IMAGE_FILE_MACHINE_*; 0 where it could not be read
  Fingerprint fingerprint;

  // why it cannot be loaded at all: no CLSID, no DLL, another architecture. empty if it
  // can be tried
  std::string unusableReason;
};

// the IMAGE_FILE_MACHINE_ values used here
constexpr uint16_t machineI386{0x014c};
constexpr uint16_t machineAmd64{0x8664};
constexpr uint16_t machineArm64{0xaa64};

// RtAudio's name for a driver the SDK calls sdkName (the bytes in the system's ANSI code
// page, as RtAudio had them): as it is below 32 bytes, else its first 28 and "..."
std::string legacyDriverName(const std::string &sdkName);

// "x64", "ARM64", "x86", or the number in hex
std::string machineName(uint16_t machine);

// why a process of processMachine (arm64ec: an ARM64EC process, which loads x64 code too)
// on a system of nativeMachine cannot load an image of imageMachine; empty if it can.
// "x64 driver, not usable in the ARM64 build"
std::string machineMismatch(uint16_t processMachine, bool arm64ec, uint16_t nativeMachine,
                            uint16_t imageMachine);

// the machine field of a PE image whose first bytes these are; 0 if they are not one
uint16_t peMachine(const uint8_t *data, size_t size);

// " (2)", " (3)" after each repeat of a name, so that each driver has an id of its own
void makeNamesUnique(std::vector<DriverEntry> &drivers);

#ifdef _WIN32
// the drivers under asioPath in asioRoot, their CLSIDs resolved under clsidPath in
// clsidRoot. the roots are HKEYs; the tests point them at a key of their own under HKCU
std::vector<DriverEntry> listDrivers(void *asioRoot, const std::wstring &asioPath, void *clsidRoot,
                                     const std::wstring &clsidPath);

// the drivers under machinePath in machineRoot, then those under userPath in userRoot
// whose key name the first list does not have: a name in both is the machine's
std::vector<DriverEntry> listDrivers(void *machineRoot, const std::wstring &machinePath, void *userRoot,
                                     const std::wstring &userPath, void *clsidRoot,
                                     const std::wstring &clsidPath);

// HKLM\SOFTWARE\ASIO as the SDK reads it, then HKCU\Software\ASIO, so that a driver can be
// installed without administrator rights; CLSIDs from HKCR\CLSID, which has the per-user
// classes in it too
std::vector<DriverEntry> listDrivers();

// what this process is and runs on
uint16_t processMachine();
bool processIsArm64ec();
uint16_t nativeMachine();

// the machine of the PE image at path; 0 if it cannot be read or is not one
uint16_t imageMachine(const std::wstring &path);

// the fingerprint of the file at path; empty if it is not there
Fingerprint fingerprintOf(const std::wstring &path);

// calls changed, from a thread of its own, when anything under HKLM\SOFTWARE\ASIO or
// HKCU\Software\ASIO changes: a driver installed or removed while the standalone runs; and
// when a device is plugged in or out, which a driver's own list does not show (its device
// back, a driver that failed is asked again). several changes in a row are one call
class RegistryWatch
{
 public:
  RegistryWatch() = default;
  RegistryWatch(const RegistryWatch &) = delete;
  RegistryWatch &operator=(const RegistryWatch &) = delete;
  ~RegistryWatch();

  void start(std::function<void()> changed);
  void stop();

 private:
  struct State;
  State *state{nullptr};
};
#endif
}  // namespace freeaudio::clap_wrapper::standalone::asio
