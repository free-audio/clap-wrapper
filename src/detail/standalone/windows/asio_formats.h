#pragma once

/*
 * The sample formats an ASIO driver's buffers come in, and their conversion to and from the
 * non-interleaved float the standalone's callback takes. No platform api and no ASIO header
 * in here, so that it is tested on every platform: the values are the ASIO SDK's
 * ASIOSampleType, which asio_driver.cpp checks against the SDK's own.
 *
 * Nothing in here throws or allocates.
 */

#include <cstdint>

namespace freeaudio::clap_wrapper::standalone::asio
{
// ASIOSampleType. MSB is big endian, LSB little endian. Int32xxNN are 32 bit containers
// with NN valid bits in their low end, sign extended
enum SampleType : long
{
  Int16MSB = 0,
  Int24MSB = 1,  // packed, three bytes; also used for 20 bits
  Int32MSB = 2,
  Float32MSB = 3,
  Float64MSB = 4,
  Int32MSB16 = 8,
  Int32MSB18 = 9,
  Int32MSB20 = 10,
  Int32MSB24 = 11,
  Int16LSB = 16,
  Int24LSB = 17,
  Int32LSB = 18,
  Float32LSB = 19,
  Float64LSB = 20,
  Int32LSB16 = 24,
  Int32LSB18 = 25,
  Int32LSB20 = 26,
  Int32LSB24 = 27,
  DSDInt8LSB1 = 32,
  DSDInt8MSB1 = 33,
  DSDInt8NER8 = 40,
};

// the bytes one sample takes in a driver's buffer; 0 for a type this cannot convert, which
// is every DSD type and anything unknown
uint32_t bytesPerSample(long type);

bool isDsd(long type);

// "Int32LSB", for messages and the log; "unknown" for a type that is not ASIO's
const char *sampleTypeName(long type);

// frames samples of a driver buffer of this type to float in [-1, 1)
void toFloat(long type, const void *source, float *destination, uint32_t frames);

// frames float samples to a driver buffer of this type, clipped to its range
void fromFloat(long type, const float *source, void *destination, uint32_t frames);

// the buffer size a driver accepts that comes closest to wanted: the smallest it takes at
// or above it, else the largest. granularity -1 is powers of two; 0 is the preferred size
// where minimum and maximum are one, and any size between them otherwise (as RtAudio has it)
uint32_t chooseBufferSize(long minimum, long maximum, long preferred, long granularity, uint32_t wanted);

// the size to open again at after a reset the driver asked for: its preferred size where that
// changed since the stream opened (preferredAtOpen), which is the user choosing a size in its
// control panel; otherwise the size asked for, as chooseBufferSize finds it. a panel opened
// and closed again without a change, which some drivers answer with a reset all the same,
// keeps the size. preferredAtOpen 0: not after a reset
uint32_t bufferSizeAfterReset(long minimum, long maximum, long preferred, long granularity,
                              uint32_t wanted, long preferredAtOpen);

// whether what getErrorMessage wrote reads as a message: shorter than the 124 bytes the SDK
// allows, no control characters, and mostly ASCII. a driver whose device is gone
// (unplugged) may copy freed memory instead, which runs on
bool plausibleMessage(const char *text);
}  // namespace freeaudio::clap_wrapper::standalone::asio
