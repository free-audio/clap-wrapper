#include "parameter.h"
#include "util.h"
#include "wrapper.h"

bool AAXWrappedParameterInfo::valueToText(double aaxvalue, std::string &text) const
{
  std::lock_guard<std::recursive_mutex> lock(_access->lock);
  auto *params = _access->params;
  if (!_access->plugin || !params || !params->value_to_text) return false;

  // [main-thread] in CLAP, and the host asks on its own threads; the VST3 wrapper does alike
  auto raise = _access->plugin->AlwaysMainThread();
  char buf[256] = {};
  if (!params->value_to_text(_access->plugin->_plugin, _clap_param_info.id, asClapValue(aaxvalue), buf,
                             sizeof(buf)))
  {
    return false;
  }
  buf[sizeof(buf) - 1] = '\0';  // a plugin that fills the buffer may leave no terminator
  text = buf;
  return true;
}

bool AAXWrappedParameterInfo::textToValue(const char *text, double *aaxvalue) const
{
  if (!text || !aaxvalue) return false;

  std::lock_guard<std::recursive_mutex> lock(_access->lock);
  auto *params = _access->params;
  if (!_access->plugin || !params || !params->text_to_value) return false;

  // as in valueToText(); the plugin answers in its own range, AAX wants it normalized
  auto raise = _access->plugin->AlwaysMainThread();
  double clapvalue = 0.0;
  if (!params->text_to_value(_access->plugin->_plugin, _clap_param_info.id, text, &clapvalue))
  {
    return false;
  }
  *aaxvalue = asAAXValue(clapvalue);
  return true;
}

void AAXWrappedParameterInfo::notePosted(double aaxvalue)
{
  // claimed before it is written, so that a reader can tell when a slot was reused
  const uint64_t n = _postedCount.fetch_add(1, std::memory_order_acq_rel);
  _posted[n % kPostedValues].store(aaxvalue, std::memory_order_release);
}

static void advanceTo(std::atomic<uint64_t> &count, uint64_t n)
{
  uint64_t c = count.load(std::memory_order_relaxed);
  while (c < n &&
         !count.compare_exchange_weak(c, n, std::memory_order_acq_rel, std::memory_order_relaxed))
  {
  }
}

bool AAXWrappedParameterInfo::takeConfirmation(double aaxvalue)
{
  const uint64_t posted = _postedCount.load(std::memory_order_acquire);
  const uint64_t confirmed = _confirmedCount.load(std::memory_order_acquire);
  const uint64_t oldest = posted > kPostedValues ? posted - kPostedValues : 0;
  for (uint64_t i = confirmed > oldest ? confirmed : oldest; i < posted; ++i)
  {
    const double value = _posted[i % kPostedValues].load(std::memory_order_acquire);
    // a newer post took the slot in the meantime
    if (_postedCount.load(std::memory_order_acquire) > i + kPostedValues) continue;
    if (!sameValue(value, aaxvalue)) continue;

    // Pro Tools confirms in order, and may confirm only the last of several posts
    advanceTo(_confirmedCount, i + 1);
    return true;
  }
  return false;
}

void AAXWrappedParameterInfo::confirmAll()
{
  advanceTo(_confirmedCount, _postedCount.load(std::memory_order_acquire));
}

std::string AAXWrappedParameterInfo::fullName() const
{
  std::lock_guard<std::mutex> lock(_namesLock);
  return _names.empty() ? std::string(_clap_param_info.name) : _names.front().StdString();
}

std::string AAXWrappedParameterInfo::nameOfLength(int32_t maxLength) const
{
  std::lock_guard<std::mutex> lock(_namesLock);
  if (maxLength < 0 || _names.empty())
  {
    std::string name = _names.empty() ? std::string(_clap_param_info.name) : _names.front().StdString();
    if (maxLength >= 0) truncateUTF8(name, (size_t)maxLength);
    return name;
  }

  // the longest that fits; the order of the names is not relied upon
  const size_t limit = (size_t)maxLength;
  const AAX_CString *best = nullptr;
  const AAX_CString *shortest = nullptr;
  for (const auto &n : _names)
  {
    if (!shortest || n.Length() < shortest->Length()) shortest = &n;
    if (n.Length() <= limit && (!best || n.Length() > best->Length())) best = &n;
  }
  if (best) return best->StdString();

  // none fits, and the host allows no more than maxLength
  std::string name = shortest->StdString();
  truncateUTF8(name, limit);
  return name;
}

void AAXWrappedParameterInfo::setNames(std::vector<AAX_CString> names)
{
  std::lock_guard<std::mutex> lock(_namesLock);
  _names = std::move(names);
}

AAX_ClapParamDisplayDelegate::AAX_ClapParamDisplayDelegate(
    std::shared_ptr<AAXWrappedParameterInfo_t> info)
  : AAX_IDisplayDelegate<double>(), _info(info)
{
  // yes, we have all we need
}
AAX_ClapParamDisplayDelegate *AAX_ClapParamDisplayDelegate::Clone() const
{
  return new AAX_ClapParamDisplayDelegate(*this);
}
bool AAX_ClapParamDisplayDelegate::ValueToString(double value, AAX_CString *valueString) const
{
  std::string text;
  if (!_info->valueToText(value, text)) return false;
  valueString->Set(text.c_str());
  return true;
}

bool AAX_ClapParamDisplayDelegate::ValueToString(double value, int32_t maxNumChars,
                                                 AAX_CString *valueString) const
{
  // The plugin writes into the full buffer and the text is cut afterwards: a capacity of
  // maxNumChars would cost the terminator a character, let the plugin split a UTF-8
  // sequence, and turn a negative maxNumChars into a huge capacity.
  std::string text;
  if (!_info->valueToText(value, text)) return false;
  if (maxNumChars >= 0) truncateUTF8(text, (size_t)maxNumChars);
  valueString->Set(text.c_str());
  return true;
}
bool AAX_ClapParamDisplayDelegate::StringToValue(const AAX_CString &valueString, double *value) const
{
  return _info->textToValue(valueString.Get(), value);
}
