#include "config.hxx"
#include "../../system/linux_cores.hxx"
#include "../../../utils/logs.hxx"
#include "../../../utils/rapidjson.hxx"
#include "../../../utils/variables.hxx"

#include "embeded/scheduler/scripts/executor_sh.h"
#include "embeded/scheduler/scripts/functions_sh.h"

#include <iostream>
#include <fstream>
#include <tuple>
#include <unordered_map>
#include <unistd.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

ns_Executor::Config::Config(enum ns_Executor::Config::Type type, std::string const& name) 
    : type_(type), name_(name)
{}

ns_Executor::Config* ns_Executor::Config::BuildConfig(std::string const& name, rapidjson::Value const& node) {
  enum Type type = (enum Type)GetOrDefault<int>(node, "type", 
      (int)Config::Type::None);
  Config* config = nullptr;
  switch (type) {
    case Config::Type::Local:
      config = new LocalConfig(name);
      config->DoLoad(node);
      break;
    case Config::Type::None:
    default:
      throw std::runtime_error("Executor config type unknown: " + 
          std::to_string(type));
      break;
  }
  return config;
}

void ns_Executor::Config::Save(std::string const& name, rapidjson::Value& doc, 
    rapidjson::MemoryPoolAllocator<>& alloc) const {
  rapidjson::Value node(rapidjson::kObjectType);
  node.AddMember("name", rapidjson::Value(name.c_str(), alloc), alloc);
  node.AddMember("type", type_, alloc);
  DoSave(node, alloc);
  doc.AddMember(rapidjson::Value(name.c_str(), alloc), node, alloc);
}

ns_Executor::LocalConfig::LocalConfig(std::string const& name) 
    : Config(Config::Type::Local, name), nbCores_(0), 
    cores_(), scriptPath_("scripts"), logsSize_(16*1024*1024), 
    //cgroupPathSymbolic_("/sys/fs/cgroup/user.slice/user-${euid}.slice/user@${euid}.service/"),
    cgroupPathSymbolic_("/sys/fs/cgroup/scheduler.service"), 
    cgroupPath_(), cpuMaxLoad_(90), memMinRatio_(0.15), diskMinimumGB_(50), 
    defaultSMTMode_(ns_Schedule::SMT::Mode::Whole)
{
  uint64_t maxNbCores = ns_System::CoresStats::NbCores();

  ns_System::CoresTopology coresTopology = ns_System::CoresTopology(maxNbCores);
  nbCores_ = ns_System::CoresTopology::NbThreadPerCore();

  cores_.assign(maxNbCores, true);
  if (ns_System::CoresTopology::NbCPU() > 1) {
    auto const& nodes = coresTopology.Nodes();
    std::unordered_map<int64_t, std::vector<int64_t>> coresByCPU;
    int64_t cpuID = -1;
    for (ns_System::CoresTopologyView::sNumaInfos const& node : nodes) {
      if (node.id != 0) {
        continue;
      }
      for (auto const& [_, threads] : node.cores) {
        for(ns_System::CoresTopologyView::sCoreInfos const& thread : threads) {
          if (thread.id == 0) {
            cpuID = thread.cpuID;
          }
          coresByCPU[thread.cpuID].push_back(thread.id);
        }
      }
    }
    if (cpuID != -1) {
      for(int64_t core : coresByCPU[cpuID]) {
        if ((core >= 0) && (core < ((int64_t)cores_.size()))) {
          cores_[core] = false;
        }
      }
    }
  }

  std::string uid = std::to_string(geteuid());
  cgroupPath_ = std::filesystem::weakly_canonical(ResolveVariables(cgroupPathSymbolic_, 
      {{"euid", std::to_string(geteuid())}, {"uid", std::to_string(getuid())}}));
}

void ns_Executor::LocalConfig::Validate(bool forceInstall) const {
  uint64_t maxNbCores = ns_System::CoresStats::NbCores();
  if ((cores_.size() > maxNbCores) || ((nbCores_ > maxNbCores))) {
    throw std::runtime_error("Config of Local executor requires more cores than system have (" + 
        std::to_string(maxNbCores) + ")");
  }
  if (defaultSMTMode_ == ns_Schedule::SMT::Mode::UnSet) {
    throw std::runtime_error("Config of Local executor: smt must be \"whole\", (aka \"pairs\"), \"one\" or \"any\"");
  }
  uint64_t const threadsPerCore = ns_System::CoresTopology::NbThreadPerCore();
  if ((nbCores_ != 0) && (nbCores_ < threadsPerCore)) {
    LOGW << "Config of Local executor: nbCores " << nbCores_ << 
        " is less than a physical core (" << threadsPerCore <<
        " threads): steps in whole (pairs) or one mode cannot run" << Log::Flags::End;
  }
  auto discard = std::filesystem::canonical(scriptPath_);
  for(auto const& [ file, data, size ] : {
      std::tuple{ "executor.sh", Executor_Script_data, Executor_Script_size },
      std::tuple{ "functions.sh", Functions_Script_data, Functions_Script_size },
    }) {
    std::filesystem::path filePath = 
        std::filesystem::weakly_canonical(scriptPath_ / file);
    if (forceInstall || (!std::filesystem::exists(filePath))) {
      LOGI << "Creating missing required file " << filePath << Log::Flags::End;
      std::ofstream ofs(filePath, std::ios::binary);
      ofs.write(data, size);
      ofs.close();
      std::filesystem::permissions(filePath,
        std::filesystem::perms::owner_all |
        std::filesystem::perms::group_read | std::filesystem::perms::group_exec, 
        std::filesystem::perm_options::replace);
    }
  }
}

void ns_Executor::LocalConfig::DoLoad(rapidjson::Value const& node) {
  static ns_Executor::LocalConfig defaultLocalConfig("local");

  uint64_t maxNbCores = ns_System::CoresStats::NbCores();
  nbCores_ = 0;
  cores_.clear();
  if (node.HasMember("cores") && node["cores"].IsArray()) {
    const rapidjson::Value& arr = node["cores"];
    std::vector<uint64_t> indexes;
    for (rapidjson::SizeType i = 0; i < arr.Size(); ++i) {
      if (!arr[i].IsUint64()) {
        throw std::runtime_error("Config of Local executor require uint64 in cores list");
      }
      uint64_t coreIndex = arr[i].GetUint64();
      if (coreIndex >= maxNbCores) {
        throw std::runtime_error("Config of Local executor requires more cores than system have (" + 
            std::to_string(maxNbCores) + ")");
      }
      indexes.push_back(coreIndex);
    }
    cores_.assign(maxNbCores, false);
    for (auto const& index : indexes) {
      cores_[index] = true;
    }
  } else if (node.HasMember("excludeCores") && node["excludeCores"].IsArray()) {
    cores_.assign(maxNbCores, true);

    if (node.HasMember("nbCores") && node["nbCores"].IsUint64()) {
      nbCores_ = GetOrDefault<uint64_t>(node, "nbCores", defaultLocalConfig.nbCores_);
    } else {
      nbCores_ = maxNbCores;
    }

    const rapidjson::Value& arr = node["excludeCores"];
    for (rapidjson::SizeType i = 0; i < arr.Size(); ++i) {
      if (!arr[i].IsUint64()) {
        throw std::runtime_error("Config of Local executor require uint64 in cores list");
      }
      uint64_t coreIndex = arr[i].GetUint64();
      if (coreIndex >= maxNbCores) {
        throw std::runtime_error("Config of Local executor requires more cores than system have (" + 
            std::to_string(maxNbCores) + ")");
      }
      cores_[coreIndex] = false;
    }
  } else {
    nbCores_ = defaultLocalConfig.nbCores_;
    cores_ = defaultLocalConfig.cores_;
  }
  scriptPath_ = std::filesystem::weakly_canonical(
      GetOrDefault<std::string>(node, "scriptPath", defaultLocalConfig.scriptPath_))
      .string();
  logsSize_ = GetOrDefault(node, "logsSize", defaultLocalConfig.logsSize_);

  cgroupPathSymbolic_ = GetOrDefault<std::string>(node, "cgroupPath", defaultLocalConfig.cgroupPathSymbolic_);
  cgroupPath_ = std::filesystem::weakly_canonical(ResolveVariables(cgroupPathSymbolic_, 
      {{"euid", std::to_string(geteuid())}, {"uid", std::to_string(getuid())}}));

  cpuMaxLoad_ = GetOrDefault(node, "cpuMaxLoad", defaultLocalConfig.cpuMaxLoad_);
  memMinRatio_ = GetOrDefault(node, "memMinimumRatio", defaultLocalConfig.memMinRatio_);
  diskMinimumGB_ = GetOrDefault(node, "diskMinimumGB", defaultLocalConfig.diskMinimumGB_);
  ns_Schedule::SMT::Parse(
      GetOrDefault<std::string>(node, "smt", ns_Schedule::SMT::Label(defaultLocalConfig.defaultSMTMode_)), 
      defaultSMTMode_);
}

void ns_Executor::LocalConfig::DoSave(rapidjson::Value& node, 
    rapidjson::MemoryPoolAllocator<>& alloc) const {
  if (nbCores_ > 0) {
    node.AddMember("nbCores", nbCores_, alloc);
    rapidjson::Value coresArray(rapidjson::kArrayType);
    for (size_t i = 0; i < cores_.size(); ++i) {
      if (!cores_[i]) {
        coresArray.PushBack(static_cast<uint64_t>(i), alloc);
      }
    }
    node.AddMember("excludeCores", coresArray, alloc);
  } else {
    rapidjson::Value coresArray(rapidjson::kArrayType);
    for (size_t i = 0; i < cores_.size(); ++i) {
      if (cores_[i]) {
        coresArray.PushBack(static_cast<uint64_t>(i), alloc);
      }
    }
    node.AddMember("cores", coresArray, alloc);
  }
  node.AddMember("scriptPath", 
      rapidjson::Value(scriptPath_.c_str(), alloc), alloc);
  node.AddMember("logsSize", logsSize_, alloc);

  node.AddMember("cgroupPath", 
      rapidjson::Value(cgroupPathSymbolic_.c_str(), alloc), alloc);

  node.AddMember("cpuMaxLoad", cpuMaxLoad_, alloc);
  node.AddMember("memMinimumRatio", memMinRatio_, alloc);
  node.AddMember("diskMinimumGB", diskMinimumGB_, alloc);
  node.AddMember("smt", 
      rapidjson::Value(ns_Schedule::SMT::Label(defaultSMTMode_).c_str(), alloc), 
      alloc);
}
