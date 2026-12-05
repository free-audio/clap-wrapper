#pragma once

/*
 * The standalone's audio, with no platform api in it: the devices a backend lists, and the
 * backend that lists them and runs a stream on them. One backend per audio api. A build
 * has the platform's own - CoreAudio on macOS, WASAPI on Windows, PipeWire and JACK on
 * Linux - or, built with CLAP_WRAPPER_STANDALONE_RTAUDIO, RtAudio's apis in their place.
 * Windows built with ASIO adds ASIO next to the native WASAPI: its own backend, or RtAudio's
 * with CLAP_WRAPPER_STANDALONE_ASIO_RTAUDIO.
 *
 * Nothing in here throws.
 */

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace freeaudio::clap_wrapper::standalone
{
struct AudioDevice
{
  // what the settings and the standalone features extension keep. stable across launches
  // and replugs where the platform has such an id: CoreAudio's device UID, the WASAPI
  // endpoint id, PipeWire's node name, JACK's client name. RtAudio's backends use
  // RtAudio's name
  std::string id;

  // for a menu: the device's own name, with no manufacturer in front of it
  std::string name;

  // what RtAudio called this device, so that settings saved by an RtAudio build still find
  // it: "Manufacturer: Name" on macOS, the endpoint's friendly name with WASAPI, the
  // node's description (RtAudio's pulse) with PipeWire, the client's name with JACK. empty
  // where RtAudio would not have listed it
  std::string legacyName;

  uint32_t inputChannels{0}, outputChannels{0};

  // one per channel where the device names its channels, empty where it does not;
  // channelName() fills the gaps
  std::vector<std::string> inputChannelNames, outputChannelNames;

  // ascending and without duplicates. a device that reports ranges lists the standard
  // rates inside them (sampleRatesFrom)
  std::vector<uint32_t> sampleRates;

  // the rate the device runs at now; 0 if unknown
  uint32_t currentSampleRate{0};

  // false for a device whose rate is not ours to set, such as a bluetooth device, whose
  // profile sets it: a stream on it runs at currentSampleRate
  bool sampleRateSettable{true};

  // the buffer sizes in frames the device accepts; both 0 where there is no way to tell
  uint32_t minBufferFrames{0}, maxBufferFrames{0};

  bool isDefaultInput{false}, isDefaultOutput{false};

  // a microphone: on macOS the built-in one, a bluetooth device's or an iPhone's; on
  // Windows an endpoint whose form factor is a microphone, headset or handset. one is
  // opened only when the user chose it, never as a default or a fallback: a built-in
  // microphone picks up the speakers beside it, and opening a bluetooth device's input
  // switches the whole device to its hands-free profile, for every application
  bool isMicrophone{false};
  bool isBluetooth{false};

  // hardware an instrument or a line is plugged into (usb, thunderbolt, firewire, pci,
  // avb): what a first run opens in place of a microphone
  bool isInterface{false};

  // devices in one non-zero clock domain run off one clock; 0 is unknown, not shared
  uint32_t clockDomain{0};

  // false: listed but not yet asked for its channels, rates and buffer sizes, as an ASIO
  // driver is until it is chosen, since asking means loading it. those fields are empty
  // until AudioBackend::describeDevice() fills them in, and the device counts as having
  // both directions
  bool described{true};

  // why it cannot be chosen, for a menu, which lists it all the same; empty if it can.
  // "isolated after a crash", "x64 driver, not usable in the ARM64 build"
  std::string unavailableReason;
};

// one of the drivers a backend loads, and its state, for a window that lists them: the
// ASIO backend's. the others have none
struct AudioDriverEntry
{
  std::string id;  // AudioDevice::id
  std::string name;
  std::string vendor, version, path;

  enum class State
  {
    NotTested,  // never loaded, or changed since it was
    Works,      // tested, and passed
    Isolated,   // crashed, hung, or isolated by hand: never loaded until allowed again
    NotUsable,  // cannot be loaded at all: another architecture, its DLL missing
  };
  State state{State::NotTested};

  // what the state rests on, for the user: "tested on 2026-12-03", "crashed in
  // createBuffers (access violation in x.dll) on 2026-12-03"
  std::string detail;
};

// the rates offered for a device that reports ranges: RtAudio's table plus 352.8 and
// 384 kHz
const std::vector<uint32_t> &standardSampleRates();

// a device's rate list from the ranges it reports, as CoreAudio does: a range of no width
// is that one rate, any other gives the standard rates inside it. ascending, unique
std::vector<uint32_t> sampleRatesFrom(const std::vector<std::pair<double, double>> &ranges);

// the name of a 0-based channel: the device's own, or "Input 3" / "Output 3"
std::string channelName(const AudioDevice &device, bool input, uint32_t channel);

// the device a saved or requested reference names, among those with channels in that
// direction or not described yet, and never one that cannot be chosen
// (AudioDevice::unavailableReason): by id, then by RtAudio's name (settings from before),
// then by display name. null if none
const AudioDevice *findDevice(const std::vector<AudioDevice> &devices, const std::string &reference,
                              bool input);

// the rates a stream on both could run at: the output's, narrowed to the input's. either
// may be null
std::vector<uint32_t> commonSampleRates(const AudioDevice *output, const AudioDevice *input);

// the rate a list of rates starts on: preferred (the stream's, or the one shown) when it is
// offered, else 44100, else 48000, else the first, rather than whatever comes first (4000
// on WASAPI). 0 for an empty list
uint32_t preferredSampleRate(const std::vector<uint32_t> &rates, uint32_t preferred);

// a choice of device channels for the plugin's main input or output: count adjacent
// channels from first, 0-based
struct AudioChannelChoice
{
  uint32_t first{0}, count{0};
  std::string title;  // "Profiler 2", "Profiler 3 + 4"
};

// what a device offers the plugin's main bus of this width in one direction: each channel
// for a mono input, adjacent pairs otherwise (1 + 2, 3 + 4, a last odd channel alone); one
// entry for a device with one channel. empty for a device without channels that way
std::vector<AudioChannelChoice> channelChoices(const AudioDevice &device, bool input,
                                               uint32_t busChannels);

// menu titles for these devices, in their order: the name, with " (2)", " (3)" after
// each repeat of a name
std::vector<std::string> deviceMenuTitles(const std::vector<const AudioDevice *> &devices);

// the input a launch with no saved settings opens in place of the system default: when
// the default input is a microphone, the interface with the most inputs. empty keeps the
// default, which the caller then checks for being a microphone itself
std::string preferredFirstRunInput(const std::vector<AudioDevice> &devices,
                                   const std::string &defaultInput);

struct AudioStreamRequest
{
  // AudioDevice::id; empty opens no such side
  std::string inputDevice, outputDevice;

  // 0-based device channels: the stream opens count channels from the first
  uint32_t inputFirstChannel{0}, inputChannels{0};
  uint32_t outputFirstChannel{0}, outputChannels{0};

  // 0 takes the device's current rate
  uint32_t sampleRate{0};

  // the size to ask the device for; 0 takes the backend's default
  uint32_t bufferFrames{0};
};

// what a started stream was granted, which can differ from the request
struct AudioStreamInfo
{
  uint32_t sampleRate{0};
  uint32_t bufferFrames{0};

  // no process() call ever has more frames than this; the plugin is activated with it
  uint32_t maxFramesPerCallback{0};

  uint32_t inputChannels{0}, outputChannels{0};

  // in frames, from the signal at the device to the buffer and back; 0 if unknown
  uint32_t inputLatency{0}, outputLatency{0};
  // the backend was told the latency, so that a 0 above is a known 0 (an ASIO driver whose
  // figure is the buffer alone); false keeps 0 meaning unknown
  bool inputLatencyKnown{false}, outputLatencyKnown{false};
};

// the latency the settings windows show beside the buffer size, in frames: what a sound
// takes from the input's connector to the output's, or with no input open from the
// plugin to the output's connector. inputLatency and outputLatency leave the blocks out
// (the standalone features' audio status keeps them so); here they are added back, one
// block to fill on the way in and one to play out on the way out, so that the total
// follows the buffer size as well as the devices. a device latency the backend could not
// tell (0, and not known) is left out, and the total is then the least it can be: shown as
// such, never hidden
struct AudioLatencyReadout
{
  uint32_t input{0};    // the input device's and its driver's, as the stream reports it
  uint32_t buffers{0};  // the blocks: two with an input, one without
  uint32_t output{0};   // the output device's and its driver's
  uint32_t total{0};
  bool roundTrip{false};  // an input is open: input to output, rather than the output alone
  bool inputUnknown{false}, outputUnknown{false};  // a direction in use reported no latency

  // the total is a lower bound: a device latency in it is not known
  bool atLeast() const
  {
    return inputUnknown || outputUnknown;
  }
};

inline AudioLatencyReadout latencyReadoutOf(const AudioStreamInfo &stream)
{
  AudioLatencyReadout readout;
  readout.roundTrip = stream.inputChannels > 0;
  readout.input = readout.roundTrip ? stream.inputLatency : 0;
  readout.output = stream.outputChannels > 0 ? stream.outputLatency : 0;
  readout.inputUnknown = readout.roundTrip && readout.input == 0 && !stream.inputLatencyKnown;
  readout.outputUnknown = stream.outputChannels > 0 && readout.output == 0 && !stream.outputLatencyKnown;
  readout.buffers = stream.bufferFrames * (readout.roundTrip ? 2u : 1u);
  readout.total = readout.input + readout.buffers + readout.output;
  return readout;
}

inline double millisecondsOf(uint32_t frames, uint32_t sampleRate)
{
  return sampleRate > 0 ? 1000.0 * static_cast<double>(frames) / static_cast<double>(sampleRate) : 0.0;
}

class AudioStreamCallback
{
 public:
  virtual ~AudioStreamCallback() = default;

  // [audio-thread] one pointer per opened channel, in channel order, each holding frames
  // samples of non-interleaved float. every output sample has to be written. inputs is
  // null with no input open, outputs with no output
  virtual void process(const float *const *inputs, uint32_t inputChannels, float *const *outputs,
                       uint32_t outputChannels, uint32_t frames) = 0;
};

enum class AudioBackendEvent
{
  // the running stream stopped on its own: a device went away, or another application
  // changed its format. the message says what
  StreamStopped,

  // the running stream stopped, as with StreamStopped, for a reason opening it again would
  // not cure: an ASIO driver that keeps asking to be restarted. the host shows the message
  // and leaves the stream closed until the user opens it
  StreamGivenUp,

  // another application changed the rate of a device the stream runs on. the stream has
  // stopped, as with StreamStopped; the host opens it again at once at the device's new
  // rate, rather than taking the device back
  RateChanged,

  // the driver wants the stream closed and opened again as it was: an ASIO driver whose
  // own control panel changed the buffer size or the rate. the backend has closed it, or,
  // where closesStreamOnReset() is false, leaves that to the host, on the main thread
  ResetRequested,

  // a device came or went, a default device changed, or a device's rates or channels
  // changed. the host calls refreshDevices() for it, on the main thread. several in a row
  // are taken as one
  DevicesChanged,
};

class AudioBackend
{
 public:
  virtual ~AudioBackend() = default;

  // RtAudio's api names, which settings files and plugins already hold: "core", "wasapi",
  // "asio", "alsa", "pulse", "jack"; and "pipewire" and "wasapi-exclusive", which RtAudio
  // does not have
  virtual std::string apiId() const = 0;
  virtual std::string apiDisplayName() const = 0;

  // [main-thread] the devices, as listed when first asked and again by the first call
  // after refreshDevices(), never in between: the host holds on to them between its
  // calls. listing may be costly - RtAudio's ASIO loads every driver to do it - so it is
  // not done more often than that
  virtual const std::vector<AudioDevice> &devices() = 0;
  // [main-thread] the host calls it after a DevicesChanged event
  virtual void refreshDevices() = 0;

  // [main-thread] the system's default devices' ids; empty if there is none
  virtual std::string defaultInputDevice() = 0;
  virtual std::string defaultOutputDevice() = 0;

  // [main-thread] stops and closes any stream, then opens this one without starting it,
  // and says what it was granted, so that the plugin can be activated for that before
  // the first process() call. on failure nothing is left open and error says why, in
  // words for the user
  virtual bool open(const AudioStreamRequest &request, AudioStreamInfo &granted, std::string &error) = 0;

  // [main-thread] starts the open stream: process() calls begin. on failure the stream
  // is closed and error says why
  virtual bool start(AudioStreamCallback &callback, std::string &error) = 0;

  // [main-thread] stops and closes the stream, open or running, or one that stopped on
  // its own. no process() call runs once it returns
  virtual void stop() = 0;

  // [main-thread] open() succeeded and stop() has not been called since; also true for a
  // stream that stopped on its own until stop()
  virtual bool isOpen() const = 0;
  // [main-thread] process() calls are being made, or are about to be
  virtual bool isRunning() const = 0;

  // one device serves both directions, as an ASIO driver does: an input and an output
  // of different devices cannot be opened together
  virtual bool sharesOneDevice() const
  {
    return false;
  }

  // the driver's own settings window, which ASIO drivers have; shown only while a stream
  // is open on the driver
  virtual bool hasControlPanel() const
  {
    return false;
  }
  virtual bool showControlPanel()
  {
    return false;
  }

  // whether the backend closes the stream itself before it raises ResetRequested, as
  // RtAudio does from a thread of its own; false leaves it to the host, which then closes it
  // on the main thread, never inside the driver's own call
  virtual bool closesStreamOnReset() const
  {
    return true;
  }

  // [main-thread] asks a device devices() listed undescribed (AudioDevice::described) for
  // what it left out, and fills it in there: loading a driver if it has to, which may take
  // a while. false with a message for the user, naming the device, where it cannot. true
  // for a device that is described already
  virtual bool describeDevice(const std::string &id, std::string &error)
  {
    (void)id;
    (void)error;
    return true;
  }

  // [main-thread] the drivers this backend loads, and their state; empty for a backend
  // without (all but ASIO)
  virtual std::vector<AudioDriverEntry> drivers()
  {
    return {};
  }

  // [main-thread] isolates a driver, which is then never loaded, or allows it again, which
  // has it tested again before its next use. false for an id that is not a driver
  virtual bool setDriverIsolated(const std::string &id, bool isolated)
  {
    (void)id;
    (void)isolated;
    return false;
  }

  // [main-thread] tests a driver now, out of harm's way, whatever its state, and says how it
  // went in words for the user. true if it passed
  virtual bool testDriver(const std::string &id, std::string &result)
  {
    (void)id;
    (void)result;
    return false;
  }

  // [main-thread] uses a driver that crashed while being tested all the same: it is
  // allowed, and not tested again until it changes
  virtual bool trustDriver(const std::string &id)
  {
    (void)id;
    return false;
  }

  // [any-thread] set by the host before anything else is called; called from whichever
  // thread noticed, so its handler hops to the main thread itself
  std::function<void(AudioBackendEvent, const std::string &)> onEvent;
};

struct AudioApi
{
  std::string id;
  std::string name;
};

// the audio apis this build has, the default first
std::vector<AudioApi> audioApis();

// a backend for one of them. an empty or unknown id gives the default. null only for a
// build with no audio api at all
std::unique_ptr<AudioBackend> createAudioBackend(const std::string &apiId);

}  // namespace freeaudio::clap_wrapper::standalone
