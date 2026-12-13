#pragma once

/*
 * The little JSON the ASIO backend keeps its files in: the crash journal, the driver list
 * and what a driver probe reports (asio_guard.h, asio_probe.cpp). Objects, arrays, strings,
 * numbers, true, false and null; enough to read back what it wrote, and lenient about the
 * rest: what does not parse is an empty value, never an exception.
 */

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace freeaudio::clap_wrapper::standalone::asio
{
class Json
{
 public:
  enum class Kind
  {
    Null,
    Bool,
    Number,
    String,
    Array,
    Object
  };

  Json() = default;
  Json(bool value) : kind(Kind::Bool), boolean(value)
  {
  }
  Json(double value) : kind(Kind::Number), number(value)
  {
  }
  Json(int value) : kind(Kind::Number), number(value)
  {
  }
  Json(uint32_t value) : kind(Kind::Number), number(value)
  {
  }
  Json(int64_t value) : kind(Kind::Number), number(static_cast<double>(value))
  {
  }
  Json(uint64_t value) : kind(Kind::Number), number(static_cast<double>(value))
  {
  }
  Json(const char *value) : kind(Kind::String), text(value ? value : "")
  {
  }
  Json(std::string value) : kind(Kind::String), text(std::move(value))
  {
  }

  static Json array()
  {
    Json res;
    res.kind = Kind::Array;
    return res;
  }
  static Json object()
  {
    Json res;
    res.kind = Kind::Object;
    return res;
  }

  Kind type() const
  {
    return kind;
  }
  bool isNull() const
  {
    return kind == Kind::Null;
  }

  // the value, or the fallback where it is of another kind
  bool asBool(bool fallback = false) const
  {
    return kind == Kind::Bool ? boolean : fallback;
  }
  double asNumber(double fallback = 0) const
  {
    return kind == Kind::Number ? number : fallback;
  }
  int64_t asInt(int64_t fallback = 0) const
  {
    return kind == Kind::Number ? static_cast<int64_t>(number) : fallback;
  }
  const std::string &asString() const
  {
    static const std::string none;
    return kind == Kind::String ? text : none;
  }

  // an object's member, or a null value where there is none
  const Json &operator[](const std::string &key) const
  {
    static const Json none;
    if (kind != Kind::Object) return none;
    auto found{members.find(key)};
    return found == members.end() ? none : found->second;
  }
  // an object's member to set; makes a null value an object
  Json &set(const std::string &key, Json value)
  {
    if (kind != Kind::Object)
    {
      *this = object();
    }
    return members[key] = std::move(value);
  }
  bool has(const std::string &key) const
  {
    return kind == Kind::Object && members.count(key) > 0;
  }
  void erase(const std::string &key)
  {
    members.erase(key);
  }
  const std::map<std::string, Json> &items() const
  {
    return members;
  }

  // an array's elements
  const std::vector<Json> &elements() const
  {
    return values;
  }
  void push(Json value)
  {
    if (kind != Kind::Array) *this = array();
    values.push_back(std::move(value));
  }

  std::string dump() const
  {
    std::string res;
    write(res, 0);
    res += '\n';
    return res;
  }

  // what does not parse, or has anything but white space after it, is a null value
  static Json parse(const std::string &source)
  {
    size_t at{0};
    Json res;
    if (!parseValue(source, at, res, 0)) return {};
    skipSpace(source, at);
    return at == source.size() ? res : Json{};
  }

 private:
  static void quote(std::string &out, const std::string &value)
  {
    out += '"';
    for (unsigned char c : value)
    {
      switch (c)
      {
        case '"':
          out += "\\\"";
          break;
        case '\\':
          out += "\\\\";
          break;
        case '\n':
          out += "\\n";
          break;
        case '\r':
          out += "\\r";
          break;
        case '\t':
          out += "\\t";
          break;
        default:
          if (c < 0x20)
          {
            char escaped[8];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
            out += escaped;
          }
          else
          {
            out += static_cast<char>(c);
          }
      }
    }
    out += '"';
  }

  void write(std::string &out, int indent) const
  {
    const std::string pad(static_cast<size_t>(indent + 2), ' ');
    switch (kind)
    {
      case Kind::Null:
        out += "null";
        break;
      case Kind::Bool:
        out += boolean ? "true" : "false";
        break;
      case Kind::Number:
      {
        char buffer[32];
        if (number == static_cast<double>(static_cast<int64_t>(number)) && number < 9.0e15 &&
            number > -9.0e15)
          std::snprintf(buffer, sizeof(buffer), "%lld", static_cast<long long>(number));
        else
          std::snprintf(buffer, sizeof(buffer), "%.17g", number);
        out += buffer;
        break;
      }
      case Kind::String:
        quote(out, text);
        break;
      case Kind::Array:
      {
        if (values.empty())
        {
          out += "[]";
          break;
        }
        out += "[\n";
        for (size_t i = 0; i < values.size(); ++i)
        {
          out += pad;
          values[i].write(out, indent + 2);
          out += i + 1 < values.size() ? ",\n" : "\n";
        }
        out += std::string(static_cast<size_t>(indent), ' ') + "]";
        break;
      }
      case Kind::Object:
      {
        if (members.empty())
        {
          out += "{}";
          break;
        }
        out += "{\n";
        size_t i{0};
        for (const auto &[key, value] : members)
        {
          out += pad;
          quote(out, key);
          out += ": ";
          value.write(out, indent + 2);
          out += ++i < members.size() ? ",\n" : "\n";
        }
        out += std::string(static_cast<size_t>(indent), ' ') + "}";
        break;
      }
    }
  }

  static void skipSpace(const std::string &s, size_t &at)
  {
    while (at < s.size() && (s[at] == ' ' || s[at] == '\n' || s[at] == '\r' || s[at] == '\t')) ++at;
  }

  static void appendUtf8(std::string &out, uint32_t code)
  {
    if (code < 0x80)
    {
      out += static_cast<char>(code);
    }
    else if (code < 0x800)
    {
      out += static_cast<char>(0xc0 | (code >> 6));
      out += static_cast<char>(0x80 | (code & 0x3f));
    }
    else
    {
      out += static_cast<char>(0xe0 | (code >> 12));
      out += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
      out += static_cast<char>(0x80 | (code & 0x3f));
    }
  }

  static bool parseString(const std::string &s, size_t &at, std::string &out)
  {
    if (at >= s.size() || s[at] != '"') return false;
    ++at;
    while (at < s.size())
    {
      const char c{s[at++]};
      if (c == '"') return true;
      if (c != '\\')
      {
        out += c;
        continue;
      }
      if (at >= s.size()) return false;
      const char e{s[at++]};
      switch (e)
      {
        case 'n':
          out += '\n';
          break;
        case 'r':
          out += '\r';
          break;
        case 't':
          out += '\t';
          break;
        case 'b':
          out += '\b';
          break;
        case 'f':
          out += '\f';
          break;
        case 'u':
        {
          if (at + 4 > s.size()) return false;
          uint32_t code{0};
          for (int i = 0; i < 4; ++i)
          {
            const char h{s[at++]};
            code <<= 4;
            if (h >= '0' && h <= '9')
              code |= static_cast<uint32_t>(h - '0');
            else if (h >= 'a' && h <= 'f')
              code |= static_cast<uint32_t>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F')
              code |= static_cast<uint32_t>(h - 'A' + 10);
            else
              return false;
          }
          appendUtf8(out, code);
          break;
        }
        default:
          out += e;  // \" \\ \/
      }
    }
    return false;
  }

  static bool parseValue(const std::string &s, size_t &at, Json &out, int depth)
  {
    if (depth > 32) return false;
    skipSpace(s, at);
    if (at >= s.size()) return false;
    const char c{s[at]};
    if (c == '{')
    {
      out = object();
      ++at;
      skipSpace(s, at);
      if (at < s.size() && s[at] == '}')
      {
        ++at;
        return true;
      }
      while (true)
      {
        skipSpace(s, at);
        std::string key;
        if (!parseString(s, at, key)) return false;
        skipSpace(s, at);
        if (at >= s.size() || s[at] != ':') return false;
        ++at;
        Json value;
        if (!parseValue(s, at, value, depth + 1)) return false;
        out.members[key] = std::move(value);
        skipSpace(s, at);
        if (at < s.size() && s[at] == ',')
        {
          ++at;
          continue;
        }
        if (at < s.size() && s[at] == '}')
        {
          ++at;
          return true;
        }
        return false;
      }
    }
    if (c == '[')
    {
      out = array();
      ++at;
      skipSpace(s, at);
      if (at < s.size() && s[at] == ']')
      {
        ++at;
        return true;
      }
      while (true)
      {
        Json value;
        if (!parseValue(s, at, value, depth + 1)) return false;
        out.values.push_back(std::move(value));
        skipSpace(s, at);
        if (at < s.size() && s[at] == ',')
        {
          ++at;
          continue;
        }
        if (at < s.size() && s[at] == ']')
        {
          ++at;
          return true;
        }
        return false;
      }
    }
    if (c == '"')
    {
      std::string value;
      if (!parseString(s, at, value)) return false;
      out = Json(std::move(value));
      return true;
    }
    if (s.compare(at, 4, "true") == 0)
    {
      at += 4;
      out = Json(true);
      return true;
    }
    if (s.compare(at, 5, "false") == 0)
    {
      at += 5;
      out = Json(false);
      return true;
    }
    if (s.compare(at, 4, "null") == 0)
    {
      at += 4;
      out = Json();
      return true;
    }
    const auto begin{at};
    while (at < s.size() && (std::isdigit(static_cast<unsigned char>(s[at])) || s[at] == '-' ||
                             s[at] == '+' || s[at] == '.' || s[at] == 'e' || s[at] == 'E'))
      ++at;
    if (at == begin) return false;
    char *end{nullptr};
    const auto number{std::strtod(s.substr(begin, at - begin).c_str(), &end)};
    if (!end || *end != '\0') return false;
    out = Json(number);
    return true;
  }

  Kind kind{Kind::Null};
  bool boolean{false};
  double number{0};
  std::string text;
  std::vector<Json> values;
  std::map<std::string, Json> members;
};
}  // namespace freeaudio::clap_wrapper::standalone::asio
