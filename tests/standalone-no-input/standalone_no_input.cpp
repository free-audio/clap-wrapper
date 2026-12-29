// A plugin without audio inputs gets a stream without an input, whatever the caller asks for.

#include "../../src/detail/standalone/standalone_host.h"

#include <cstdio>
#include <memory>

using namespace freeaudio::clap_wrapper::standalone;

namespace
{
// one input and one output; keeps the last request, and opens nothing
struct Backend : AudioBackend
{
  std::vector<AudioDevice> list;
  AudioStreamRequest requested;

  Backend()
  {
    AudioDevice in, out;
    in.id = in.name = "in";
    in.inputChannels = 2;
    out.id = out.name = "out";
    out.outputChannels = 2;
    list = {in, out};
  }
  std::string apiId() const override
  {
    return "test";
  }
  std::string apiDisplayName() const override
  {
    return "test";
  }
  const std::vector<AudioDevice> &devices() override
  {
    return list;
  }
  void refreshDevices() override
  {
  }
  std::string defaultInputDevice() override
  {
    return "in";
  }
  std::string defaultOutputDevice() override
  {
    return "out";
  }
  bool open(const AudioStreamRequest &request, AudioStreamInfo &, std::string &error) override
  {
    requested = request;
    error = "nothing to open";
    return false;
  }
  bool start(AudioStreamCallback &, std::string &) override
  {
    return false;
  }
  void stop() override
  {
  }
  bool isOpen() const override
  {
    return false;
  }
  bool isRunning() const override
  {
    return false;
  }
};

bool opens(uint32_t pluginInputs, const char *input)
{
  const auto hostOnHeap = std::make_unique<StandaloneHost>();  // too large for a stack
  auto &host = *hostOnHeap;
  auto backend = std::make_unique<Backend>();
  const auto &requested = backend->requested;
  host.audioBackend = std::move(backend);
  host.numAudioInputs = pluginInputs;
  host.numAudioOutputs = 1;
  host.startAudioThreadOn("in", 2, true, "out", 2, true, 48000);
  if (requested.inputDevice == input && requested.outputDevice == "out") return true;
  std::fprintf(stderr, "%u audio inputs: opened input '%s' and output '%s'\n", pluginInputs,
               requested.inputDevice.c_str(), requested.outputDevice.c_str());
  return false;
}
}  // namespace

int main()
{
  const bool without = opens(0, ""), with = opens(1, "in");
  return without && with ? 0 : 1;
}
