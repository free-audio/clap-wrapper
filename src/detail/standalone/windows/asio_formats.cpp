#include "asio_formats.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace freeaudio::clap_wrapper::standalone::asio
{
namespace
{
// how an integer type sits in its bytes: the container's size, its byte order and the
// bits that carry the sample, which are the container's low ones (Int32LSB24 and friends)
// or all of it
struct IntegerLayout
{
  uint32_t bytes{0};
  bool bigEndian{false};
  uint32_t validBits{0};
};

bool integerLayout(long type, IntegerLayout &layout)
{
  switch (type)
  {
    case Int16MSB:
      layout = {2, true, 16};
      return true;
    case Int24MSB:
      layout = {3, true, 24};
      return true;
    case Int32MSB:
      layout = {4, true, 32};
      return true;
    case Int32MSB16:
      layout = {4, true, 16};
      return true;
    case Int32MSB18:
      layout = {4, true, 18};
      return true;
    case Int32MSB20:
      layout = {4, true, 20};
      return true;
    case Int32MSB24:
      layout = {4, true, 24};
      return true;
    case Int16LSB:
      layout = {2, false, 16};
      return true;
    case Int24LSB:
      layout = {3, false, 24};
      return true;
    case Int32LSB:
      layout = {4, false, 32};
      return true;
    case Int32LSB16:
      layout = {4, false, 16};
      return true;
    case Int32LSB18:
      layout = {4, false, 18};
      return true;
    case Int32LSB20:
      layout = {4, false, 20};
      return true;
    case Int32LSB24:
      layout = {4, false, 24};
      return true;
    default:
      return false;
  }
}

// the container's bits as an unsigned number, in the host's order
uint32_t readContainer(const uint8_t *bytes, const IntegerLayout &layout)
{
  uint32_t value{0};
  for (uint32_t i = 0; i < layout.bytes; ++i)
  {
    const auto byte{layout.bigEndian ? bytes[i] : bytes[layout.bytes - 1 - i]};
    value = (value << 8) | byte;
  }
  return value;
}

void writeContainer(uint8_t *bytes, uint32_t value, const IntegerLayout &layout)
{
  for (uint32_t i = 0; i < layout.bytes; ++i)
  {
    const auto byte{static_cast<uint8_t>(value >> (8 * i))};
    if (layout.bigEndian)
      bytes[layout.bytes - 1 - i] = byte;
    else
      bytes[i] = byte;
  }
}

// the valid bits, sign extended
int32_t signedSample(uint32_t container, uint32_t validBits)
{
  const auto shift{32 - validBits};
  return static_cast<int32_t>(container << shift) >> shift;
}

void integerToFloat(const IntegerLayout &layout, const uint8_t *source, float *destination,
                    uint32_t frames)
{
  const double scale{1.0 / static_cast<double>(1ull << (layout.validBits - 1))};
  for (uint32_t i = 0; i < frames; ++i, source += layout.bytes)
  {
    destination[i] =
        static_cast<float>(signedSample(readContainer(source, layout), layout.validBits) * scale);
  }
}

void floatToInteger(const IntegerLayout &layout, const float *source, uint8_t *destination,
                    uint32_t frames)
{
  const double full{static_cast<double>(1ull << (layout.validBits - 1))};
  const double highest{full - 1.0};
  for (uint32_t i = 0; i < frames; ++i, destination += layout.bytes)
  {
    double value{static_cast<double>(source[i]) * full};
    // nan as silence, then clipped: +1.0 is one step beyond the largest value
    if (!(value == value)) value = 0.0;
    value = value < -full ? -full : (value > highest ? highest : value);
    const auto sample{static_cast<int32_t>(std::llround(value))};
    // sign extended through a container wider than the sample, as RtAudio wrote it; a
    // container of three bytes takes the low ones
    writeContainer(destination, static_cast<uint32_t>(sample), layout);
  }
}

bool hostIsBigEndian()
{
  const uint16_t probe{0x0102};
  uint8_t first;
  std::memcpy(&first, &probe, 1);
  return first == 0x01;
}

template <typename T>
T swapped(T value)
{
  uint8_t bytes[sizeof(T)];
  std::memcpy(bytes, &value, sizeof(T));
  for (size_t i = 0; i < sizeof(T) / 2; ++i)
  {
    const auto b{bytes[i]};
    bytes[i] = bytes[sizeof(T) - 1 - i];
    bytes[sizeof(T) - 1 - i] = b;
  }
  std::memcpy(&value, bytes, sizeof(T));
  return value;
}

template <typename T>
void floatingToFloat(bool bigEndian, const uint8_t *source, float *destination, uint32_t frames)
{
  const bool swap{bigEndian != hostIsBigEndian()};
  for (uint32_t i = 0; i < frames; ++i, source += sizeof(T))
  {
    T value;
    std::memcpy(&value, source, sizeof(T));
    destination[i] = static_cast<float>(swap ? swapped(value) : value);
  }
}

template <typename T>
void floatToFloating(bool bigEndian, const float *source, uint8_t *destination, uint32_t frames)
{
  const bool swap{bigEndian != hostIsBigEndian()};
  for (uint32_t i = 0; i < frames; ++i, destination += sizeof(T))
  {
    auto value{static_cast<T>(source[i])};
    if (swap) value = swapped(value);
    std::memcpy(destination, &value, sizeof(T));
  }
}
}  // namespace

uint32_t bytesPerSample(long type)
{
  if (type == Float32MSB || type == Float32LSB) return 4;
  if (type == Float64MSB || type == Float64LSB) return 8;
  IntegerLayout layout;
  return integerLayout(type, layout) ? layout.bytes : 0;
}

bool isDsd(long type)
{
  return type == DSDInt8LSB1 || type == DSDInt8MSB1 || type == DSDInt8NER8;
}

const char *sampleTypeName(long type)
{
  switch (type)
  {
    case Int16MSB:
      return "Int16MSB";
    case Int24MSB:
      return "Int24MSB";
    case Int32MSB:
      return "Int32MSB";
    case Float32MSB:
      return "Float32MSB";
    case Float64MSB:
      return "Float64MSB";
    case Int32MSB16:
      return "Int32MSB16";
    case Int32MSB18:
      return "Int32MSB18";
    case Int32MSB20:
      return "Int32MSB20";
    case Int32MSB24:
      return "Int32MSB24";
    case Int16LSB:
      return "Int16LSB";
    case Int24LSB:
      return "Int24LSB";
    case Int32LSB:
      return "Int32LSB";
    case Float32LSB:
      return "Float32LSB";
    case Float64LSB:
      return "Float64LSB";
    case Int32LSB16:
      return "Int32LSB16";
    case Int32LSB18:
      return "Int32LSB18";
    case Int32LSB20:
      return "Int32LSB20";
    case Int32LSB24:
      return "Int32LSB24";
    case DSDInt8LSB1:
      return "DSDInt8LSB1";
    case DSDInt8MSB1:
      return "DSDInt8MSB1";
    case DSDInt8NER8:
      return "DSDInt8NER8";
    default:
      return "unknown";
  }
}

void toFloat(long type, const void *source, float *destination, uint32_t frames)
{
  const auto *bytes{static_cast<const uint8_t *>(source)};
  IntegerLayout layout;
  if (type == Float32LSB || type == Float32MSB)
    floatingToFloat<float>(type == Float32MSB, bytes, destination, frames);
  else if (type == Float64LSB || type == Float64MSB)
    floatingToFloat<double>(type == Float64MSB, bytes, destination, frames);
  else if (integerLayout(type, layout))
    integerToFloat(layout, bytes, destination, frames);
  else
    std::memset(destination, 0, sizeof(float) * frames);
}

void fromFloat(long type, const float *source, void *destination, uint32_t frames)
{
  auto *bytes{static_cast<uint8_t *>(destination)};
  IntegerLayout layout;
  if (type == Float32LSB || type == Float32MSB)
    floatToFloating<float>(type == Float32MSB, source, bytes, frames);
  else if (type == Float64LSB || type == Float64MSB)
    floatToFloating<double>(type == Float64MSB, source, bytes, frames);
  else if (integerLayout(type, layout))
    floatToInteger(layout, source, bytes, frames);
}

uint32_t chooseBufferSize(long minimum, long maximum, long preferred, long granularity, uint32_t wanted)
{
  if (minimum <= 0 || maximum < minimum)
    return preferred > 0 ? static_cast<uint32_t>(preferred) : wanted;
  if (wanted == 0 || minimum == maximum)
    return static_cast<uint32_t>(preferred >= minimum && preferred <= maximum ? preferred : minimum);
  // a range with granularity 0, which the SDK leaves open: any size in it, as RtAudio takes it
  if (granularity == 0)
    return static_cast<uint32_t>(std::clamp<long>(static_cast<long>(wanted), minimum, maximum));

  std::vector<uint32_t> sizes;
  if (granularity < 0)
  {
    for (uint64_t size = 1; size <= static_cast<uint64_t>(maximum); size *= 2)
    {
      if (size >= static_cast<uint64_t>(minimum)) sizes.push_back(static_cast<uint32_t>(size));
    }
  }
  else
  {
    for (long size = minimum; size <= maximum; size += granularity)
      sizes.push_back(static_cast<uint32_t>(size));
  }
  if (sizes.empty()) return static_cast<uint32_t>(preferred > 0 ? preferred : minimum);

  for (auto size : sizes)
  {
    if (size >= wanted) return size;
  }
  return sizes.back();
}

uint32_t bufferSizeAfterReset(long minimum, long maximum, long preferred, long granularity,
                              uint32_t wanted, long preferredAtOpen)
{
  if (preferredAtOpen > 0 && preferred > 0 && preferred != preferredAtOpen)
    return static_cast<uint32_t>(preferred);
  return chooseBufferSize(minimum, maximum, preferred, granularity, wanted);
}

bool plausibleMessage(const char *text)
{
  size_t length{0}, high{0};
  for (; text[length]; ++length)
  {
    const auto c{static_cast<unsigned char>(text[length])};
    if (c < 0x20 && c != '\t') return false;
    if (c >= 0x80) ++high;
  }
  return length > 0 && length < 124 && high * 4 <= length;
}
}  // namespace freeaudio::clap_wrapper::standalone::asio
