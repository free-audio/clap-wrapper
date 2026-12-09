#include "parameter.h"
#include "util.h"
#include "wrapper.h"

bool AAXWrappedParameterInfo::valueToText(double aaxvalue, std::string &text) const
{
  if (!_ext_params || !_ext_params->value_to_text) return false;

  char buf[256] = {};
  if (!_ext_params->value_to_text(_plugin, _clap_param_info.id, asClapValue(aaxvalue), buf, sizeof(buf)))
  {
    return false;
  }
  buf[sizeof(buf) - 1] = '\0';  // a plugin that fills the buffer may leave no terminator
  text = buf;
  return true;
}

bool AAXWrappedParameterInfo::textToValue(const char *text, double *aaxvalue) const
{
  if (!_ext_params || !_ext_params->text_to_value || !text || !aaxvalue) return false;

  // the plugin answers in its own range, AAX wants it normalized
  double clapvalue = 0.0;
  if (!_ext_params->text_to_value(_plugin, _clap_param_info.id, text, &clapvalue)) return false;
  *aaxvalue = asAAXValue(clapvalue);
  return true;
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
  auto i = _info.get();
  if (!i->_ext_params) return false;
  char buf[101];
  int32_t sz = 100;
  if (maxNumChars < 100) sz = maxNumChars;
  if (i->_ext_params->value_to_text(i->_plugin, i->_clap_param_info.id, i->asClapValue(value), buf, sz))
  {
    valueString->Set(buf);
    return true;
  }
  return false;
}
bool AAX_ClapParamDisplayDelegate::StringToValue(const AAX_CString &valueString, double *value) const
{
  return _info->textToValue(valueString.Get(), value);
}
