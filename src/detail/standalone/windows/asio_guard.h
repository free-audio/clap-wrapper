#pragma once

/*
 * What keeps a broken ASIO driver from taking the standalone down twice, and names it when
 * it does once.
 *
 * - The crash journal (asio-journal.json, next to the standalone's settings): whether the
 *   last session ended cleanly, which driver operation was in flight or which driver was
 *   streaming when it did not, and what the guarded calls caught (asio_driver.cpp). Written
 *   to a temporary file, flushed and renamed over the old one, so that a crash never
 *   leaves it half written; written per operation, never per buffer.
 * - The verdict a launch takes from it, before any backend is made (attribute(), the table
 *   below): whether to keep off the driver this once and say why.
 * - The driver list (asio-drivers.json): drivers isolated after a crash or by hand, and
 *   drivers vetted by a probe (asio_probe.cpp) with the description the probe took, each
 *   for the fingerprint it was made for. A driver updated since has another fingerprint
 *   and the entry counts no more.
 * - On Windows, the unhandled exception filter: the module a crash happened in, or the
 *   first driver DLL on its stack, and a minidump, for the next launch to read.
 *
 * | the previous session                                    | verdict                      |
 * |---------------------------------------------------------|------------------------------|
 * | caught a driver's crash or timeout                      | the driver; keep off it      |
 * | ended during a driver operation                         | the driver; keep off it      |
 * | ended while streaming, in the driver's DLL              | the driver; keep off it      |
 * | either of the two above, the second time with the driver| the driver, isolated at once |
 * | ended while streaming, elsewhere or unknown             | maybe the driver; say so once|
 * | that, the second time in a row with the driver          | maybe; keep off it and ask   |
 * | ended with no driver in flight or streaming             | nothing to do with asio      |
 *
 * An exit without the driver's evidence (no call in flight, no fault in its DLL) may be
 * anything in the process, the user ending it among them: it never counts towards isolating
 * the driver, and two in a row only ask.
 *
 * Everything but the filter has no platform api in it and is tested everywhere. Nothing in
 * here throws.
 */

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "asio_json.h"
#include "asio_registry.h"
#include "detail/standalone/standalone_audio.h"

namespace freeaudio::clap_wrapper::standalone::asio
{
// what the standalone does with a driver at a time
enum class Operation
{
  None,
  Load,  // CoCreateInstance
  Init,
  Describe,
  SetSampleRate,
  CreateBuffers,
  Start,
  Stop,
  DisposeBuffers,
  Release,
  ControlPanel,
  Streaming,  // between start and stop: no call in flight, the driver calls us
};

// "createBuffers", as the SDK names the call
const char *operationName(Operation operation);
Operation operationNamed(const std::string &name);

// "access violation" for 0xC0000005, and so on; the code in hex for one it does not know
std::string exceptionName(uint32_t code);

// today, "2026-12-03", in local time
std::string today();

struct DriverIdentity
{
  std::string name;  // AudioDevice::id
  std::string clsid;
  std::string dll;
  Fingerprint fingerprint;

  bool empty() const
  {
    return name.empty();
  }
  Json toJson() const;
  static DriverIdentity fromJson(const Json &json);
};

// what one session left in the journal
struct JournalRecord
{
  bool clean{true};  // the session ended as it should; false while it runs

  // the driver operation in flight, Streaming while a stream runs, None otherwise
  Operation inFlight{Operation::None};
  DriverIdentity driver;  // the one in flight or streaming

  // a crash or a hang a guarded call caught, until the user has answered it
  bool caught{false};
  std::string caughtKind;  // "crash" or "hang"
  uint32_t caughtCode{0};  // the exception code; 0 for a hang
  Operation caughtOperation{Operation::None};
  DriverIdentity caughtDriver;
  std::string caughtModule;

  // what the exception filter found, merged in from its file at the next launch
  bool faulted{false};
  uint32_t faultCode{0};
  std::string faultModule;  // the module's file name
  bool faultInDriver{false};
  std::string dumpPath;

  // the dirty exits in a row, up to this session, that had this driver in flight or
  // streaming: those with its evidence (a call in flight, a fault in its DLL), which isolate
  // it the second time, and those without since the last of them, which only ask
  std::string dirtyDriver;
  int faultCount{0};
  int unexplainedCount{0};

  Json toJson() const;
  static JournalRecord fromJson(const Json &json);
};

// what a launch takes from the previous session's record
struct LaunchVerdict
{
  enum class Kind
  {
    Nothing,
    DriverFault,  // the driver, certain enough: keep off it this launch, and ask (dialog A)
    MaybeDriver,  // ended while the driver streamed, cause unknown: say so once (dialog B)
    // that, twice in a row with the driver: keep off it this launch, and ask whether to
    // isolate it or keep using it
    RepeatedUnexplained,
  };
  Kind kind{Kind::Nothing};

  // the second dirty exit in a row with this driver's evidence: it is isolated already
  bool isolated{false};

  DriverIdentity driver;
  Operation operation{Operation::None};
  bool caught{false};
  std::string caughtKind;  // "crash" or "hang"
  uint32_t code{0};
  std::string module;
  std::string dumpPath;
};

// the table above. previous's counts count the previous session already (Guard::open does)
LaunchVerdict attribute(const JournalRecord &previous);

// the record a new session starts with, from the previous one: the dirty exits in a row
// carried on, nothing in flight
JournalRecord nextSessionRecord(const JournalRecord &previous);

// the fault file's text (key, a tab, the value, per line), merged into a record
void mergeFaultText(JournalRecord &record, const std::string &text);

// the cached description of a vetted driver, and back. fromJson fills the device's
// channels, names, rates and buffer range, and marks it described; false for a json that
// has none
Json descriptionToJson(const AudioDevice &device, long preferredBuffer, long granularity,
                       long sampleType);
bool descriptionFromJson(const Json &json, AudioDevice &device);

// the drivers' standing, kept in asio-drivers.json
struct DriverRecord
{
  enum class State
  {
    Isolated,  // crashed, hung or isolated by hand
    Vetted,    // passed the probe; description holds what it found
    Trusted,   // crashed in the probe, used anyway: neither tested nor isolated
  };

  std::string name;
  std::string clsid;
  Fingerprint fingerprint;
  State state{State::Vetted};
  std::string reason;  // "crashed in createBuffers", "isolated by hand"
  std::string date;
  uint32_t code{0};
  Operation operation{Operation::None};
  std::string module;
  Json description;  // vetted only

  Json toJson() const;
  static DriverRecord fromJson(const Json &json);
};

class DriverList
{
 public:
  // where a driver stands, for the fingerprint it has now
  enum class Standing
  {
    Unknown,          // no record, or one for another build of it
    Isolated,         // isolated, and not updated since
    UpdatedIsolated,  // isolated, but updated since: released, to be vetted again
    Vetted,           // passed the probe, as it is now
    Trusted,          // used without a test, as it is now
  };

  Standing standing(const std::string &name, const Fingerprint &fingerprint) const;
  const DriverRecord *find(const std::string &name) const;

  void isolate(const DriverIdentity &driver, const std::string &reason, uint32_t code,
               Operation operation, const std::string &module);
  void vet(const DriverIdentity &driver, Json description);
  void trust(const DriverIdentity &driver);
  // takes the driver's record away: it is tested again before its next use
  void allow(const std::string &name);

  Json toJson() const;
  void fromJson(const Json &json);

 private:
  DriverRecord &recordFor(const DriverIdentity &driver);
  std::vector<DriverRecord> records;
};

// what a guarded call caught while the standalone ran, for the window to put in front of the
// user (asio_driver.cpp raises it, the Windows frontend takes it from a timer)
struct DriverFailure
{
  DriverIdentity driver;
  Operation operation{Operation::None};
  std::string kind;  // "crash" or "hang"
  uint32_t code{0};
  std::string module;
  std::string message;  // the backend's own text, naming the driver
};

// a driver that misbehaves without crashing, for the window to offer isolating it: it keeps
// asking to be restarted, or keeps stopping (the backend has given its stream up in both), or
// it delivers no audio
struct DriverTrouble
{
  enum class Kind
  {
    ResetStorm,
    KeepsStopping,  // the reset storm, of restarts after its callbacks stopped
    NoAudio,
  };
  DriverIdentity driver;
  Kind kind{Kind::NoAudio};
  std::string message;  // the error the host shows for it, naming the driver
};

// the resets a driver asked for: more than limit within windowMs is a driver that keeps
// asking, whose stream is given up rather than opened again for ever. not thread safe
class ResetStorm
{
 public:
  static constexpr size_t limit{5};
  static constexpr int64_t windowMs{10000};

  // one more request, at this time in milliseconds; true once it is one too many
  bool request(int64_t nowMs);
  void clear();

 private:
  std::deque<int64_t> times;
};

// the journal, the driver list and the filter's paths for this process, in one place.
// open() once the settings folder is known, before any audio backend is made
class Guard
{
 public:
  // folder: where the standalone keeps its settings, UTF-8. reads the previous session's
  // record (and what the filter left), works out the verdict, and starts this session's
  void open(const std::string &folder);
  bool isOpen() const;
  const LaunchVerdict &verdict() const;

  // the journal
  void begin(Operation operation, const DriverIdentity &driver);
  void end();
  void streaming(const DriverIdentity &driver);
  void caught(Operation operation, const DriverIdentity &driver, const std::string &kind, uint32_t code,
              const std::string &module, const std::string &message);
  void forgetCaught();
  void endSession();
  // the user keeps using the driver the dirty exits were with: they are counted afresh
  void keepUsing(const std::string &name);

  // the driver list, saved on every change
  DriverList::Standing standing(const std::string &name, const Fingerprint &fingerprint);
  std::optional<DriverRecord> record(const std::string &name);
  void isolate(const DriverIdentity &driver, const std::string &reason, uint32_t code,
               Operation operation, const std::string &module);
  void vet(const DriverIdentity &driver, Json description);
  void trust(const DriverIdentity &driver);
  void allow(const std::string &name);

  // a driver was abandoned this session: asio is not used again until a restart
  bool anyAbandoned() const;
  std::optional<DriverFailure> takeFailure();
  bool failurePending() const;

  // a driver's trouble, until the window takes it: only for the error it goes with, so that
  // one left behind never answers another
  void troubled(DriverTrouble trouble);
  std::optional<DriverTrouble> takeTrouble(const std::string &message);

  // started in safe audio mode: no asio driver is loaded at launch
  bool safeMode{false};

  std::string folder() const;

 private:
  void writeJournal();
  void writeDrivers();

  mutable std::mutex lock;
  std::string base;
  JournalRecord current;
  LaunchVerdict launch;
  DriverList list;
  bool abandoned{false};
  std::optional<DriverFailure> failure;
  std::optional<DriverTrouble> trouble;
};

Guard &guard();

// writes content to path through a temporary file that is flushed and renamed over it.
// false if it could not be written
bool writeFileAtomically(const std::string &path, const std::string &content);
std::string readFile(const std::string &path);

#ifdef _WIN32
// the unhandled exception filter (top of this file): installed in wWinMain, before the
// plugin loads. it writes nothing until setFaultPaths() has said where
void installCrashFilter();
// faultFile: what the filter writes, read by Guard::open; dumpFolder: where its minidumps
// go, empty for none
void setFaultPaths(const std::wstring &faultFile, const std::wstring &dumpFolder);
// the driver DLLs the filter looks for on the stack: the registry's list (asio_registry.h),
// taken before any driver is loaded, so that the filter only compares paths
void setKnownDriverDlls(const std::vector<std::wstring> &dlls);
// the file name of the module this address is in; empty if none
std::string moduleOf(const void *address);
#endif
}  // namespace freeaudio::clap_wrapper::standalone::asio
