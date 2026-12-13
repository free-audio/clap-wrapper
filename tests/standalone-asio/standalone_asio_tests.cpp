/*
 * Unit tests of the standalone's ASIO backend, the parts without a driver in them. A plain
 * executable: each check that fails prints where, and the exit code is the number of them.
 */

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "detail/standalone/windows/asio_formats.h"
#include "detail/standalone/windows/asio_guard.h"
#include "detail/standalone/windows/asio_json.h"
#include "detail/standalone/windows/asio_registry.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

using namespace freeaudio::clap_wrapper::standalone;
using namespace freeaudio::clap_wrapper::standalone::asio;

namespace
{
int failures{0};
int checks{0};

#define CHECK(condition)                                                  \
  do                                                                      \
  {                                                                       \
    ++checks;                                                             \
    if (!(condition))                                                     \
    {                                                                     \
      ++failures;                                                         \
      std::printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
    }                                                                     \
  } while (false)

const long pcmTypes[]{Int16MSB,   Int24MSB,   Int32MSB,   Float32MSB, Float64MSB, Int32MSB16,
                      Int32MSB18, Int32MSB20, Int32MSB24, Int16LSB,   Int24LSB,   Int32LSB,
                      Float32LSB, Float64LSB, Int32LSB16, Int32LSB18, Int32LSB20, Int32LSB24};

int validBits(long type)
{
  switch (type)
  {
    case Int16MSB:
    case Int16LSB:
    case Int32MSB16:
    case Int32LSB16:
      return 16;
    case Int32MSB18:
    case Int32LSB18:
      return 18;
    case Int32MSB20:
    case Int32LSB20:
      return 20;
    case Int24MSB:
    case Int24LSB:
    case Int32MSB24:
    case Int32LSB24:
      return 24;
    case Int32MSB:
    case Int32LSB:
      return 32;
    default:
      return 0;  // float
  }
}

void testFormats()
{
  const std::vector<float> source{0.f, 0.5f, -0.5f, 0.25f, -1.f, 0.999f, -0.123456f, 0.0001f};
  const auto frames{static_cast<uint32_t>(source.size())};

  for (auto type : pcmTypes)
  {
    CHECK(bytesPerSample(type) > 0);
    CHECK(!isDsd(type));
    std::vector<uint8_t> buffer(bytesPerSample(type) * frames + 8, 0xee);
    fromFloat(type, source.data(), buffer.data(), frames);
    // nothing past the samples is touched
    CHECK(buffer[bytesPerSample(type) * frames] == 0xee);

    std::vector<float> back(frames);
    toFloat(type, buffer.data(), back.data(), frames);
    const auto bits{validBits(type)};
    const double step{bits ? 1.0 / std::pow(2.0, bits - 1) : 1e-7};
    for (uint32_t i = 0; i < frames; ++i)
    {
      if (std::fabs(back[i] - source[i]) > step)
      {
        std::printf("  %s: %f came back as %f\n", sampleTypeName(type), source[i], back[i]);
        CHECK(false);
      }
    }
  }

  // clipping: +1 and beyond is the largest value, never a wrap to the smallest
  for (auto type : pcmTypes)
  {
    if (!validBits(type)) continue;
    const float loud[]{1.f, 2.f, -2.f, NAN};
    std::vector<uint8_t> buffer(bytesPerSample(type) * 4);
    fromFloat(type, loud, buffer.data(), 4);
    float back[4];
    toFloat(type, buffer.data(), back, 4);
    // the largest value; 32 bits of it round to 1.0 as a float
    CHECK(back[0] > 0.99f && back[0] <= 1.f);
    CHECK(back[1] > 0.99f && back[1] <= 1.f);
    CHECK(back[2] == -1.f);
    CHECK(back[3] == 0.f);
  }

  // the byte orders, by hand
  {
    const float half{0.5f};
    uint8_t lsb[3], msb[3];
    fromFloat(Int24LSB, &half, lsb, 1);
    fromFloat(Int24MSB, &half, msb, 1);
    CHECK(lsb[0] == 0x00 && lsb[1] == 0x00 && lsb[2] == 0x40);
    CHECK(msb[0] == 0x40 && msb[1] == 0x00 && msb[2] == 0x00);

    uint8_t low24[4];
    fromFloat(Int32LSB24, &half, low24, 1);
    CHECK(low24[0] == 0x00 && low24[1] == 0x00 && low24[2] == 0x40 && low24[3] == 0x00);

    const float minusHalf{-0.5f};
    fromFloat(Int32LSB16, &minusHalf, low24, 1);
    // -16384 in 16 bits, sign extended through the container
    CHECK(low24[0] == 0x00 && low24[1] == 0xc0 && low24[2] == 0xff && low24[3] == 0xff);
    float back{0};
    toFloat(Int32LSB16, low24, &back, 1);
    CHECK(back == -0.5f);

    uint8_t floatMsb[4];
    fromFloat(Float32MSB, &half, floatMsb, 1);
    CHECK(floatMsb[0] == 0x3f && floatMsb[1] == 0x00 && floatMsb[2] == 0x00 && floatMsb[3] == 0x00);

    // the big-endian containers of 16 to 24 valid bits: the high byte first, the sample in
    // the low bits, and -0.5 sign extended through the container
    const struct
    {
      long type;
      uint8_t half[4], minusHalf[4];
    } msbCases[]{
        {Int32MSB16, {0x00, 0x00, 0x40, 0x00}, {0xff, 0xff, 0xc0, 0x00}},
        {Int32MSB18, {0x00, 0x01, 0x00, 0x00}, {0xff, 0xff, 0x00, 0x00}},
        {Int32MSB20, {0x00, 0x04, 0x00, 0x00}, {0xff, 0xfc, 0x00, 0x00}},
        {Int32MSB24, {0x00, 0x40, 0x00, 0x00}, {0xff, 0xc0, 0x00, 0x00}},
    };
    for (const auto &msbCase : msbCases)
    {
      uint8_t bytes[4];
      fromFloat(msbCase.type, &half, bytes, 1);
      CHECK(std::memcmp(bytes, msbCase.half, 4) == 0);
      toFloat(msbCase.type, bytes, &back, 1);
      CHECK(back == 0.5f);
      fromFloat(msbCase.type, &minusHalf, bytes, 1);
      CHECK(std::memcmp(bytes, msbCase.minusHalf, 4) == 0);
      toFloat(msbCase.type, bytes, &back, 1);
      CHECK(back == -0.5f);
    }
  }

  for (long dsd :
       {static_cast<long>(DSDInt8LSB1), static_cast<long>(DSDInt8MSB1), static_cast<long>(DSDInt8NER8)})
  {
    CHECK(isDsd(dsd));
    CHECK(bytesPerSample(dsd) == 0);
  }
  CHECK(bytesPerSample(99) == 0);
  CHECK(std::string{sampleTypeName(Int32LSB)} == "Int32LSB");
}

void testBufferSizes()
{
  // powers of two between min and max
  CHECK(chooseBufferSize(32, 2048, 256, -1, 128) == 128);
  CHECK(chooseBufferSize(32, 2048, 256, -1, 100) == 128);
  CHECK(chooseBufferSize(64, 2048, 256, -1, 16) == 64);
  CHECK(chooseBufferSize(64, 1024, 256, -1, 4096) == 1024);
  // a granularity
  CHECK(chooseBufferSize(48, 480, 96, 48, 100) == 144);
  CHECK(chooseBufferSize(48, 480, 96, 48, 1000) == 480);
  // one size only
  CHECK(chooseBufferSize(256, 256, 256, 0, 64) == 256);
  // a range with granularity 0: any size in it, as some drivers give it
  CHECK(chooseBufferSize(64, 1024, 512, 0, 64) == 64);
  CHECK(chooseBufferSize(45, 1440, 45, 0, 256) == 256);
  CHECK(chooseBufferSize(256, 4096, 960, 0, 128) == 256);
  // nothing asked: the preferred
  CHECK(chooseBufferSize(32, 2048, 256, -1, 0) == 256);

  // after a reset: the preferred size unchanged keeps the size that ran (a panel opened and
  // closed), a changed one is the user's choice in the panel
  CHECK(bufferSizeAfterReset(64, 2048, 512, 8, 128, 512) == 128);
  CHECK(bufferSizeAfterReset(64, 2048, 256, 8, 128, 512) == 256);
  // not after a reset
  CHECK(bufferSizeAfterReset(64, 2048, 256, 8, 128, 0) == 128);
  // a driver of one size, which changed it in its panel
  CHECK(bufferSizeAfterReset(960, 960, 960, 0, 960, 480) == 960);
}

void testMessages()
{
  CHECK(plausibleMessage("Hardware not present"));
  CHECK(plausibleMessage("Ger\xe4t nicht gefunden"));
  CHECK(!plausibleMessage(""));
  // freed memory, as a driver whose device was unplugged gave it: float samples
  CHECK(!plausibleMessage("\x86 \x9a>\xd9\xces\xbf\xb0\x9c>?\x91s\xbf"));
  CHECK(!plausibleMessage("ok\x01"));
  // freed memory that reads as text: it runs past the 124 bytes a message may have
  const std::string runOn(127, 'x');
  CHECK(!plausibleMessage(runOn.c_str()));
  CHECK(plausibleMessage(std::string(123, 'x').c_str()));
}

void testLatencyReadout()
{
  AudioStreamInfo stream;
  stream.sampleRate = 48000;
  stream.bufferFrames = 480;
  stream.inputChannels = 1;
  stream.outputChannels = 2;

  // a 0 nobody vouches for is unknown, and the total a lower bound
  auto readout{latencyReadoutOf(stream)};
  CHECK(readout.roundTrip);
  CHECK(readout.total == 960);
  CHECK(readout.inputUnknown && readout.outputUnknown && readout.atLeast());

  // a driver whose figure is its buffer alone: a known 0
  stream.outputLatency = 480;
  stream.inputLatencyKnown = true;
  stream.outputLatencyKnown = true;
  readout = latencyReadoutOf(stream);
  CHECK(!readout.inputUnknown && !readout.outputUnknown && !readout.atLeast());
  CHECK(readout.total == 1440);

  // only the direction with no figure is unknown
  stream.inputLatencyKnown = false;
  readout = latencyReadoutOf(stream);
  CHECK(readout.inputUnknown && !readout.outputUnknown && readout.atLeast());

  // no input open: its latency is not part of it, known or not
  stream.inputChannels = 0;
  readout = latencyReadoutOf(stream);
  CHECK(!readout.roundTrip && !readout.atLeast());
  CHECK(readout.total == 960);
}

void testResetStorm()
{
  ResetStorm storm;
  // five within ten seconds are a driver asking now and then; the sixth is one too many
  for (int i = 0; i < 5; ++i) CHECK(!storm.request(1000 + i * 1000));
  CHECK(storm.request(6000));

  // spread out, they never are
  storm.clear();
  for (int i = 0; i < 20; ++i) CHECK(!storm.request(int64_t{i} * 2500));

  // an open the user made starts the count afresh
  storm.clear();
  for (int i = 0; i < 5; ++i) storm.request(100 + i);
  storm.clear();
  CHECK(!storm.request(200));
}

void testNames()
{
  CHECK(legacyDriverName("Some Driver v2") == "Some Driver v2");
  // 31 characters fit RtAudio's 32 with the terminator; 32 do not
  const std::string thirtyOne(31, 'a'), thirtyTwo(32, 'b');
  CHECK(legacyDriverName(thirtyOne) == thirtyOne);
  CHECK(legacyDriverName(thirtyTwo) == std::string(28, 'b') + "...");
  CHECK(legacyDriverName("Some Card USB ASIO Driver For Something Long") ==
        "Some Card USB ASIO Driver Fo...");

  std::vector<DriverEntry> drivers(3);
  drivers[0].name = "Same";
  drivers[1].name = "Other";
  drivers[2].name = "Same";
  makeNamesUnique(drivers);
  CHECK(drivers[0].name == "Same");
  CHECK(drivers[1].name == "Other");
  CHECK(drivers[2].name == "Same (2)");
}

void testMachines()
{
  CHECK(machineMismatch(machineAmd64, false, machineAmd64, machineAmd64).empty());
  CHECK(machineMismatch(machineArm64, false, machineArm64, machineArm64).empty());
  CHECK(machineMismatch(machineArm64, false, machineArm64, machineAmd64) ==
        "x64 driver, not usable in the ARM64 build");
  CHECK(!machineMismatch(machineAmd64, false, machineAmd64, machineArm64).empty());
  // x64 on ARM64 Windows: an ARM64X driver may load
  CHECK(machineMismatch(machineAmd64, false, machineArm64, machineArm64).empty());
  // ARM64EC loads both
  CHECK(machineMismatch(machineAmd64, true, machineArm64, machineAmd64).empty());
  CHECK(machineMismatch(machineAmd64, true, machineArm64, machineArm64).empty());
  CHECK(!machineMismatch(machineAmd64, false, machineAmd64, machineI386).empty());
  CHECK(!machineMismatch(machineAmd64, false, machineAmd64, 0).empty());

  // a made-up PE header
  std::vector<uint8_t> image(512, 0);
  image[0] = 'M';
  image[1] = 'Z';
  image[0x3c] = 0x80;
  std::memcpy(image.data() + 0x80, "PE\0\0", 4);
  image[0x84] = 0x64;
  image[0x85] = 0xaa;
  CHECK(peMachine(image.data(), image.size()) == machineArm64);
  image[0x84] = 0x64;
  image[0x85] = 0x86;
  CHECK(peMachine(image.data(), image.size()) == machineAmd64);
  image[0x80] = 'X';
  CHECK(peMachine(image.data(), image.size()) == 0);
  CHECK(peMachine(image.data(), 16) == 0);
}

void testJson()
{
  auto object{Json::object()};
  object.set("name", "Driver \"quoted\" \\ tab\t");
  object.set("count", 3);
  object.set("big", static_cast<uint64_t>(133497657600000000ull));
  object.set("flag", true);
  auto list{Json::array()};
  list.push(1);
  list.push("two");
  object.set("list", list);
  const auto back{Json::parse(object.dump())};
  CHECK(back["name"].asString() == "Driver \"quoted\" \\ tab\t");
  CHECK(back["count"].asInt() == 3);
  CHECK(static_cast<uint64_t>(back["big"].asNumber()) == 133497657600000000ull);
  CHECK(back["flag"].asBool());
  CHECK(back["list"].elements().size() == 2);
  CHECK(back["list"].elements()[1].asString() == "two");
  CHECK(back["missing"].isNull());
  CHECK(Json::parse("{\"a\": ").isNull());
  CHECK(Json::parse("").isNull());
  CHECK(Json::parse("{} trailing").isNull());
  CHECK(Json::parse("{\"u\": \"\\u00e4\"}")["u"].asString() == "\xc3\xa4");
}

DriverIdentity identity(const std::string &name, const std::string &version = "1.0.0.0")
{
  DriverIdentity res;
  res.name = name;
  res.clsid = "{00000000-0000-0000-0000-000000000001}";
  res.dll = "C:\\drivers\\" + name + ".dll";
  res.fingerprint.fileVersion = version;
  res.fingerprint.company = "Vendor";
  res.fingerprint.size = 1234;
  res.fingerprint.writeTime = 5678;
  return res;
}

void testAttribution()
{
  // a clean session: nothing
  JournalRecord clean;
  CHECK(attribute(clean).kind == LaunchVerdict::Kind::Nothing);

  // dirty, nothing in flight: not asio's
  JournalRecord dirty;
  dirty.clean = false;
  CHECK(attribute(dirty).kind == LaunchVerdict::Kind::Nothing);

  // dirty during a driver call: the driver
  auto during{dirty};
  during.inFlight = Operation::CreateBuffers;
  during.driver = identity("A");
  during.dirtyDriver = "A";
  during.faultCount = 1;
  auto verdict{attribute(during)};
  CHECK(verdict.kind == LaunchVerdict::Kind::DriverFault);
  CHECK(verdict.operation == Operation::CreateBuffers);
  CHECK(verdict.driver.name == "A");
  CHECK(!verdict.isolated);

  // dirty while streaming, elsewhere: maybe
  auto streaming{during};
  streaming.inFlight = Operation::Streaming;
  CHECK(attribute(streaming).kind == LaunchVerdict::Kind::MaybeDriver);

  // ... in the driver's dll: the driver
  auto inDll{streaming};
  inDll.faultInDriver = true;
  CHECK(attribute(inDll).kind == LaunchVerdict::Kind::DriverFault);
  CHECK(!attribute(inDll).isolated);

  // ... the second time in a row with its evidence: the driver, isolated
  auto twiceInDll{inDll};
  twiceInDll.faultCount = 2;
  verdict = attribute(twiceInDll);
  CHECK(verdict.kind == LaunchVerdict::Kind::DriverFault);
  CHECK(verdict.isolated);
  auto twiceDuring{during};
  twiceDuring.faultCount = 2;
  CHECK(attribute(twiceDuring).isolated);

  // ... twice in a row without any: never isolated, but asked
  auto twice{streaming};
  twice.faultCount = 0;
  twice.unexplainedCount = 2;
  verdict = attribute(twice);
  CHECK(verdict.kind == LaunchVerdict::Kind::RepeatedUnexplained);
  CHECK(!verdict.isolated);
  // with another driver before: the first time
  auto other{twice};
  other.dirtyDriver = "B";
  CHECK(attribute(other).kind == LaunchVerdict::Kind::MaybeDriver);

  // a caught crash, even in a session that then ended cleanly
  JournalRecord caught;
  caught.caught = true;
  caught.caughtKind = "crash";
  caught.caughtCode = 0xC0000005;
  caught.caughtOperation = Operation::Start;
  caught.caughtDriver = identity("B");
  verdict = attribute(caught);
  CHECK(verdict.kind == LaunchVerdict::Kind::DriverFault);
  CHECK(verdict.caught && verdict.code == 0xC0000005 && verdict.driver.name == "B");

  // the journal's own text round trip
  const auto back{JournalRecord::fromJson(Json::parse(twice.toJson().dump()))};
  CHECK(!back.clean && back.inFlight == Operation::Streaming && back.driver.name == "A" &&
        back.unexplainedCount == 2 && back.faultCount == 0 &&
        back.driver.fingerprint == twice.driver.fingerprint);
  CHECK(JournalRecord::fromJson(Json{}).clean);

  // what the filter writes
  JournalRecord merged;
  mergeFaultText(merged, "code\t0xC0000005\nmodule\tdriver.dll\ninDriver\t1\ndump\tC:\\d\\crash.dmp\n");
  CHECK(merged.faulted && merged.faultCode == 0xC0000005 && merged.faultModule == "driver.dll" &&
        merged.faultInDriver && merged.dumpPath == "C:\\d\\crash.dmp");

  CHECK(exceptionName(0xC0000005) == "access violation");
  CHECK(operationNamed(operationName(Operation::DisposeBuffers)) == Operation::DisposeBuffers);
}

void testDriverList()
{
  DriverList list;
  const auto a{identity("A")};
  CHECK(list.standing("A", a.fingerprint) == DriverList::Standing::Unknown);

  list.isolate(a, "crashed in init", 0xC0000005, Operation::Init, "a.dll");
  CHECK(list.standing("A", a.fingerprint) == DriverList::Standing::Isolated);
  // updated since: released
  CHECK(list.standing("A", identity("A", "1.0.1.0").fingerprint) ==
        DriverList::Standing::UpdatedIsolated);

  list.allow("A");
  CHECK(list.standing("A", a.fingerprint) == DriverList::Standing::Unknown);

  AudioDevice device;
  device.inputChannels = 2;
  device.outputChannels = 8;
  device.outputChannelNames = {"Out 1", "Out 2"};
  device.sampleRates = {44100, 48000};
  device.currentSampleRate = 48000;
  device.minBufferFrames = 32;
  device.maxBufferFrames = 2048;
  list.vet(a, descriptionToJson(device, 256, -1, Int32LSB));
  CHECK(list.standing("A", a.fingerprint) == DriverList::Standing::Vetted);
  // vetted for this version only
  CHECK(list.standing("A", identity("A", "2.0.0.0").fingerprint) == DriverList::Standing::Unknown);

  DriverList reread;
  reread.fromJson(Json::parse(list.toJson().dump()));
  const auto *record{reread.find("A")};
  CHECK(record != nullptr);
  AudioDevice cached;
  cached.described = false;
  CHECK(record && descriptionFromJson(record->description, cached));
  CHECK(cached.described && cached.inputChannels == 2 && cached.outputChannels == 8 &&
        cached.outputChannelNames.size() == 2 && cached.sampleRates.size() == 2 &&
        cached.currentSampleRate == 48000 && cached.maxBufferFrames == 2048);

  reread.trust(identity("B"));
  CHECK(reread.standing("B", identity("B").fingerprint) == DriverList::Standing::Trusted);

  // a real FILETIME, which a double cannot hold exactly, survives the file
  Fingerprint written;
  written.size = 29184;
  written.writeTime = 134408432512044233ull;
  const auto back{Fingerprint::fromJson(Json::parse(written.toJson().dump()))};
  CHECK(back == written);
}

std::string temporaryFolder()
{
#ifdef _WIN32
  char base[MAX_PATH];
  ::GetTempPathA(MAX_PATH, base);
  std::string folder{std::string{base} + "asio-tests-" + std::to_string(::GetCurrentProcessId())};
  ::CreateDirectoryA(folder.c_str(), nullptr);
#else
  std::string folder{"/tmp/asio-tests-" + std::to_string(::getpid())};
  std::string command{"mkdir -p " + folder};
  if (std::system(command.c_str()) != 0) return {};
#endif
  return folder;
}

void testJournalAcrossLaunches()
{
  const auto folder{temporaryFolder()};
  CHECK(!folder.empty());
  const auto journal{folder + "/asio-journal.json"};

  // a session that died while A streamed
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::Nothing);
    g.streaming(identity("A"));
  }
  // next launch: maybe A, once
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::MaybeDriver);
    CHECK(g.verdict().driver.name == "A");
    g.streaming(identity("A"));
  }
  // and again: asked, not isolated (the user ending it from the task manager looks the same)
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::RepeatedUnexplained);
    CHECK(!g.verdict().isolated);
    CHECK(g.standing("A", identity("A").fingerprint) != DriverList::Standing::Isolated);
    // kept: the count starts again, and the next such exit is the first
    g.keepUsing("A");
    g.streaming(identity("A"));
  }
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::MaybeDriver);
    g.begin(Operation::Start, identity("A"));
  }
  // in a call into A, after an exit without evidence: the first with it, not isolated
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::DriverFault);
    CHECK(!g.verdict().isolated);
    g.streaming(identity("A"));
  }
  // one without in between neither counts nor breaks the run
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::MaybeDriver);
    g.begin(Operation::Stop, identity("A"));
  }
  // the second with evidence: A, isolated
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::DriverFault);
    CHECK(g.verdict().isolated);
    CHECK(g.standing("A", identity("A").fingerprint) == DriverList::Standing::Isolated);
    g.endSession();
  }
  // a clean session ends the run
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::Nothing);
    g.begin(Operation::Init, identity("C"));
  }
  // died inside init: C, not isolated yet
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::DriverFault);
    CHECK(g.verdict().operation == Operation::Init);
    CHECK(!g.verdict().isolated);
    g.caught(Operation::Start, identity("C"), "hang", 0, {}, "stopped responding");
    CHECK(g.anyAbandoned());
    CHECK(g.failurePending());
    const auto failure{g.takeFailure()};
    CHECK(failure && failure->kind == "hang");
    CHECK(!g.failurePending());
    g.endSession();
  }
  // a caught hang nobody answered: C, though the session ended cleanly
  {
    Guard g;
    g.open(folder);
    CHECK(g.verdict().kind == LaunchVerdict::Kind::DriverFault);
    CHECK(g.verdict().caught && g.verdict().caughtKind == "hang");
    g.endSession();
  }
  // the filter's file is read once
  {
    writeFileAtomically(folder + "/asio-fault.txt", "code\t0xC0000005\nmodule\tc.dll\ninDriver\t1\n");
    Guard g;
    g.open(folder);
    g.streaming(identity("D"));
  }
  {
    writeFileAtomically(folder + "/asio-fault.txt", "code\t0xC0000005\nmodule\td.dll\ninDriver\t1\n");
    Guard g;
    g.open(folder);
    // streaming D, and the fault in a driver's DLL: D
    CHECK(g.verdict().kind == LaunchVerdict::Kind::DriverFault);
    CHECK(g.verdict().module == "d.dll");
    g.endSession();
  }
  CHECK(readFile(folder + "/asio-fault.txt").empty());
  CHECK(!readFile(journal).empty());
}

#ifdef _WIN32
void testRegistry()
{
  // a driver list of our own under HKCU, read the way the SDK reads HKLM
  const std::wstring root{L"Software\\clap-wrapper-asio-tests"};
  HKEY key{nullptr};
  ::RegCreateKeyExW(HKEY_CURRENT_USER, (root + L"\\ASIO\\Key Name").c_str(), 0, nullptr, 0,
                    KEY_ALL_ACCESS, nullptr, &key, nullptr);
  const std::wstring clsid{L"{11111111-2222-3333-4444-555555555555}"};
  ::RegSetValueExW(key, L"CLSID", 0, REG_SZ, reinterpret_cast<const BYTE *>(clsid.c_str()),
                   static_cast<DWORD>((clsid.size() + 1) * sizeof(wchar_t)));
  const std::wstring description{L"A Test Driver With A Description Longer Than 31"};
  ::RegSetValueExW(key, L"description", 0, REG_SZ, reinterpret_cast<const BYTE *>(description.c_str()),
                   static_cast<DWORD>((description.size() + 1) * sizeof(wchar_t)));
  ::RegCloseKey(key);

  // the dll is kernel32, which exists and is of this process's machine
  ::RegCreateKeyExW(HKEY_CURRENT_USER, (root + L"\\CLSID\\" + clsid + L"\\InprocServer32").c_str(), 0,
                    nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
  const std::wstring dll{L"%SystemRoot%\\System32\\kernel32.dll"};
  ::RegSetValueExW(key, nullptr, 0, REG_EXPAND_SZ, reinterpret_cast<const BYTE *>(dll.c_str()),
                   static_cast<DWORD>((dll.size() + 1) * sizeof(wchar_t)));
  const std::wstring threading{L"Apartment"};
  ::RegSetValueExW(key, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE *>(threading.c_str()),
                   static_cast<DWORD>((threading.size() + 1) * sizeof(wchar_t)));
  ::RegCloseKey(key);

  // a second driver whose dll is missing
  ::RegCreateKeyExW(HKEY_CURRENT_USER, (root + L"\\ASIO\\Missing").c_str(), 0, nullptr, 0,
                    KEY_ALL_ACCESS, nullptr, &key, nullptr);
  const std::wstring other{L"{99999999-2222-3333-4444-555555555555}"};
  ::RegSetValueExW(key, L"CLSID", 0, REG_SZ, reinterpret_cast<const BYTE *>(other.c_str()),
                   static_cast<DWORD>((other.size() + 1) * sizeof(wchar_t)));
  ::RegCloseKey(key);

  const auto drivers{
      listDrivers(HKEY_CURRENT_USER, root + L"\\ASIO", HKEY_CURRENT_USER, root + L"\\CLSID")};
  CHECK(drivers.size() == 2);
  for (const auto &driver : drivers)
  {
    if (driver.keyName == "Key Name")
    {
      CHECK(driver.name == "A Test Driver With A Description Longer Than 31");
      CHECK(driver.legacyName == "A Test Driver With A Descrip...");
      CHECK(driver.threadingModel == "Apartment");
      CHECK(driver.machine == processMachine());
      CHECK(driver.unusableReason.empty());
      CHECK(!driver.fingerprint.fileVersion.empty() && driver.fingerprint.size > 0);
    }
    else
    {
      CHECK(driver.name == "Missing");
      CHECK(!driver.unusableReason.empty());
    }
  }
  ::RegDeleteTreeW(HKEY_CURRENT_USER, root.c_str());

  wchar_t system[MAX_PATH];
  ::GetSystemDirectoryW(system, MAX_PATH);
  CHECK(imageMachine(std::wstring{system} + L"\\kernel32.dll") == processMachine());
}

void setString(HKEY root, const std::wstring &path, const wchar_t *name, const std::wstring &value,
               DWORD type = REG_SZ)
{
  HKEY key{nullptr};
  ::RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &key, nullptr);
  ::RegSetValueExW(key, name, 0, type, reinterpret_cast<const BYTE *>(value.c_str()),
                   static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
  ::RegCloseKey(key);
}

void testPerUserDrivers()
{
  // a driver installed for this user only: its list entry under HKCU\Software\ASIO and its
  // class under HKCU\Software\Classes, which HKCR merges in. the class is a real one, so
  // that the lookup through HKEY_CLASSES_ROOT is what is tested
  const std::wstring root{L"Software\\clap-wrapper-asio-tests"};
  const std::wstring clsid{L"{7d2e4c1a-5b3f-4e8d-9a6c-0f1e2d3c4b5a}"};
  const std::wstring classKey{L"Software\\Classes\\CLSID\\" + clsid};
  setString(HKEY_CURRENT_USER, classKey + L"\\InprocServer32", nullptr,
            L"%SystemRoot%\\System32\\kernel32.dll", REG_EXPAND_SZ);
  setString(HKEY_CURRENT_USER, classKey + L"\\InprocServer32", L"ThreadingModel", L"Apartment");

  // the machine's list has "Shared"; the user's has "shared" too, which is skipped, and
  // "User Only"
  setString(HKEY_CURRENT_USER, root + L"\\Machine\\Shared", L"CLSID", clsid);
  setString(HKEY_CURRENT_USER, root + L"\\Machine\\Shared", L"description", L"Machine Driver");
  setString(HKEY_CURRENT_USER, root + L"\\User\\shared", L"CLSID", clsid);
  setString(HKEY_CURRENT_USER, root + L"\\User\\shared", L"description", L"User Copy");
  setString(HKEY_CURRENT_USER, root + L"\\User\\User Only", L"CLSID", clsid);
  setString(HKEY_CURRENT_USER, root + L"\\User\\User Only", L"description", L"Per-User Driver");
  // and a driver's own per-user settings, which have no CLSID and are not listed
  setString(HKEY_CURRENT_USER, root + L"\\User\\Some Driver Settings", L"SampleRate", L"44100");

  const auto drivers{listDrivers(HKEY_CURRENT_USER, root + L"\\Machine", HKEY_CURRENT_USER,
                                 root + L"\\User", HKEY_CLASSES_ROOT, L"CLSID")};
  CHECK(drivers.size() == 2);
  if (drivers.size() == 2)
  {
    CHECK(drivers[0].name == "Machine Driver");
    CHECK(drivers[1].name == "Per-User Driver");
    CHECK(drivers[1].keyName == "User Only");
    CHECK(drivers[1].threadingModel == "Apartment");
    CHECK(drivers[1].unusableReason.empty());
  }

  // an HKCU-only list with no machine list at all
  const auto userOnly{listDrivers(HKEY_CURRENT_USER, root + L"\\None", HKEY_CURRENT_USER,
                                  root + L"\\User", HKEY_CLASSES_ROOT, L"CLSID")};
  CHECK(userOnly.size() == 2);

  ::RegDeleteTreeW(HKEY_CURRENT_USER, root.c_str());
  ::RegDeleteTreeW(HKEY_CURRENT_USER, classKey.c_str());
}
#endif
}  // namespace

int main()
{
  testFormats();
  testBufferSizes();
  testMessages();
  testLatencyReadout();
  testResetStorm();
  testNames();
  testMachines();
  testJson();
  testAttribution();
  testDriverList();
  testJournalAcrossLaunches();
#ifdef _WIN32
  testRegistry();
  testPerUserDrivers();
#endif
  std::printf("%d checks, %d failed\n", checks, failures);
  return failures;
}
