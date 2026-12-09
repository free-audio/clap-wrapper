#pragma once

#include <AAX.h>
#include <AAX_IParameter.h>
#include "AAX_IAutomationDelegate.h"
#include <AAX_CString.h>
// #include <AAX_CParameter.h>
#include <clap/clap.h>
#include <string>
#include <vector>
#include <memory>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>

// TODO: REmove
#include "AAX_CLinearTaperDelegate.h"
#include "AAX_CNumberDisplayDelegate.h"
#include "AAX_CUnitDisplayDelegateDecorator.h"

class ClapAsAAX;
namespace Clap
{
class Plugin;
}

// The plugin as the parameters' string conversions reach it, shared by all parameters of an
// instance. The host converts on its own threads and may still convert once the plugin is
// destroyed, so a conversion runs under the lock, and the wrapper empties this under the
// lock before the plugin's destroy(). Recursive, as the host may convert again on the same
// thread from within a call into the plugin.
struct AAXPluginAccess
{
  std::recursive_mutex lock;
  Clap::Plugin *plugin = nullptr;
  const clap_plugin_params_t *params = nullptr;
};

// Cuts text to at most maxBytes without splitting a UTF-8 sequence. AAX measures strings
// in bytes (AAX_CString::Length()), and a limit kept in bytes holds in characters too.
inline void truncateUTF8(std::string &text, size_t maxBytes)
{
  if (text.size() <= maxBytes) return;
  // a continuation byte at the cut belongs to a sequence that does not fit whole
  while (maxBytes > 0 && (static_cast<unsigned char>(text[maxBytes]) & 0xC0) == 0x80) --maxBytes;
  text.resize(maxBytes);
}

typedef struct AAXWrappedParameterInfo
{
  AAXWrappedParameterInfo(std::shared_ptr<AAXPluginAccess> access, const clap_param_info_t &ci,
                          const std::string identifier)
    : _access(std::move(access)), _clap_param_info(ci), _aax_identifier(identifier)
  {
  }
  std::shared_ptr<AAXPluginAccess> _access;
  clap_param_info_t _clap_param_info;
  std::string _aax_identifier;  // someone has to keep the buffer
  int32_t _paramAAXIndex = 0;
  size_t _queueSlot = 0;  // its overflow slot in the queue to the render

  // Pro Tools confirms every value the plugin posts through UpdateParameterNormalizedValue,
  // with the same update source as a control surface, and several blocks later: after newer
  // posts, and after the gesture they belong to. These tell the confirmations apart from
  // news. The audio thread (the plugin's edits), the main thread (values read back from the
  // plugin) and host threads (changes for the plugin) share them, so they are atomics.
  // The plugin holds a gesture open on this parameter.
  std::atomic<bool> _inGesture{false};
  // The normalized value the plugin is known to hold, NaN while unknown.
  std::atomic<double> _pluginValue{std::numeric_limits<double>::quiet_NaN()};
  // The latest values posted for the plugin; those from _confirmedCount on await their
  // confirmation. Older ones are forgotten, and their confirmations count as news.
  static constexpr uint64_t kPostedValues = 16;
  std::atomic<double> _posted[kPostedValues] = {};
  std::atomic<uint64_t> _postedCount{0};
  std::atomic<uint64_t> _confirmedCount{0};

  // Records a value about to be posted to AAX for the plugin.
  void notePosted(double aaxvalue);
  // Whether an update confirms a posted value; it and the posts before it are then done with.
  bool takeConfirmation(double aaxvalue);
  // A change from the host overtakes the posts not confirmed yet.
  void confirmAll();

  inline bool isReadOnly() const
  {
    return (_clap_param_info.flags & CLAP_PARAM_IS_READONLY) != 0;
  }
  // the host must not write a read-only parameter, so it has no automation to play back
  inline bool isAutomatable() const
  {
    return (_clap_param_info.flags & CLAP_PARAM_IS_AUTOMATABLE) != 0 && !isReadOnly();
  }
  // CLAP_PARAM_IS_BYPASS implies a stepped parameter
  inline bool isStepped() const
  {
    return (_clap_param_info.flags & (CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_BYPASS)) != 0;
  }
  // A stepped parameter covers every integer in [min, max], so min=0 max=1 is 2 steps.
  inline uint32_t stepCount() const
  {
    const double steps =
        std::floor(_clap_param_info.max_value) - std::ceil(_clap_param_info.min_value) + 1.0;
    return (uint32_t)std::clamp(steps, 1.0, 2147483647.0);
  }

  // AAX hands us a normalized [0, 1]; CLAP wants a value in [min_value, max_value].
  // A stepped parameter is discrete in CLAP, so the result is rounded to the nearest
  // step rather than handed over as the fraction AAX happened to land on.
  inline double asClapValue(double aaxvalue) const
  {
    const double range = _clap_param_info.max_value - _clap_param_info.min_value;
    double v = (aaxvalue * range) + _clap_param_info.min_value;
    if (isStepped()) v = std::round(v);
    return std::clamp(v, _clap_param_info.min_value, _clap_param_info.max_value);
  }

  // The inverse of asClapValue(). It rounds a stepped value the same way, so that
  // converting back and forth settles instead of drifting: without the matching
  // round, a value quantized on the way in would normalize to a different point
  // than the one AAX is holding.
  inline double asAAXValue(double clapvalue) const
  {
    const double range = _clap_param_info.max_value - _clap_param_info.min_value;
    if (range <= 0.0) return 0.0;  // degenerate range: never divide by it
    double v = clapvalue;
    if (isStepped()) v = std::round(v);
    return std::clamp((v - _clap_param_info.min_value) / range, 0.0, 1.0);
  }

  // Whether two normalized values are the same value to the plugin. A host may carry a
  // value as a float, so continuous values compare within a tolerance.
  inline bool sameValue(double a, double b) const
  {
    if (isStepped()) return asClapValue(a) == asClapValue(b);
    return std::fabs(a - b) <= 1e-7;
  }
  inline bool pluginHolds(double aaxvalue) const
  {
    const double known = _pluginValue.load();
    return !std::isnan(known) && sameValue(aaxvalue, known);
  }

  // The plugin's text for a normalized value, and the normalized value for a text.
  bool valueToText(double aaxvalue, std::string &text) const;
  bool textToValue(const char *text, double *aaxvalue) const;

  // The full name, and the longest of the names that has at most maxLength bytes (a
  // negative maxLength sets no limit). The host asks from its own threads while a
  // rescan on the main thread may replace the names, hence the lock.
  std::string fullName() const;
  std::string nameOfLength(int32_t maxLength) const;
  void setNames(std::vector<AAX_CString> names);

 private:
  mutable std::mutex _namesLock;
  std::vector<AAX_CString> _names;  // the full name first

} AAXWrappedParameterInfo_t;

// we only know doubles:
// the AAX_ClapParamDisplayDelegate will allow the translation between doubles and text values.
// The parameter's taper is linear over [0, 1], so the values seen here are the normalized ones.
class AAX_ClapParamDisplayDelegate : public AAX_IDisplayDelegate<double>
{
 public:
  //Virtual Overrides
  AAX_ClapParamDisplayDelegate(std::shared_ptr<AAXWrappedParameterInfo_t> info);
  AAX_ClapParamDisplayDelegate *Clone() const AAX_OVERRIDE;
  bool ValueToString(double value, AAX_CString *valueString) const AAX_OVERRIDE;
  bool ValueToString(double value, int32_t maxNumChars, AAX_CString *valueString) const AAX_OVERRIDE;
  bool StringToValue(const AAX_CString &valueString, double *value) const AAX_OVERRIDE;

 protected:
  std::shared_ptr<AAXWrappedParameterInfo_t> _info;
};
