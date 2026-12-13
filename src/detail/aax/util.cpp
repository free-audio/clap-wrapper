#include "util.h"

#include "detail/shared/util.h"

#include <iostream>
#include <string>
#include <sstream>
#include <vector>
#include <algorithm>

/*
    The functions in this module generate the various identifier values required by AAX.
    Instead of reyling on hardcoded IDs we derive deterministic FourCC identifiers by
    hashing well-defined strings, retrieved from the CLAP.
*/

// clang_format off

// fnv1a_keogh and ShortenString are defined in detail/shared/util.cpp

static inline char gen(uint32_t m)
{
  return "0123456789abcdef"[m & 0xF];
}

// creates a AAX string based id, which must not be larger than 32 characters.
std::string createAAXId(clap_id id)
{
  std::string result;
  uint32_t n = 32;
  while (n > 0)
  {
    n -= 4;
    result.push_back(gen(id >> n));
  }
  return result;
}

// an AAXID is a FourCC
//
// all 64 possible 6-bit values must map to a printable character - this map
// is kept identical to the one in the AUv3 build-helper. Do not change it
// once AAX builds have shipped: it would alter the derived AAX IDs.
static const char _map[65] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz$_";
uint32_t AAXIDfromString(const char *str)
{
  // re-use the standard hash function
  auto p = fnv1a_keogh(str);

  // use only 24 bit of it
  uint32_t res = _map[((p >> 0) & 0x3f)] << 24 | _map[((p >> 6) & 0x3f)] << 16 |
                 _map[((p >> 12) & 0x3f)] << 8 | _map[((p >> 18) & 0x3f)];
  return res;
}

uint32_t AAXIDfromString(const std::string &str)
{
  return AAXIDfromString(str.c_str());
}

namespace
{
// A word split into its UTF-8 characters, so that shortening never cuts one in half. A
// malformed sequence is kept byte by byte rather than swallowing what follows it.
std::vector<std::string> utf8Characters(const std::string &word)
{
  std::vector<std::string> result;
  size_t i = 0;
  while (i < word.size())
  {
    const auto lead = static_cast<unsigned char>(word[i]);
    size_t len = lead < 0xC0 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : lead < 0xF8 ? 4 : 1;
    for (size_t k = 1; k < len; ++k)
    {
      if (i + k >= word.size() || (static_cast<unsigned char>(word[i + k]) & 0xC0) != 0x80)
      {
        len = 1;
        break;
      }
    }
    result.push_back(word.substr(i, len));
    i += len;
  }
  return result;
}
}  // namespace

// The name and shorter variants of it, longest first: a host asks for names of 31 down to a
// few characters, so the last ones are 4, 3, 2 and 1 characters long (fewer for fewer words).
std::vector<std::string> generateShortStrings(const std::string &input)
{
  std::vector<std::vector<std::string>> words;
  std::istringstream iss(input);
  std::string word;
  while (iss >> word)
  {
    words.push_back(utf8Characters(word));
  }

  // the first n characters of each word
  auto firstOfEach = [&words](size_t n)
  {
    std::string r;
    for (const auto &w : words)
    {
      for (size_t i = 0; i < n && i < w.size(); ++i) r += w[i];
    }
    return r;
  };

  std::vector<std::string> variants;
  variants.push_back(input);
  variants.push_back(firstOfEach(SIZE_MAX));  // without spaces
  variants.push_back(firstOfEach(3));

  // only the first and last characters of a word
  std::string firstLast;
  for (const auto &w : words)
  {
    firstLast += w.front();
    if (w.size() > 1) firstLast += w.back();
  }
  variants.push_back(firstLast);

  // the initials, then as many of them as fit into 4, 3, 2 and 1 characters
  for (size_t n = std::min<size_t>(words.size(), 4); n > 0; --n)
  {
    std::string initials;
    for (size_t i = 0; i < n; ++i) initials += words[i].front();
    variants.push_back(initials);
  }
  variants.push_back(firstOfEach(1));

  std::vector<std::string> result;
  for (auto &v : variants)
  {
    if (!v.empty() && std::find(result.begin(), result.end(), v) == result.end())
    {
      result.push_back(v);
    }
  }
  if (result.empty()) result.push_back(input);

  // longest first, so a caller can walk back from the shortest to the longest that fits
  std::stable_sort(result.begin(), result.end(),
                   [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
  return result;
}

// clang_format on