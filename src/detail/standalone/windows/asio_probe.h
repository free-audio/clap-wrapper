#pragma once

/*
 * A driver's first contact with the standalone, out of harm's way: the standalone runs
 * itself as a child process with --asio-probe, which loads the driver, describes it, runs
 * it for a second with silence and releases it, and writes what it found to a file. A
 * driver that crashes or hangs there takes the child down, not the standalone.
 *
 *   <standalone> --asio-probe <name> --clsid <clsid> --dll <path> --rate <hz> --buffer <frames>
 *                --out <file>
 *
 * The child exits with 0 when the driver passed, 2 when it failed cleanly (unplugged, in use:
 * the report says why), 3 when a call into it did not return in time, and with the
 * exception's code (0xC0000005, ...) when it crashed. The parent waits up to 15 seconds and
 * kills a child that takes longer. The parent must not hold the driver while the child
 * runs: many drivers take one client only.
 *
 * Windows only. Nothing in here throws.
 */

#include <cstdint>
#include <string>
#include <vector>

#include "asio_guard.h"

namespace freeaudio::clap_wrapper::standalone::asio
{
struct ProbeResult
{
  enum class Outcome
  {
    Passed,
    Failed,   // cleanly, with the driver's message: not isolated
    Crashed,  // exitCode is the exception's
    Hung,
    NotRun,  // the child could not be started; the caller describes in process
  };
  Outcome outcome{Outcome::NotRun};

  uint32_t exitCode{0};
  std::string error;                     // the driver's message, for Failed
  std::string module;                    // where a crash happened, where the child's filter could tell
  Operation operation{Operation::None};  // the call in flight when it crashed or hung

  Json description;  // descriptionToJson(), for Passed
  uint64_t callbacks{0};
  uint32_t sampleRate{0}, bufferFrames{0};
  uint32_t inputLatency{0}, outputLatency{0};

  // what happened, in words for the user, naming the driver
  std::string summary(const std::string &driverName) const;
};

// runs the probe on this driver in a child process and waits for it. rate and frames 0 take
// the driver's own
ProbeResult runProbe(const DriverIdentity &driver, uint32_t sampleRate, uint32_t bufferFrames);

// in the child: with --asio-probe among the arguments, probes and returns the exit code
// for the process; -1 without, and the standalone starts as it would
int mainAsioProbe(const std::vector<std::string> &args);
}  // namespace freeaudio::clap_wrapper::standalone::asio
