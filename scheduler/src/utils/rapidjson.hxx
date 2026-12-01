#pragma once
#include <string>
#include <filesystem>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

bool ReadJSONFile(std::string const& file, rapidjson::Document& doc);
bool SaveJSONFile(std::string const& file, rapidjson::Value const& doc, bool pretty);

template<typename T, typename V> inline T const GetOrDefault(V& obj,
    char const* name, T const defaultValue);
std::filesystem::path GetOrDefaultPath(
    rapidjson::Value const& obj, char const* name,
    std::filesystem::path const defaultValue);
template<typename T, typename V> T Get(V& obj,
    char const* name);
std::filesystem::path GetPath(rapidjson::Value const& obj, 
    char const* name);

uint64_t ParseDurationToSeconds(const std::string& str);
uint64_t ParseDurationToMilliSeconds(const std::string& str);

template<typename T, typename V> inline T const GetOrDefault(V& obj,
    char const* name, T const defaultValue) {
  auto it = obj.FindMember(name);
  if (it != obj.MemberEnd()) {
    rapidjson::Value const& value = it->value;
    if constexpr (std::is_same_v<T, bool>) {
      if (value.IsBool()) return value.GetBool();
    } else if constexpr (std::is_integral_v<T>) {
      if (value.IsInt()) return static_cast<T>(value.GetInt());
      if (value.IsUint()) return static_cast<T>(value.GetUint());
      if (value.IsInt64()) return static_cast<T>(value.GetInt64());
      if (value.IsUint64()) return static_cast<T>(value.GetUint64());
    } else if constexpr (std::is_floating_point_v<T>) {
      if (value.IsDouble()) return static_cast<T>(value.GetDouble());
    } else if constexpr (std::is_same_v<T, std::string>) {
      if (value.IsString()) return std::string(value.GetString());
    } else if constexpr (std::is_same_v<T, rapidjson::Value::ConstObject>) {
      if (value.IsObject()) return value.GetObject();
    } else if constexpr (std::is_same_v<T, rapidjson::Value::ConstArray>) {
      if (value.IsArray()) return value.GetArray();
    } else if constexpr (std::is_same_v<T, rapidjson::Value const&>) {
      if (value.GetType() == defaultValue.GetType()) return value;
    }
  }
  return defaultValue;
}

inline std::filesystem::path GetOrDefaultPath(
    rapidjson::Value const& obj, char const* name,
    std::filesystem::path const defaultValue) {
  std::string value = GetOrDefault<std::string>(obj, name, defaultValue.string());
  return std::filesystem::weakly_canonical(std::filesystem::path(value));
}

template<typename T, typename V> inline T Get(V& obj,
    char const* name) {
  auto it = obj.FindMember(name);
  if (it != obj.MemberEnd()) {
    rapidjson::Value const& value = it->value;
    if constexpr (std::is_same_v<T, bool>) {
      if (value.IsBool()) return value.GetBool();
    } else if constexpr (std::is_integral_v<T>) {
      if (value.IsInt()) return static_cast<T>(value.GetInt());
      if (value.IsUint()) return static_cast<T>(value.GetUint());
      if (value.IsInt64()) return static_cast<T>(value.GetInt64());
      if (value.IsUint64()) return static_cast<T>(value.GetUint64());
    } else if constexpr (std::is_floating_point_v<T>) {
      if (value.IsDouble()) return static_cast<T>(value.GetDouble());
    } else if constexpr (std::is_same_v<T, std::string>) {
      if (value.IsString()) return std::string(value.GetString());
    } else if constexpr (std::is_same_v<T, rapidjson::Value::Object>) {
      if (value.IsObject()) return value.GetObject();
    } else if constexpr (std::is_same_v<T, rapidjson::Value::ConstObject>) {
      if (value.IsObject()) return value.GetObject();
    } else if constexpr (std::is_same_v<T, rapidjson::Value::Array>) {
      if (value.IsArray()) return value.GetArray();
    } else if constexpr (std::is_same_v<T, rapidjson::Value::ConstArray>) {
      if (value.IsArray()) return value.GetArray();
    } else if constexpr (std::is_same_v<T, rapidjson::Value&>) {
      return value;
    } else if constexpr (std::is_same_v<T, rapidjson::Value const&>) {
      return value;
    }
  }
  throw std::runtime_error(std::string("Missing field ") + name + " in JSON data");
}

template<typename T, typename V> inline bool Get(V& obj,
    char const* name, T& retval) {
  auto it = obj.FindMember(name);
  if (it != obj.MemberEnd()) {
    rapidjson::Value const& value = it->value;
    if constexpr (std::is_same_v<T, bool>) {
      if (value.IsBool()) { retval = value.GetBool(); return true; }
    } else if constexpr (std::is_integral_v<T>) {
      if (value.IsInt()) { retval = static_cast<T>(value.GetInt()); return true; }
      if (value.IsUint()) { retval = static_cast<T>(value.GetUint()); return true; }
      if (value.IsInt64()) { retval = static_cast<T>(value.GetInt64()); return true; }
      if (value.IsUint64()) { retval = static_cast<T>(value.GetUint64()); return true; }
    } else if constexpr (std::is_floating_point_v<T>) {
      if (value.IsDouble()) { retval = static_cast<T>(value.GetDouble()); return true; }
    } else if constexpr (std::is_same_v<T, std::string>) {
      if (value.IsString()) { retval = std::string(value.GetString()); return true; }
    } else if constexpr (std::is_same_v<T, rapidjson::Value::Object>) {
      if (value.IsObject()) { retval = value.GetObject(); return true; }
    } else if constexpr (std::is_same_v<T, rapidjson::Value::ConstObject>) {
      if (value.IsObject()) { retval = value.GetObject(); return true; }
    } else if constexpr (std::is_same_v<T, rapidjson::Value::Array>) {
      if (value.IsArray()) { retval = value.GetArray(); return true; }
    } else if constexpr (std::is_same_v<T, rapidjson::Value::ConstArray>) {
      if (value.IsArray()) { retval = value.GetArray(); return true; }
    } else if constexpr (std::is_same_v<T, rapidjson::Value&>) {
      retval = value;
      return true;
    } else if constexpr (std::is_same_v<T, rapidjson::Value const&>) {
      retval = value;
      return true;
    }
  }
  return false;
}

inline std::filesystem::path GetPath(
    rapidjson::Value const& obj, char const* name) {
  return std::filesystem::weakly_canonical(
      std::filesystem::path(Get<std::string>(obj, name)));
}

inline std::string ParseJSONObject(rapidjson::Value const& root, char const* name, bool mandatory) {
  auto it = root.FindMember(name);
  if (it == root.MemberEnd() || !it->value.IsObject()) {
    if (mandatory) {
      throw std::runtime_error(std::string("Missing field ") + name + " in JSON data");
    }
    return "{}";
  }
  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> writer(sb);
  it->value.Accept(writer);
  return sb.GetString();
}
