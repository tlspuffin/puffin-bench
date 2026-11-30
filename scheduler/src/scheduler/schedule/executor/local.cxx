#include "../duration_history.hxx"
#include "local.hxx"
#include <thread>
#include <chrono>
#include "../step.hxx"
#include "../../system/cpuset.hxx"
#include "../../../utils/logs.hxx"
#include "../../../utils/rapidjson.hxx"
#include "../../../utils/shell.hxx"
#include <signal.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <set>
#include <unordered_set>
#include <iostream>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <rapidjson/istreamwrapper.h>

#define UPDATE_CHILD_UMASK

#define FREE_ARG_STRINGS(args) for(char* string: args) free(string)

template<typename T>
static bool WriteCGroup(std::string const& filename, T const& value) {
  std::ofstream ofs(filename);
  if (!ofs.is_open()) {
    LOGE << "Unable to open " << filename << Log::Flags::End;
    return true;
  }
  ofs << value;
  ofs.close();
  if (ofs.fail()) {
    LOGE << "Unable to write " << value << " in " << filename << Log::Flags::End;
    return true;
  }
  return false;
}

// "3,4,17": CPUs as the steps get them (THEJOB_CORES) and as systemctl takes them (AllowedCPUs): ns_System::CpuList
using ns_System::CpuList;

// restricts the processes of a systemd slice to those CPUs (its sudo rule: scheduler configuration doc); false when
// refused
static bool SetSliceCpus(std::string const& slice, std::string const& cpus) {
  std::string const cmd = "sudo -n systemctl set-property " + slice + " AllowedCPUs=" + cpus + " 2>/dev/null";
  LOGD << cmd << Log::Flags::End;
  return std::system(cmd.c_str()) == 0;
}

ns_Executor::LocalTaskData::LocalTaskData() : cgroupPath_(), 
    os_memory_load_(-1), os_cores_load_(-1), 
    os_memory_max_load_(-1), os_cores_max_load_(-1), run_path_(), flag_file_()
{}

ns_Executor::LocalTaskData::LocalTaskData(rapidjson::Value const& config)
    : os_memory_load_(-1), os_cores_load_(-1), 
    os_memory_max_load_(-1), os_cores_max_load_(-1), run_path_(), flag_file_()
{
  if (!config.IsObject()) {
    throw std::runtime_error("LocalData JSON must be an object");
  }
  if (!config.HasMember("cgroup_path") || !config["cgroup_path"].IsString()) {
    throw std::runtime_error("LocalTaskData missing 'cgroup_path' string");
  }
  cgroupPath_ = Get<std::string>(config, "cgroup_path");

  if (config.HasMember("os_load") && config["os_load"].IsObject()) {
    rapidjson::Value const& loadJSON = config["os_load"];
    os_memory_load_ = Get<uint64_t>(loadJSON, "memory");
    os_cores_load_ = Get<uint64_t>(loadJSON, "cores");
    os_memory_max_load_ = Get<uint64_t>(loadJSON, "memory_max");
    os_cores_max_load_ = Get<uint64_t>(loadJSON, "cores_max");
  }

  run_path_ = Get<std::string>(config, "run_path");
  flag_file_ = Get<std::string>(config, "flag_file");
}

void ns_Executor::LocalTaskData::ToJSON(rapidjson::Value& out, 
    rapidjson::Document::AllocatorType& alloc) const {
  out.AddMember("cgroup_path", rapidjson::Value(cgroupPath_.c_str(), alloc), alloc);

  rapidjson::Value osLoad(rapidjson::kObjectType);
  osLoad.AddMember("memory", os_memory_load_, alloc);
  osLoad.AddMember("cores", os_cores_load_, alloc);
  osLoad.AddMember("memory_max", os_memory_max_load_, alloc);
  osLoad.AddMember("cores_max", os_cores_max_load_, alloc);
  out.AddMember("os_load", osLoad, alloc);
  out.AddMember("run_path", rapidjson::Value(run_path_.c_str(), alloc), alloc);
  out.AddMember("flag_file", rapidjson::Value(flag_file_.c_str(), alloc), alloc);
}


ns_Executor::LocalData::LocalData(uint32_t nbCores) 
    : process_status_(Internal), fdCaptureThread_(2), 
    pipeFDOut{-1, -1}, pipeFDErr{-1, -1}, os_memory_load_(0), 
    os_cores_load_(nbCores), os_memory_max_load_(0), os_cores_max_load_(0)
{}

ns_Executor::LocalData::LocalData(rapidjson::Value const& config) 
    : process_status_(External), fdCaptureThread_(2), 
    pipeFDOut{-1, -1}, pipeFDErr{-1, -1}, os_memory_load_(0), 
    os_memory_max_load_(0), os_cores_max_load_(0)
{
  if (!config.IsObject()) {
    throw std::runtime_error("LocalData JSON must be an object");
  }
  if (!config.HasMember("cores") || !config["cores"].IsArray()) {
    throw std::runtime_error("LocalData missing 'cores' array");
  }
  rapidjson::Value const& coresArray = config["cores"];
  for (rapidjson::SizeType i = 0; i < coresArray.Size(); i++) {
    if (!coresArray[i].IsUint64()) {
      throw std::runtime_error("Invalid core value at index " + std::to_string(i));
    }
    cores_.push_back(coresArray[i].GetUint64());
  }
  // (records of earlier versions have neither: logical CPUs, nothing idle)
  if (config.HasMember("idle_cores") && config["idle_cores"].IsArray()) {
    for (auto const& core : config["idle_cores"].GetArray()) {
      if (core.IsUint64()) {
        idle_cores_.push_back(core.GetUint64());
      }
    }
  }
  if (config.HasMember("smt_mode") && config["smt_mode"].IsString()) {
    smt_mode_ = config["smt_mode"].GetString();
  }
  run_path_ = Get<std::string>(config, "run_path");
  pid_ = Get<uint64_t>(config, "pid");

  artefacts_file_ = Get<std::string>(config, "artefacts_file");

  fatalerror_file_ = Get<std::string>(config, "fatalerror_file");
  done_file_ = Get<std::string>(config, "done_file");

  launcher_file_ = Get<std::string>(config, "launcher_file");
  user_state_file_ = Get<std::string>(config, "user_state_file");
  step_parameters_file_ = Get<std::string>(config, "step_parameters_file");

  cgroup_path_ = Get<std::string>(config, "cgroup_path");

  if (config.HasMember("os_load") && config["os_load"].IsObject()) {
    rapidjson::Value const& loadJSON = config["os_load"];
    os_memory_load_ = Get<uint64_t>(loadJSON, "memory");
    if ((!loadJSON.HasMember("cores")) || (!loadJSON["cores"].IsArray())) {
      throw std::runtime_error("Missing cores array in load object");
    }
    rapidjson::Value const& coresJSON = loadJSON["cores"];
    os_cores_load_.reserve(coresJSON.Size());
    for (size_t i=0; i<coresJSON.Size(); ++i) {
      if (!coresJSON[i].IsUint64()) {
        throw std::runtime_error("Error cores array contains non-numbers");
      }
      os_cores_load_.push_back(coresJSON[i].GetUint64());
    }
    os_memory_max_load_ = Get<uint64_t>(loadJSON, "memory_max");
    os_cores_max_load_ = Get<uint64_t>(loadJSON, "cores_max");
  } else {
    os_cores_load_.resize(cores_.size(), 0);
  }
}

void ns_Executor::LocalData::ToJSON(rapidjson::Value& out, 
    rapidjson::Document::AllocatorType& alloc) const {
  rapidjson::Value cores(rapidjson::kArrayType);
  for (auto core : cores_) {
    cores.PushBack(core, alloc);
  }
  out.AddMember("cores", cores, alloc);
  rapidjson::Value idle(rapidjson::kArrayType);
  for (auto core : idle_cores_) {
    idle.PushBack(core, alloc);
  }
  out.AddMember("idle_cores", idle, alloc);
  out.AddMember("smt_mode", rapidjson::Value(smt_mode_.c_str(), alloc), alloc);
  out.AddMember("run_path", rapidjson::Value(run_path_.c_str(), alloc), alloc);
  out.AddMember("pid", static_cast<uint64_t>(pid_), alloc);

  out.AddMember("artefacts_file", rapidjson::Value(artefacts_file_.c_str(), alloc), alloc);

  out.AddMember("fatalerror_file", rapidjson::Value(fatalerror_file_.c_str(), alloc), alloc);
  out.AddMember("done_file", rapidjson::Value(done_file_.c_str(), alloc), alloc);

  out.AddMember("launcher_file", rapidjson::Value(launcher_file_.c_str(), alloc), alloc);
  out.AddMember("user_state_file", rapidjson::Value(user_state_file_.c_str(), alloc), alloc);
  out.AddMember("step_parameters_file", rapidjson::Value(step_parameters_file_.c_str(), alloc), alloc);

  out.AddMember("cgroup_path", rapidjson::Value(cgroup_path_.c_str(), alloc), alloc);

  rapidjson::Value osLoad(rapidjson::kObjectType);
  osLoad.AddMember("memory", os_memory_load_, alloc);
  rapidjson::Value osCoresLoad(rapidjson::kArrayType);
  for(uint8_t load: os_cores_load_) {
    osCoresLoad.PushBack(load, alloc);
  }
  osLoad.AddMember("cores", osCoresLoad, alloc);
  osLoad.AddMember("memory_max", os_memory_max_load_, alloc);
  osLoad.AddMember("cores_max", os_cores_max_load_, alloc);
  out.AddMember("os_load", osLoad, alloc);
}

ns_Executor::Local::Local(std::string const& name, ns_Executor::LocalConfig const& config, 
    uint16_t serverPort, ns_System::Linux& os)
    : Executor(name), config_(config), os_(os), nbCoresUsed_(0), 
      nbCoresMax_(config_.nbCores_), nbCoresDefault_(0), nbCoresLimit_(0), nbCoresUntilMs_(0), 
      coresFree_(config_.cores_), nbChild_(0), 
      serverPort_(serverPort), cgroupRoot_(config.cgroupPath_), 
      cgroupRootCapabilities_(0),
      cpuMaxLoad_(config_.cpuMaxLoad_), memMinAllowed_(0), 
      defaultSMTMode_(config.defaultSMTMode_)
{
  static int setProcessReaper = prctl(PR_SET_CHILD_SUBREAPER, 1);
  if (setProcessReaper < 0) {
    int savedErrno = errno;
    throw std::runtime_error(std::string("Failed to enable subreaper mode: ") + 
        std::strerror(savedErrno));
  }

  cgroupRootCapabilities_ = DetectCGroupSupport(cgroupRoot_, cgroupRootCapabilitiesString_);
  LOGI << "CGroup are " << (cgroupRoot_.empty() ? "des" : "") << "activated" << Log::Flags::End;

  // the layout of the CPUs, for the choice of whole physical cores (smt)
  LOGI << "CPUs: " << os_.Cores().NbCPU() << " physical cores of up to " <<
      os_.Cores().NbThreadPerCore() << " threads; steps get " << ns_Schedule::SMT::Label(defaultSMTMode_) <<
      " (smt) unless their task asks otherwise (SMT_MODE)" << Log::Flags::End;

  // The CPUs of the steps are kept from the other processes of the machine: users (user.slice), services and their
  // containers (system.slice: e.g. Docker's), virtual machines and containers of systemd-machined (machine.slice), by
  // restricting those slices to the CPUs no step holds (sudo systemctl set-property, see UpdateSlicesCpuset). A slice
  // the scheduler runs in is left alone, as is one whose update is refused (no sudo rule for it).
  // At start every slice gets all the CPUs back.
  if (cgroupRootCapabilities_ & 2) {
    std::string const allCpus = "0-" + std::to_string(coresFree_.size() - 1);
    for (std::string const slice : { "user.slice", "system.slice", "machine.slice" }) {
      if (cgroupRoot_.string().find("/" + slice + "/") != std::string::npos) {
        LOGI << slice << ": the scheduler runs in it, CPU reservation not applied to it" << Log::Flags::End;
        continue;
      }
      std::error_code ec;
      if ((slice != "user.slice") && !std::filesystem::exists("/sys/fs/cgroup/" + slice, ec)) {
        continue;
      }
      if (SetSliceCpus(slice, allCpus)) {
        slicesRestricted_.push_back(slice);
        LOGI << slice << " CPU reservation enabled" << Log::Flags::End;
      } else {
        LOGW << "sudo systemctl set-property " << slice << " not available: its processes may run on the CPUs of the "
             << "steps (a sudo rule for it enables the reservation)" << Log::Flags::End;
      }
    }
    // the scheduler's own threads (its server cgroup, DetectCGroupSupport: the archiver compressing a task's artefacts
    // while other steps run) are kept off the CPUs of the steps as well (UpdateSlicesCpuset): all of them at start
    serverCgroup_ = cgroupRoot_.parent_path() / "server";
    if (!ns_System::WriteCgroupCpus(serverCgroup_, allCpus)) {
      LOGW << serverCgroup_ << "/cpuset.cpus not writable: the scheduler's threads may run on the CPUs of the steps" << Log::Flags::End;
      serverCgroup_.clear();
    }
  }

  for (size_t i = 0; i < config_.cores_.size(); ++i) {
    if (config_.cores_[i]) {
      ++nbCoresLimit_;
    }
  }
  if (nbCoresMax_ == 0) {
    coresFree_ = config_.cores_;
    nbCoresMax_ = nbCoresLimit_;
  }
  if (nbCoresMax_ > nbCoresLimit_) {
    nbCoresMax_ = nbCoresLimit_;
  }
  nbCoresDefault_ = nbCoresMax_;

  memMinAllowed_ = double(os.Memory().Total()) * config_.memMinRatio_;
}

ns_Executor::Local::~Local() {
  if (!cgroupRoot_.empty()) {
    std::error_code ec;
    std::filesystem::remove(cgroupRoot_, ec);
    if (ec) {
      LOGE << "Failled to remove cgroup " << cgroupRoot_ << 
          " code: " << ec.value() << ": " << ec.message() << Log::Flags::End;
    }
  }

}

 uint64_t ns_Executor::Local::CanRun(ns_Schedule::Step* step, ns_Schedule::SMT::Mode& supportedMode) const {
  ns_Schedule::SMT::Mode smtMode = step->request_smt_mode_;
  if (smtMode == ns_Schedule::SMT::Mode::UnSet) {
    smtMode = defaultSMTMode_;
  }
  uint64_t nbCores = step->nb_cores_;
  if (smtMode != ns_Schedule::SMT::Mode::Any) {
    std::pair<uint64_t, std::vector<std::vector<uint64_t>>> cores = SuggestCores(*step, config_.cores_, false, smtMode);
    if (cores.first != 0) {
      nbCores = cores.first;
    } else {
      smtMode = ns_Schedule::SMT::Mode::Any;
    }
  }
  bool success = (nbCores > 0) && (nbCores <= std::max(nbCoresDefault_, nbCoresMax_));
  supportedMode = success ? smtMode : ns_Schedule::SMT::Mode::UnSet;
  return success ? nbCores : 0;
}

bool ns_Executor::Local::SetMaxCores(uint64_t maxCores, uint64_t durationSec, std::string& error) {
  std::lock_guard<std::mutex> lock(coresLock_);
  if (maxCores == 0) {
    nbCoresMax_ = nbCoresDefault_;
    nbCoresUntilMs_ = 0;
    LOGI << "Maximum of cores: back to the default " << nbCoresDefault_ << Log::Flags::End;
    return true;
  }
  if (maxCores > nbCoresLimit_) {
    error = "at most " + std::to_string(nbCoresLimit_) + " cores (the cores of the configuration)";
    return false;
  }
  if ((durationSec == 0) || (durationSec > 7 * 24 * 3600)) {
    error = "the duration must be between 1 second and 7 days";
    return false;
  }
  nbCoresMax_ = maxCores;
  nbCoresUntilMs_ = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count()) + durationSec * 1000;
  LOGI << "Maximum of cores: " << maxCores << " for " << durationSec << " s (default " << nbCoresDefault_ << ", "
       << nbCoresUsed_ << " in use)" << Log::Flags::End;
  return true;
}

void ns_Executor::Local::CheckMaxCoresExpiry() {
  std::lock_guard<std::mutex> lock(coresLock_);
  if (nbCoresUntilMs_ == 0) {
    return;
  }
  uint64_t const now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  if (now >= nbCoresUntilMs_) {
    LOGI << "Maximum of cores: the temporary " << nbCoresMax_ << " ended, back to " << nbCoresDefault_ << Log::Flags::End;
    nbCoresMax_ = nbCoresDefault_;
    nbCoresUntilMs_ = 0;
  }
}

bool ns_Executor::Local::TaskPrepareToRun(ns_Schedule::Task* task) {
  if (task->executor_data_ == nullptr) {
    task->executor_data_ = new LocalTaskData();
  }
  LocalTaskData* localtaskData = dynamic_cast<LocalTaskData*>(task->executor_data_);
  if (localtaskData == nullptr) {
    return false;
  }

  localtaskData->run_path_ = task->run_root_path_ / "executor";
  localtaskData->flag_file_ = localtaskData->run_path_ / ".flag";

  if (cgroupRoot_.empty()) {
    localtaskData->cgroupPath_.clear();
    return true;
  }
  localtaskData->cgroupPath_ = cgroupRoot_ / std::to_string(task->id_);
  std::error_code ec;
  if ((!std::filesystem::create_directory(localtaskData->cgroupPath_, ec)) || ec) {
    localtaskData->cgroupPath_.clear();
    return true;
  }

  if (cgroupRootCapabilitiesString_.empty()) {
    return true;
  }

  if (WriteCGroup(localtaskData->cgroupPath_ / "cgroup.subtree_control", cgroupRootCapabilitiesString_)) {
    std::filesystem::remove(localtaskData->cgroupPath_);
    localtaskData->cgroupPath_.clear();
    return true;
  }

  return true;
}

bool ns_Executor::Local::TaskFinalize(ExecutorTaskData* data, ns_Schedule::Task* task) {
  ns_Executor::LocalTaskData* localTaskData = 
      dynamic_cast<ns_Executor::LocalTaskData*>(data);
  if (localTaskData == nullptr) {
    throw std::runtime_error("No ns_Executor::LocalTaskData* in task_->executor_data_");
  }
  if (!localTaskData->flag_file_.empty()) {
    std::ifstream ifs(localTaskData->flag_file_);
    if (ifs.is_open()) {
      task->flag_.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    } else {
      LOGE << "Unable to access flag file " << localTaskData->flag_file_ << " for task " << 
          task->id_ << Log::Flags::End;
    }
  }

  if (cgroupRoot_.empty()) {
    return true;
  }
  LocalTaskData* localData = dynamic_cast<LocalTaskData*>(data);
  if (localData == nullptr) {
    return false;
  }
  std::error_code ec;
  return std::filesystem::remove(localData->cgroupPath_, ec) && (!ec);
}

std::list<ns_Schedule::Step*> ns_Executor::Local::FindRunnableSteps(
    std::list<ns_Schedule::Step*> const& steps) {
  std::list<ns_Schedule::Step*> result;

  GatherStats();
  // a temporary maximum of cores ends here (also when nothing waits)
  CheckMaxCoresExpiry();

  if (steps.empty()) {
    return result;
  }

  uint64_t freeMemory = stats_.freeMemory;
  uint64_t nbCoresFree = FreeCores();
  std::vector<bool> freeMap;
  {
    std::lock_guard<std::mutex> lock(coresLock_);
    freeMap = coresFree_;
  }

  if (stats_.cores > cpuMaxLoad_) {
  //if ((!(cgroupRootCapabilities_ & 2)) && (stats_.cores > cpuMaxLoad_)) {
    return result;
  }
  if (freeMemory < memMinAllowed_) {
    return result;
  }
  freeMemory -= memMinAllowed_;
  // too little free disk on the run and export storage: running steps go on, new ones wait (a full disk makes the
  // builds and the archives of the tasks fail)
  diskBlocked_ = (config_.diskMinimumGB_ > 0) && (MinFreeDisk() < config_.diskMinimumGB_ * 1024 * 1024 * 1024);
  if (diskBlocked_) {
    return result;
  }

  int64_t priority = (*steps.begin())->task_->priority_;
  bool stepSkiped = false;

  for(auto const step : steps) {
    if (step->task_->executor_ != this) {
      continue;
    }
    int64_t curPriority = step->task_->priority_;
    if (curPriority != priority) {
      if (stepSkiped) {
        break;
      }
      priority = curPriority;
    }

    // the CPUs it consumes (with the idle threads of its physical cores), and whether they can be found: the
    // allocations of the steps accepted before it are played on a copy of the free CPUs
    uint64_t memoryRequired = step->memory_max_;
    bool placed = step->IsReady() && 
        !((memoryRequired > 0) && (memoryRequired > freeMemory));
    uint64_t nbCoresRequired = 0;
    if (placed) {
      auto [nbCoresUsed, cpus] = SuggestCores(*step, freeMap, true, step->request_smt_mode_);
      nbCoresRequired = nbCoresUsed;
      placed = (nbCoresRequired <= nbCoresFree) && (!cpus.empty());
      if (placed) {
        for(std::vector<uint64_t> const& cpu: cpus) {
          for(uint64_t const coreID: cpu) {
            freeMap[coreID] = false;
          }
        }
      }
    }
    if (!placed) {
      stepSkiped |= step->IsPending();
      continue;
    }
    nbCoresFree -= nbCoresRequired;
    freeMemory -= memoryRequired;
    {
      std::stringstream oss;
      oss << "Can run step " << step->task_->id_ << " / " << step->ID() << 
          " requires " << nbCoresRequired << " cores, left " << nbCoresFree << 
          " cores " << ", memory " << memoryRequired << ", left " << freeMemory;
      LOGD << oss.str() << Log::Flags::End;
    }
    result.push_back(step);
  }

  return result;
}

void ns_Executor::Local::EstimatedStepsStartTime(std::list<ns_Schedule::Step*> const& steps) const {
  if (steps.empty()) {
    return;
  }

  for (auto step : steps) {
    if (step->task_->executor_ != this) {
      continue;
    }
    step->task_->estimatedEndTime_ = 0;
  }

  uint64_t freeCores = nbCoresMax_;
  std::vector<uint64_t> cores(nbCoresMax_, 0);
  std::vector<uint64_t> indexFreeCores(freeCores);
  for(uint64_t i=0; i<freeCores; ++i) {
    indexFreeCores[i] = i;
  }
  uint64_t const nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  // the simulated time of the estimate: now, then the successive ends of busy cores (advance below)
  uint64_t minTime = nowMs;

  std::unordered_set<ns_Schedule::Step*> stepsSet;
  std::list<ns_Schedule::Step*> currentSteps;
  for(auto step : steps) {
    if (step->task_->executor_ != this) {
      continue;
    }
    if (step->IsPending()) {
      if (step->nb_cores_reserved_ > nbCoresMax_) {
        for(auto step : steps) {
          if (step->task_->executor_ != this) {
            continue;
          }
          if (step->IsPending()) {
            step->estimatedStartTime_ = 0;
            step->task_->estimatedEndTime_ = 0;
          }
        }
        return;
      }
      step->estimatedStartTime_ = 0;
      auto const& [_, success] = stepsSet.insert(step);
      if (success) {
        currentSteps.push_back(step);
      }
    } else {
      if (step->IsRunning()) {
        uint64_t const consumed = step->nb_cores_reserved_;
        if (consumed > freeCores) {
          for(auto step : steps) {
            if (step->task_->executor_ != this) {
              continue;
            }
            if (step->IsPending()) {
              step->estimatedStartTime_ = 0;
              step->task_->estimatedEndTime_ = 0;
            }
          }
          return;
        }
        // from the durations of the same step in past tasks (see DurationHistory)
        uint64_t endTime = ns_Schedule::DurationHistory::Instance().EstimatedEnd(*step, nowMs);
        if (step->dependencies_.empty() && (step->task_->estimatedEndTime_ < endTime)) {
          step->task_->estimatedEndTime_ = endTime;
        }
        cores[freeCores-1] = endTime;
        for(uint64_t i=1; i<consumed; ++i) {
          cores[(freeCores-1)-i] = endTime;
        }
        freeCores -= consumed;
      }

      for(ns_Schedule::Step* child: step->dependencies_) {
        bool available = true;
        for(ns_Schedule::Step* parent: child->depend_from_) {
          if (parent->estimatedStartTime_ == 0) {
            available = false;
            break;
          }
        }
        if (!available) {
          continue;
        }
        auto const& [_, success] = stepsSet.insert(child);
        if (success) {
          child->estimatedStartTime_ = 0;
          currentSteps.push_back(child);
        }
      }
    }
  }
  if (currentSteps.empty()) {
    return;
  }
  // Moves the simulated time to the next end of a busy core; every core busy until then or earlier is free. The
  // former version only freed the cores ending exactly then: a step could then never fit, the next end became
  // "infinite" and this loop spun for ever, holding the schedule lock (submissions hung, the stop never ended).
  // Returns false when no core gets free later: nothing more can be estimated.
  auto advance = [&]() -> bool {
    uint64_t next = std::numeric_limits<uint64_t>::max();
    for (uint64_t i = 0; i < nbCoresMax_; ++i) {
      if ((cores[i] > minTime) && (cores[i] < next)) {
        next = cores[i];
      }
    }
    if (next == std::numeric_limits<uint64_t>::max()) {
      return false;
    }
    minTime = next;
    freeCores = 0;
    for (uint64_t i = 0; i < nbCoresMax_; ++i) {
      if (cores[i] <= minTime) {
        indexFreeCores[freeCores++] = i;
      }
    }
    return true;
  };
  if ((freeCores == 0) && !advance()) {
    return;
  }
  // a guard against any other way of not progressing: the estimate is only informative
  uint64_t iterations = 0;
  uint64_t const maxIterations = 1000 + 100 * currentSteps.size() * (nbCoresMax_ + 1);

  auto stepStart = currentSteps.begin();
  int64_t priority = (*stepStart)->task_->priority_;
  bool skipped = false;
  auto stepIT = stepStart;
  while(true) {
    if (++iterations > maxIterations) {
      LOGW << "Estimated start times: stopped after " << iterations << " iterations (" << currentSteps.size() <<
          " steps left)" << Log::Flags::End;
      return;
    }
    int64_t curPriority = priority;
    if (stepIT != currentSteps.end()) {
      ns_Schedule::Step& step = *(*stepIT);
      curPriority = step.task_->priority_;
    }
    if ((curPriority < priority) || (stepIT == currentSteps.end())) {
      if (skipped) {
        stepIT = stepStart;
        skipped = false;
        if (!advance()) {
          return;
        }
        continue;
      } else if (stepIT == currentSteps.end()) {
        break;
      }
      priority = curPriority;
      stepStart = stepIT;
    }
    ns_Schedule::Step& step = *(*stepIT);
    if (!step.IsPending() || step.estimatedStartTime_ != 0) {
      ++stepIT;
      continue;
    }
    uint64_t notStartBefore = 0;
    for (ns_Schedule::Step* parent : step.depend_from_) {
      notStartBefore = std::max(notStartBefore, EstimatedFinishTime(parent));
    }
    uint64_t const consumed = step.nb_cores_reserved_;
    if ((consumed <= freeCores) && (minTime >= notStartBefore)) {
      step.estimatedStartTime_ = minTime;
      uint64_t const stepDuration = ns_Schedule::DurationHistory::Instance().Estimate(step);
      // the task ends with its last steps: their estimated end, not their start
      if (step.dependencies_.empty() && (step.task_->estimatedEndTime_ < minTime + stepDuration)) {
        step.task_->estimatedEndTime_ = minTime + stepDuration;
      }

      bool firstChild = true;
      for(ns_Schedule::Step* child: step.dependencies_) {
        bool available = true;
        for(ns_Schedule::Step* parent: child->depend_from_) {
          if (parent->estimatedStartTime_ == 0) {
            available = false;
            break;
          }
        }
        if (!available) {
          continue;
        }
        child->estimatedStartTime_ = 0;
        auto childIT = currentSteps.insert(stepIT, child);
        if (firstChild && (stepIT == stepStart)) {
          stepStart = childIT;
        }
        firstChild = false;
        skipped = true;
      }
      bool stepITisStart = stepIT == stepStart;
      stepIT = currentSteps.erase(stepIT);
      if (stepITisStart) {
        stepStart = stepIT;
      }

      uint64_t endTime = minTime + stepDuration;
      for(uint64_t i=0; i<consumed; ++i) {
        cores[indexFreeCores[(freeCores - 1) - i]] = endTime;
      }
      freeCores -= consumed;
      if (freeCores == 0) {
        if (!advance()) {
          return;
        }
        if (skipped) {
          stepIT =  stepStart;
          skipped = false;
          continue;
        }
      }
    } else {
      skipped = true;
      ++stepIT;
    }
  }
}

inline bool RedirectOutput(int outhandler, int errhandler){
  return ((close(1) == 0) && (dup(outhandler) == 1) && (close(outhandler) == 0) &&
      (close(2) == 0) && (dup(errhandler) == 2) && (close(errhandler) == 0));
}

void ns_Executor::Local::Execute(ns_Schedule::Step& step) {
  if (step.nb_cores_ == 0) {
    throw std::runtime_error("Fatal error: a step required a number of core");
  }

  LocalData* localData = nullptr;
  std::error_code ec;
  int syncFD[4] = { -1, -1, -1, -1 };
  char const * execScript = nullptr;
  char* const * parametersScript = nullptr;
  std::vector<char*> args_chars;
  pid_t pid = -1;
  char childError[256] = {};

  try {

    LocalTaskData* localTaskData = 
        dynamic_cast<ns_Executor::LocalTaskData*>(step.task_->executor_data_);
    if (localTaskData == nullptr) {
      throw std::runtime_error("No ns_Executor::LocalTaskData* in task_->executor_data_");
    }

    localData = new LocalData(step.nb_cores_);
    if (step.group_id_ == 0) {
      localData->run_path_ = localTaskData->run_path_ / step.ID();
      localData->artefacts_file_ = localTaskData->run_path_ / (step.ID() + "-artefacts.json");
    } else {
      localData->run_path_ = localTaskData->run_path_ / step.GID();
      localData->artefacts_file_ = localTaskData->run_path_ / (step.GID() + "-artefacts.json");
    }
    localData->fatalerror_file_ = localTaskData->run_path_ / ("fe-" + step.ID());
    localData->done_file_ = localTaskData->run_path_ / (".done-" + step.ID());

    localData->launcher_file_ = localTaskData->run_path_ / (step.ID() + "-launcher");
    localData->user_state_file_ = localTaskData->run_path_ / (step.ID() + "-userstate");
    localData->step_parameters_file_ = localTaskData->run_path_ / (step.ID() + "-parameters");

    step.executor_data_ = localData;

    if (!std::filesystem::create_directories(localData->run_path_, ec)) {
      if ((step.group_status_ == ns_Schedule::Step::stepsGroup_None_) || 
          (step.group_status_ == ns_Schedule::Step::stepsGroup_Begin_) || 
          (ec.value() != 0)) {
        throw std::runtime_error(
            std::string("create dir ") + localData->run_path_.string() + 
            std::string(" failed: errno=") + std::to_string(ec.value()) +
            " (" + ec.message() + ")"
        );
      }
    }
#ifdef UPDATE_CHILD_UMASK
    else {
      std::filesystem::permissions(localData->run_path_, 
          std::filesystem::perms::owner_all | std::filesystem::perms::group_read | 
          std::filesystem::perms::group_exec | std::filesystem::perms::others_read | 
          std::filesystem::perms::others_exec, ec);
    }
#endif

    if (pipe(localData->pipeFDOut) != 0) {
      int savedErrno = errno;
      throw std::runtime_error(
          std::string("creation of pipe for stdout failed: ") + std::to_string(savedErrno) +
          " (" + std::strerror(savedErrno) + ")"
      );
    }
    if (fcntl(localData->pipeFDOut[1], F_SETPIPE_SZ, 1048576) == -1) {
      LOGW << "Unable to upgrade stdout pipe buffer size for " << step.task_->id_ << "/" << step.ID() << Log::Flags::End;
    }
    if (pipe(localData->pipeFDErr) != 0) {
      int savedErrno = errno;
      throw std::runtime_error(
          std::string("creation of pipe for stderr failed: ") + std::to_string(savedErrno) +
          " (" + std::strerror(savedErrno) + ")"
      );
    }
    if (fcntl(localData->pipeFDErr[1], F_SETPIPE_SZ, 1048576) == -1) {
      LOGW <<"Unable to upgrade stderr pipe buffer size for " << step.task_->id_ << "/" << step.ID() << Log::Flags::End;
    }
    if (!localData->fdCaptureThread_.AddFD(localData->pipeFDOut[0], 
        new ns_Executor::MemoryRing{step.stdout_, config_.logsSize_})) {
      throw std::runtime_error(
          std::string("adding rotation log for stdout failed: ") + step.stdout_.c_str()
      );
    }
    if (!localData->fdCaptureThread_.AddFD(localData->pipeFDErr[0], 
        new ns_Executor::MemoryRing{step.stderr_, config_.logsSize_})) {
      throw std::runtime_error(
          std::string("adding rotation log for stderr failed: ") + step.stderr_.c_str()
      );
    }
    int outhandler = localData->pipeFDOut[1];
    int errhandler = localData->pipeFDErr[1];

    localData->cgroup_path_.clear();
    if (!cgroupRoot_.empty()) {
      localData->cgroup_path_ = cgroupRoot_ / std::to_string(step.TaskID()) / step.ID();
    }

    ns_Schedule::SMT::Mode smt = ns_Schedule::SMT::Mode::UnSet;
    std::tie(localData->cores_, localData->idle_cores_) = AssignCores(step, smt);
    if (localData->cores_.empty()) {
      throw std::runtime_error("Unable to allocate compute resources");
    }
    step.nb_cores_reserved_ = localData->cores_.size() + localData->idle_cores_.size();
    localData->smt_mode_ = ns_Schedule::SMT::Label(smt);

    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, syncFD) != 0) {
      int savedErrno = errno;
      throw std::runtime_error(std::string("Unable to create the sync pipe: ") + 
          strerror(savedErrno) + ": " + std::to_string(savedErrno));
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, &syncFD[2]) != 0) {
      int savedErrno = errno;
      throw std::runtime_error(std::string("Unable to create the sync error pipe: ") + 
          strerror(savedErrno) + ": " + std::to_string(savedErrno));
    }

    std::vector<std::string> args_strings = BuildExecutorArgs(step);
    // Test of empty delayed after fork
    for(std::string const& arg: args_strings) {
      args_chars.push_back(strdup(arg.c_str()));
    }
    args_chars.push_back(nullptr);
    parametersScript = args_chars.data();

    std::filesystem::path script = config_.scriptPath_ / "executor.sh";
    execScript = script.c_str();

    char const* fatalerrorFilename = localData->fatalerror_file_.c_str();

    pid = fork();
    if (pid == 0) {
      close(syncFD[1]);
      close(syncFD[2]);

  #ifdef UPDATE_CHILD_UMASK
      umask(0022);
  #endif

      uint8_t go;
      int retvalRead = 0;
      do {
        retvalRead = read(syncFD[0], &go, 1);
      } while((retvalRead == -1) && (errno == EINTR));
      if ((retvalRead != 1) || (go != 1)) {
        int fd = open(fatalerrorFilename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        write(fd, &errno, sizeof(int));
        close (fd);
        sync();
        _exit(-1);
      }

      pid_t spid = setsid();
      if (spid == -1) {
        write(syncFD[3], "setsid", strlen("setsid"));
        _exit(-1);
      }
      if (chdir(localData->run_path_.c_str()) != 0) {
        write(syncFD[3], "chdir", strlen("chdir"));
        _exit(-1);
      }

      if (!RedirectOutput(outhandler, errhandler)) {
        write(syncFD[3], "RedirectOutput", strlen("RedirectOutput"));
        _exit(-1);
      }

      close_range(3, syncFD[3] - 1, 0);
      close_range(syncFD[3] + 1, ~0U, 0);

      int retval = execv(execScript, parametersScript);
      int errnoSaved = errno;
      write(syncFD[3], "execv", strlen("execv"));

      int fd = open(fatalerrorFilename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      write(fd, &retval, sizeof(int));
      write(fd, &errnoSaved, sizeof(int));
      close (fd);
      sync();

      _exit(-1);
    }

    if (pid == -1) {
      int errnoSaved = errno;
      throw std::runtime_error("Local Executor failed to fork " + 
          std::to_string(step.step_id_) + " : " + std::strerror(errnoSaved));
    }
    localData->pid_ = pid;

    if (args_strings.empty()) {
      throw std::runtime_error("unable to build executors args");
    }

    close(syncFD[0]);
    syncFD[0] = -1;
    close(syncFD[3]);
    syncFD[3] = -1;

    for(auto ptr : args_chars) {
      if (ptr != nullptr) free(ptr);
    }
    args_chars.clear();

    std::string const cores = CpuList(localData->cores_);
    if (!cgroupRoot_.empty()) {
      std::filesystem::create_directories(localData->cgroup_path_, ec);
      if (ec) {
        throw std::runtime_error("Unable to create " + localData->cgroup_path_.string() + ": " + ec.message());
      }

      if ((cgroupRootCapabilities_ & 1) && (step.memory_max_ > 0)) {
        if (WriteCGroup(localData->cgroup_path_ / "memory.max", step.memory_max_)) {
          throw std::runtime_error("unable to set cgroup memory.max for step " + step.ID());
        } else {
          LOGD << "Step " << step.ID() << " set memory max to " << step.memory_max_ << Log::Flags::End;
        }
      }

      if (cgroupRootCapabilities_ & 2) {
        if (WriteCGroup(localData->cgroup_path_ / "cpuset.cpus", cores)) {
          LOGW << "Unable to force cpuset.cpus for step " << step.ID() << Log::Flags::End;
        }
      }

      if (WriteCGroup(localData->cgroup_path_ / "cgroup.procs", pid)) {
        throw std::runtime_error("unable to self register in cgroup for step " + step.ID());
      } else {
        LOGD << "Step " << step.ID() << " use " << localData->cgroup_path_ << Log::Flags::End;
      }
    }
    if (!PinCoresToProcess(pid, localData->cores_)) {
        throw std::runtime_error("set core affinity failed for step " + step.ID());
    }

    // the step's arguments, as shell assignments that keep each value as given (functions.sh evaluates them)
    std::ofstream stepParameters = std::ofstream(localData->step_parameters_file_, std::ios::trunc);
    stepParameters << ShellAssignments(step.args_, [&step](std::string const& name) {
        LOGE << "step " << step.ID() << ": argument '" << name << "' skipped, not a shell variable name" << Log::Flags::End;
    });
    stepParameters.close();
    if (stepParameters.fail()) {
      throw std::runtime_error("unable to write " + localData->step_parameters_file_);
    }

    std::ofstream stepLauncher = std::ofstream(localData->launcher_file_, std::ios::trunc);
    stepLauncher << "THEJOB_ROOT_PATH=\"" << localData->run_path_ << "\"\n"
        << "THEJOB_FUNCTIONS_PATH=\"" << step.task_->functions_path_ << "\"\n"
        << "THEJOB_ENV_PATH=\"" << step.task_->env_path_ << "\"\n"
        << "THEJOB_USER_FILES_PATH=\"" << step.task_->files_path_ << "\"\n"
        << "THEJOB_OUT_PATH=\"" << step.task_->outputs_path_ << "\"\n"
        << "THEJOB_ARTEFACTS_FILE=\"" << localData->artefacts_file_ << "\"\n"
        << "THEJOB_ARTEFACTS_PATH=\"" << step.task_->artefacts_path_ << "\"\n"
        << "THEJOB_TOOLS_PATH=\"" << step.task_->tools_path_ << "\"\n"
        << "THEJOB_USER=\"" << step.task_->user_ << "\"\n"
        << "THEJOB_UNIQ_STEP=" << (step.next_ == &step) << "\n"
        << "THEJOB_PID=" << pid << "\n"
        << "THEJOB_API_URL=\"" << step.task_->apiURL_ << "\"\n"
        << "THEJOB_TASK_ID=" << step.task_->id_ << "\n"
        << "THEJOB_STEP_UUID=\"" << step.uuid_ << "\"\n"
        << "THEJOB_STEP_ID=\"" << step.id_ << "\"\n"
        << "THEJOB_STEP_NUMID=\"" << step.step_id_ << "\"\n"
        << "THEJOB_STEP_RANK_ID=\"" << step.rank_id_ << "\"\n"
        << "THEJOB_STEP_ATTEMPT_ID=" << step.attempt_id_ << "\n"
        << "THEJOB_RUN_ID=" << step.run_id_ << "\n"
        << "THEJOB_CORES=\"" << cores << "\"\n"
        << "THEJOB_CORES_IDLE=\"" << CpuList(localData->idle_cores_) << "\"\n"
        << "THEJOB_SMT_MODE=\"" << localData->smt_mode_ << "\"\n"
        << "THEJOB_ENTRYPOINT=\"" << step.function_ << "\"\n"
        << "THEJOB_PARAMETERS_PATH=\"" << localData->step_parameters_file_ << "\"\n"
        << "THEJOB_STDOUT_PATH=\"" << step.stdout_ << "\"\n"
        << "THEJOB_STDERR_PATH=\"" << step.stderr_ << "\"\n"
        << "THEJOB_SERVER_PORT=\"" << serverPort_ << "\"\n"
        << "THEJOB_USER_STATE_FILE=\"" << localData->user_state_file_ << "\"\n"
        << "THEJOB_FLAG_FILE=\"" << localTaskData->flag_file_ << "\"\n"
        << "THEJOB_DONE_FILE=\"" << localData->done_file_ << "\"\n";
    if (step.monitor_) {
      stepLauncher << "THEJOB_MONITOR_PARAMETERS_PATH=\"" << step.monitor_->ToArgs() << 
          " " << step.monitor_path_.string() << "\"\n";
    }
    if (step.group_status_ != ns_Schedule::Step::stepsGroup_None_) {
      stepLauncher << "THEJOB_STEP_GROUP_ID=\"" << step.group_id_ << "\"\n";
    }
    stepLauncher.close();
    if (stepLauncher.fail()) {
      throw std::runtime_error("unable to write " + localData->launcher_file_);
    }

    uint8_t go = 1;
    if (send(syncFD[1], &go, 1, MSG_NOSIGNAL) != 1) {
      int errnoSaved = errno;
      throw std::runtime_error(std::string("syncing with child process, failed ") + 
          std::strerror(errnoSaved) + ": " + std::to_string(errnoSaved));
    }
    close(syncFD[1]);
    syncFD[1] = -1;

    int retvalRead = 0;
    do {
      retvalRead = read(syncFD[2], childError, 255);
    } while ((retvalRead == -1) && (errno == EINTR));
    if (retvalRead > 0) {
      throw std::runtime_error("step process error: " + std::string(childError));
    }

    LOGD << "Step running: " << step.task_->id_ << " / " << step.ID()  << 
        " uuid: " << step.uuid_ << " with pid: " << pid << Log::Flags::End;

    step.MarkRunning();
    ++nbChild_;

  } catch(std::exception const& e) {
    LOGE << "Execute " << step.ID() << ". Fatal error: " << e.what() << Log::Flags::End;
    if (syncFD[0] != -1) close(syncFD[0]);
    if (syncFD[1] != -1) close(syncFD[1]);
    if (syncFD[2] != -1) close(syncFD[2]);
    if (syncFD[3] != -1) close(syncFD[3]);
    for(auto ptr : args_chars) {
      if (ptr != nullptr) free(ptr);
    }
    if (localData != nullptr) {
      if (pid == -1) {
        ReleaseCores(localData->cores_);
        ReleaseCores(localData->idle_cores_);

        if ((localData->pipeFDOut[0] != -1) && 
            (!localData->fdCaptureThread_.RemoveFD(localData->pipeFDOut[0]))) {
          close(localData->pipeFDOut[0]);
        }
        if ((localData->pipeFDErr[0] != -1) && 
            (!localData->fdCaptureThread_.RemoveFD(localData->pipeFDErr[0]))) {
          close(localData->pipeFDErr[0]);
        }
        if (localData->pipeFDOut[1] != -1) close(localData->pipeFDOut[1]);
        if (localData->pipeFDErr[1] != -1) close(localData->pipeFDErr[1]);
      } else {
        if (strcmp(childError, "execv") != 0) {
          std::ofstream ofs = std::ofstream(localData->fatalerror_file_, std::ios::trunc);
          ofs << e.what();
          ofs.close();
          if (ofs.fail()) {
            LOGE << "Unable to create " << localData->fatalerror_file_ << 
                " for " << step.ID() << Log::Flags::End;
          }
        }
        step.MarkRunning();
        ++nbChild_;
      }
    }
    if (pid == -1) throw;
  }

}

std::list<ns_Schedule::Step*> ns_Executor::Local::CheckFinishedSteps(
    std::list<ns_Schedule::Step*>& runningSteps) {
  std::list<ns_Schedule::Step*> result;
  for(ns_Schedule::Step* step : runningSteps) {
    if ((step->IsDone()) || (step->task_->executor_ != this)) {
      continue;
    }
    LocalData* localData = dynamic_cast<LocalData*>(step->executor_data_);
    if (localData == nullptr) {
      throw std::runtime_error("ExecutorData are not of type LocalData");
    }
    int status = 0;
    pid_t childPID = 0;
    if (localData->process_status_ == ns_Executor::LocalData::Internal) {
      while((childPID = waitpid(-localData->pid_, &status, WNOHANG)) > 0) {
        if (childPID == localData->pid_) {
          break;
        }
      }
    } else {
      std::stringstream log;
      status = CheckExternalProcessIsRunning(localData->pid_, localData->arguments_, 
          localData->fatalerror_file_, localData->done_file_, log);
      if (status != ns_Schedule::Step::exitCode_NotSet_) {
        childPID = localData->pid_;
      }
      errno = EINTR;
    }
    if ((childPID == -1) && (errno != EINTR)) {
      int savedErrno = errno;
      throw std::runtime_error(
          std::string("waitpid failed in CheckFinishedSteps: errno=") +
          std::to_string(savedErrno) +
          " (" + std::strerror(savedErrno) + ")");
    } else if (childPID == localData->pid_) {
      --nbChild_;

      std::error_code ec;
      if (std::filesystem::exists(localData->fatalerror_file_, ec)) {
        step->MarkLaunchError();
      } else {
        if (localData->process_status_ != ns_Executor::LocalData::External) {
          KillSession(childPID, localData->cgroup_path_, step, "Step run");
        }

        if (WIFSIGNALED(status) && (WTERMSIG(status) == SIGKILL)) {
          step->MarkDone(ns_Schedule::Step::exitCode_Killed_);
        } else {
          step->MarkDone(WIFEXITED(status) ? WEXITSTATUS(status) : ns_Schedule::Step::exitCode_NoExitCode_);
        }
      }
      EndRun(*step, localData, true);
      result.push_back(step);
    }
  }

  return result;
}

void ns_Executor::Local::Shutdown(ns_Schedule::Step& step) {
  LocalData* localData = dynamic_cast<LocalData*>(step.executor_data_);
  if (localData == nullptr) {
    throw std::runtime_error("ExecutorData are not of type LocalData");
  }

  KillSession(localData->pid_, localData->cgroup_path_, &step, "Step timeout run");

  if (!std::filesystem::exists(localData->fatalerror_file_)) {
    pid_t pid = -1;
    for (int i=0; (pid<= 0) && (i<3); ++i) {
      try {
        pid = RunShutdown(step, localData);
      } catch (std::runtime_error const& e) {
        LOGE << e.what() << " (attempt " << (i + 1) << "/3)" << Log::Flags::End;
        std::this_thread::sleep_for(std::chrono::seconds(1));
      }
    }
    if (pid > 0) {
      LOGD << "Step shutdown final pid: " << pid << Log::Flags::End;
      pid_t retval = -1;
      for(int i=0; i<900; ++i) {
        retval = waitpid(pid, nullptr, WNOHANG);
        int savedErrno = errno;
        if (retval == 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
          continue;
        }
        if (retval > 0) {
          LOGD << "Step shutdown final pid: " << pid << " wait success: " << retval << 
              Log::Flags::End;
        } else {
          LOGE << "Step shutdown final pid: " << pid << " wait failed: " << retval << 
              " errno: " << savedErrno << "." << Log::Flags::End;
        }
        break;
      }
      if (retval == 0) {
        LOGW << "Step shutdown final pid: " << pid << " wait never success" << 
              Log::Flags::End;
      }
      KillSession(pid, localData->cgroup_path_, &step, "Step shutdown final");
    } else {
      LOGE << "Executor::Local unable to run shutdown for: " << step.TaskID() << ":" 
          << step.ID() << ", shutdown script skipped" << Log::Flags::End;
    }
  }

  EndRun(step, localData, true);
}

void ns_Executor::Local::GatherFilesToLocal(ns_Schedule::Step& step) {
}

void ns_Executor::Local::CheckReloadRunning(ns_Schedule::Step& step) {
  if (!step.IsRunning()) {
    return;
  }

  std::error_code ec;
  std::stringstream logSS;
  LocalData* localData = nullptr;
  int16_t status = ns_Schedule::Step::exitCode_Lost_;

  localData = dynamic_cast<LocalData*>(step.executor_data_);
  if (localData == nullptr) {
    logSS << "Step " << step.ID() << " marked Running but no LocalData, marking Pending";
    goto Local__CheckReloadRunning__Error;
  }

  localData->arguments_ = BuildExecutorArgs(step);
  if (localData->arguments_.empty()) {
    logSS << "Step " << step.ID() << " failed to build expected args, marking Pending";
    goto Local__CheckReloadRunning__Error;
  }

  status = CheckExternalProcessIsRunning(localData->pid_, localData->arguments_, 
      localData->fatalerror_file_, localData->done_file_, logSS);
  if (status == ns_Schedule::Step::exitCode_NotSet_) {
    if (VerifyProcessArgs(localData->pid_, localData->arguments_)) {
      LOGD << "Step " << step.ID() << " process still running, re-reserving " << 
          localData->cores_.size() << " cores" << Log::Flags::End;
      ReAssignCores(localData->cores_);
      ReAssignCores(localData->idle_cores_);
      ++nbChild_;
      return;
    }
    logSS << "Step " << step.uuid_ << " (" << localData->pid_ << 
        ") no more running, marking Pending";
  } else if (status == ns_Schedule::Step::exitCode_LaunchError_) {
    step.MarkLaunchError();
    return;
  } else if (status == ns_Schedule::Step::exitCode_Lost_) {
  } else {
    step.MarkDone(status);
    EndRun(step, localData, false);
    return;
  }

Local__CheckReloadRunning__Error:
  LOGE << step.task_->id_ << " step " << step.ID() << "\n" << logSS.str() << Log::Flags::End;

  bool deleteRunPath = localData != nullptr;
  bool deleteOutFile = true;
  bool deleteErrFile = true;
  std::filesystem::path archivesPath = step.task_->run_root_path_ / "failed_attempts";
  std::filesystem::remove_all(archivesPath, ec);
  std::filesystem::create_directories(archivesPath, ec);
  if (!ec) {
    if (localData != nullptr) {
      std::filesystem::rename(localData->run_path_, archivesPath / step.ID(), ec);
      deleteRunPath = (bool)ec;
    }
    std::filesystem::rename(step.stdout_, archivesPath / step.stdout_.filename(), ec);
    deleteOutFile = (bool)ec;
    std::filesystem::rename(step.stderr_, archivesPath / step.stderr_.filename(), ec);
    deleteErrFile = (bool)ec;
  }
  if (deleteRunPath) {
    std::filesystem::remove_all(localData->run_path_, ec);
  }
  if (deleteOutFile) {
    std::filesystem::remove(step.stdout_, ec);
  }
  if (deleteErrFile) {
    std::filesystem::remove(step.stderr_, ec);
  }

  step.MarkPending();
}

void ns_Executor::Local::GetRunningOutput(
    ns_Schedule::Step const& step, std::string const& type, 
    struct FileExtractedText& data) const {
  LocalData* localData = dynamic_cast<LocalData*>(step.executor_data_);
  if (localData == nullptr) {
    return;
  }

  int fd = -1;
  std::filesystem::path file;
  if (type == "stdout") {
    fd = localData->pipeFDOut[0];
    file = step.stdout_;
  } else if (type == "stderr") {
    fd = localData->pipeFDErr[0];
    file = step.stderr_;
  } else if (type == "commands") {
    // every command of the step (executor.sh, functions.sh StartCommandsTrace), next to its stdout, written as it runs
    file = std::filesystem::path(step.stdout_).parent_path() / ("commands." + step.ID() + ".txt");
    data.live = (localData->pipeFDOut[0] != -1);  // the step runs: its stdout is still captured
    data.supportSeek = true;
    data.partialFile = data.live;
  }
  if (fd != -1) {
    localData->fdCaptureThread_.Read(fd, data);
  } else if ((type != "stdout") && (type != "stderr") && (type != "commands")) {
    try {
      data.live = true;
      data.supportSeek = true;
      data.partialFile = true;
      int index = std::stoi(type);
      if (index < step.readable_files_.size()) {
        file = localData->run_path_ / step.readable_files_[index].path;
        // the step ended (its run folder is gone): the copy kept next to its stdout (see EndRun)
        std::error_code ec;
        std::filesystem::path const kept = std::filesystem::path(step.stdout_).parent_path() /
            (std::to_string(index) + "." + step.ID() + ".txt");
        if (!std::filesystem::exists(file, ec) && std::filesystem::exists(kept, ec)) {
          file = kept;
          data.live = false;
          data.partialFile = false;
        }
      } else {
        throw std::runtime_error("");
      }
    } catch(...) {
      data.buffer.resize(0);
      data.state = FileReadState::Error_Access;
    }
  }
  if (data.state != FileReadState::NotExecuted) {
    return;
  }
  FileExtractText(file, data);
}

ns_Executor::ExecutorTaskData* ns_Executor::Local::CreateLocalTaskData(
    rapidjson::Value const& config) const {
  return new LocalTaskData(config);
}

ns_Executor::ExecutorData* ns_Executor::Local::CreateLocalData(
    rapidjson::Value const& config) const {
  return new LocalData(config);
}

std::pair<bool, bool> ns_Executor::Local::LimitsState() {
  // if cgroup up and was enough cpu to start a task, does not check cpu limit during task lifecycle
  return std::make_pair<>(
      (!(cgroupRootCapabilities_ & 2)) && (stats_.cores > cpuMaxLoad_), 
      stats_.freeMemory < memMinAllowed_
  );
}

std::pair<int8_t, int8_t> ns_Executor::Local::UpdateTaskStats(ExecutorTaskData* data, std::vector<ExecutorData*> stepsData) const {
  ns_Executor::LocalTaskData* localTaskData = dynamic_cast<ns_Executor::LocalTaskData*>(data);
  if (localTaskData == nullptr) {
    return std::make_pair<>(0, 0);
  }
  if (localTaskData->cgroupPath_.empty() || (!(cgroupRootCapabilities_ & 1)) ||
      !CGroupMemoryUsed(localTaskData->cgroupPath_ / "memory.stat", localTaskData->os_memory_load_)) {
    localTaskData->os_memory_load_ = stats_.memory;
  }
  if (localTaskData->os_memory_load_ > localTaskData->os_memory_max_load_) {
    localTaskData->os_memory_max_load_ = localTaskData->os_memory_load_;
  }
  //localTaskData->os_cores_load_ = stats_.cores;
  localTaskData->os_cores_load_ = 0;
  uint64_t totalLoad = 0;
  uint64_t nbLoad = 0;
  for (ns_Executor::ExecutorData const* stepData: stepsData) {
    ns_Executor::LocalData const* localData = dynamic_cast<ns_Executor::LocalData const*>(stepData);
    if (localData == nullptr) {
      continue;
    }
    for(uint8_t const load : localData->os_cores_load_) {
      totalLoad += load;
      ++nbLoad;
    }
  }
  localTaskData->os_cores_load_ = totalLoad / nbLoad;
  if (localTaskData->os_cores_load_ > localTaskData->os_cores_max_load_) {
    localTaskData->os_cores_max_load_ = localTaskData->os_cores_load_;
  }
  return std::make_pair<>(localTaskData->os_cores_load_, localTaskData->os_memory_load_);
}

void ns_Executor::Local::UpdateStepStats(ExecutorData* data) const {
  ns_Executor::LocalData* localData = dynamic_cast<ns_Executor::LocalData*>(data);
  if (localData == nullptr) {
    return;
  }
  if (localData->cgroup_path_.empty() || (!(cgroupRootCapabilities_ & 1)) || 
      (!CGroupMemoryUsed(localData->cgroup_path_ / "memory.stat", localData->os_memory_load_))) {
    localData->os_memory_load_ = stats_.memory;
  }
  if (localData->os_memory_load_ > localData->os_memory_max_load_) {
    localData->os_memory_max_load_ = localData->os_memory_load_;
  }

  uint64_t cpuLoad = 0;
  for(size_t i=0; i<localData->cores_.size(); ++i) {
    localData->os_cores_load_[i] = stats_.perCores[localData->cores_[i]];
    cpuLoad += stats_.perCores[localData->cores_[i]];
  }
  cpuLoad /= localData->cores_.size();
  if (cpuLoad > localData->os_cores_max_load_) {
    localData->os_cores_max_load_ = cpuLoad;
  }
}

// the least free space among the storages of the executor (run and export paths), in bytes
uint64_t ns_Executor::Local::MinFreeDisk() const {
  uint64_t least = UINT64_MAX;
  for (auto const& [name, values] : stats_.storages) {
    least = std::min(least, values.second);
  }
  return least;
}

void ns_Executor::Local::ToJSON(rapidjson::Value &root, rapidjson::MemoryPoolAllocator<>& alloc) const {
  root.AddMember("name", rapidjson::Value(Name().c_str(), alloc), alloc);
  // the maximum of cores: its default, a temporary one until (ms, 0: none), the cores in use, the cores at most; a
  // temporary maximum past its end is shown as the default (the next scheduling round restores it)
  uint64_t const nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  bool const temporary = (nbCoresUntilMs_ != 0) && (nowMs < nbCoresUntilMs_);
  root.AddMember("nb_cores", temporary ? nbCoresMax_ : nbCoresDefault_, alloc);
  root.AddMember("nb_cores_default", nbCoresDefault_, alloc);
  root.AddMember("nb_cores_until", temporary ? nbCoresUntilMs_ : 0, alloc);
  root.AddMember("nb_cores_used", nbCoresUsed_, alloc);
  root.AddMember("nb_cores_limit", nbCoresLimit_, alloc);
  // how the CPUs of the steps are chosen (smt), the cores of the machine, and the slices kept off the steps' CPUs
  root.AddMember("smt", rapidjson::Value(ns_Schedule::SMT::Label(defaultSMTMode_).c_str(), alloc), alloc);
  root.AddMember("threads_per_core", os_.Cores().NbThreadPerCore(), alloc);
  root.AddMember("physical_cores", os_.Cores().NbCPU(), alloc);
  rapidjson::Value slices(rapidjson::kArrayType);
  for (auto const& slice : slicesRestricted_) {
    slices.PushBack(rapidjson::Value(slice.c_str(), alloc), alloc);
  }
  root.AddMember("slices_restricted", slices, alloc);
  // free disk needed to start a step (bytes), and whether new steps wait for it
  root.AddMember("disk_minimum", config_.diskMinimumGB_ * 1024 * 1024 * 1024, alloc);
  root.AddMember("disk_blocked", diskBlocked_, alloc);
  rapidjson::Value stats(rapidjson::kObjectType);
  stats.AddMember("load_memory", stats_.memory, alloc);
  // the machine's memory (bytes): total, and what the steps need left free to start (memMinimumRatio)
  stats.AddMember("memory_total", static_cast<uint64_t>(os_.Memory().Total()), alloc);
  stats.AddMember("memory_minimum", static_cast<uint64_t>(memMinAllowed_), alloc);
  stats.AddMember("load_cores", stats_.cores, alloc);
  rapidjson::Value loadPerCore(rapidjson::kArrayType);
  for(auto const loadCore : stats_.perCores) {
    loadPerCore.PushBack(loadCore, alloc);
  }
  stats.AddMember("load_per_core", loadPerCore, alloc);
  rapidjson::Value storages(rapidjson::kObjectType);
  for(auto const& [ name, values ]: stats_.storages) {
    rapidjson::Value storage(rapidjson::kObjectType);
    storage.AddMember("capacity", values.first, alloc);
    storage.AddMember("available", values.second, alloc);
    storages.AddMember(rapidjson::Value(name.c_str(), alloc), storage, alloc);
  }
  stats.AddMember("storage", storages, alloc);
  root.AddMember("stats", stats, alloc);
}

void ns_Executor::Local::SyncTaskEnvironment(ExecutorTaskData* data) const {
}

void ns_Executor::Local::UpdateTaskEnvironment(ExecutorTaskData* data) {
}

void ns_Executor::Local::WaitSessionEnd(pid_t sessionID, ns_Schedule::Step* step, std::string const& label) {
  pid_t killedPID = 0;
  while((killedPID = waitpid(-sessionID, nullptr, 0)) > 0) {
    /*LOGD << label << " cleanup: " << step->task_->id_ << " / " << step->ID()  << 
      " uuid: " << step->uuid_ << " session: " << sessionID << 
      " cleaned_pid: " << killedPID << Log::Flags::End;*/
    LOGD << label << " cleanup: " << step->task_->id_ << " / " << step->ID()  << 
        " uuid: " << step->uuid_ << " session: " << sessionID << 
        " cleaned_pid: " << killedPID << Log::Flags::End;
  }
  int savedErrno = errno;
  std::vector<pid_t> pids = os_.Process().GetPidsBySid(sessionID);
  for(pid_t pid: pids) {
    LOGD << "waiting for " << pid << Log::Flags::End;
    waitpid(pid, nullptr, 0);
    savedErrno = errno;
    LOGD << "waiting for " << pid << " done" << Log::Flags::End;
  }
  LOGD << label << " done: " << step->ID() << " session: " << sessionID << " errno: " << savedErrno << Log::Flags::End;

  if (kill(-sessionID, 0) == 0) {
    LOGE << "WaitSessionEnd done, but session" << sessionID << " seems to still have process" << Log::Flags::End;
  }
}

void ns_Executor::Local::KillSession(pid_t sessionID, 
    std::filesystem::path const& cgroupPath, ns_Schedule::Step* step, 
    std::string const& label) {

  if (!cgroupPath.empty()) {
    KillCGroupSession(cgroupPath, step, label);
  } else {
    for(int sig: std::vector<int>{SIGTERM, SIGKILL}) {
      if (kill(-sessionID, 0) != 0) {
        break;
      }
      kill(-sessionID, sig);
      if (sig == SIGKILL) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::seconds(4));
    }
  }
  WaitSessionEnd(sessionID, step, label);
}

void ns_Executor::Local::KillCGroupSession(std::filesystem::path const& cgroupPath, 
    ns_Schedule::Step* step, std::string const& label) {
  if (!std::filesystem::exists(cgroupPath)) {
    return;
  }
  int nbAttempts = 0;
  std::error_code ec;
  do {
    std::ofstream killFile(cgroupPath / "cgroup.kill");
    if (killFile.is_open()) {
      killFile << 1;
      killFile.close();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::filesystem::remove(cgroupPath, ec);
  } while (ec && (ec.value() == 16) && (++nbAttempts < 20));
  LOGD << label << " cleanup: " << step->task_->id_ << " / " << step->ID()  << 
        " uuid: " << step->uuid_ << " cgroup: " << cgroupPath << 
        (ec ? " failure: " + ec.message() : " success") << Log::Flags::End;
}

pid_t ns_Executor::Local::RunShutdown(ns_Schedule::Step& step, LocalData* localData) {
  std::error_code ec;
  int syncFD[4] = { -1, -1, -1, -1 };
  char const * execScript = nullptr;
  char* const * parametersScript = nullptr;
  std::vector<char*> args_chars;
  pid_t pid = -1;
  char childError[256] = {};

  try {
    if (!std::filesystem::exists(localData->run_path_, ec)) {
      throw std::runtime_error(
          std::string("run dir ") + localData->run_path_.string() + 
          std::string(" is missing: exists ec=") + std::to_string(ec.value()) +
          " (" + ec.message() + ")"
      );
    }

    int outhandler = localData->pipeFDOut[1];
    int errhandler = localData->pipeFDErr[1];

    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, syncFD) != 0) {
      int savedErrno = errno;
      throw std::runtime_error(std::string("Unable to create the sync pipe: ") + 
          strerror(savedErrno) + ": " + std::to_string(savedErrno));
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, &syncFD[2]) != 0) {
      int savedErrno = errno;
      throw std::runtime_error(std::string("Unable to create the sync error pipe: ") + 
          strerror(savedErrno) + ": " + std::to_string(savedErrno));
    }

    std::vector<std::string> args_strings = BuildExecutorArgs(step);
    // Test of empty delayed after fork
    for(std::string const& arg: args_strings) {
      args_chars.push_back(strdup(arg.c_str()));
    }
    args_chars.push_back(nullptr);
    parametersScript = args_chars.data();

    std::filesystem::path script = config_.scriptPath_ / "executor.sh";
    execScript = script.c_str();

    char const* fatalerrorFilename = localData->fatalerror_file_.c_str();

    pid = fork();
    if (pid == 0) {
      close(syncFD[1]);
      close(syncFD[2]);

  #ifdef UPDATE_CHILD_UMASK
      umask(0022);
  #endif

      uint8_t go;
      int retvalRead = 0;
      do {
        retvalRead = read(syncFD[0], &go, 1);
      } while((retvalRead == -1) && (errno == EINTR));
      if ((retvalRead != 1) || (go != 1)) {
        int fd = open(fatalerrorFilename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        write(fd, &errno, sizeof(int));
        close (fd);
        sync();
        _exit(-1);
      }

      pid_t spid = setsid();
      if (spid == -1) {
        write(syncFD[3], "setsid", strlen("setsid"));
        _exit(-1);
      }
      if (chdir(localData->run_path_.c_str()) != 0) {
        write(syncFD[3], "chdir", strlen("chdir"));
        _exit(-1);
      }

      if (!RedirectOutput(outhandler, errhandler)) {
        write(syncFD[3], "RedirectOutput", strlen("RedirectOutput"));
        _exit(-1);
      }

      close_range(3, syncFD[3] - 1, 0);
      close_range(syncFD[3] + 1, ~0U, 0);

      int retval = execv(execScript, parametersScript);
      int errnoSaved = errno;
      write(syncFD[3], "execv", strlen("execv"));

      int fd = open(fatalerrorFilename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
      write(fd, &retval, sizeof(int));
      write(fd, &errnoSaved, sizeof(int));
      close (fd);
      sync();

      _exit(-1);
    }

    if (pid == -1) {
      int errnoSaved = errno;
      throw std::runtime_error("Local Executor failed to fork " + 
          std::to_string(step.step_id_) + " : " + std::strerror(errnoSaved));
    }

    if (args_strings.empty()) {
      throw std::runtime_error("unable to build executors args");
    }

    close(syncFD[0]);
    syncFD[0] = -1;
    close(syncFD[3]);
    syncFD[3] = -1;

    for(auto ptr : args_chars) {
      if (ptr != nullptr) free(ptr);
    }
    args_chars.clear();

    std::string const cores = CpuList(localData->cores_);
    if (!cgroupRoot_.empty()) {
      std::filesystem::create_directories(localData->cgroup_path_, ec);
      if (ec) {
        throw std::runtime_error("Unable to create " + localData->cgroup_path_.string() + ": " + ec.message());
      }

      if ((cgroupRootCapabilities_ & 1) && (step.memory_max_ > 0)) {
        if (WriteCGroup(localData->cgroup_path_ / "memory.max", step.memory_max_)) {
          throw std::runtime_error("unable to set cgroup memory.max for step " + step.ID());
        } else {
          LOGD << "Step " << step.ID() << " set memory max to " << step.memory_max_ << Log::Flags::End;
        }
      }

      if (cgroupRootCapabilities_ & 2) {
        if (WriteCGroup(localData->cgroup_path_ / "cpuset.cpus", cores)) {
          LOGW << "Unable to force cpuset.cpus for step " << step.ID() << Log::Flags::End;
        }
      }

      if (WriteCGroup(localData->cgroup_path_ / "cgroup.procs", pid)) {
        throw std::runtime_error("unable to self register in cgroup for step " + step.ID());
      } else {
        LOGD << "Step " << step.ID() << " use " << localData->cgroup_path_ << Log::Flags::End;
      }
    }
    if (!PinCoresToProcess(pid, localData->cores_)) {
        throw std::runtime_error("set core affinity failed for step " + step.ID());
    }

    std::ofstream stepLauncher = std::ofstream(localData->launcher_file_, std::ios::app);
    stepLauncher << "THEJOB_SHUTDOWN=1\n";
    stepLauncher.close();
    if (stepLauncher.fail()) {
      throw std::runtime_error("unable to write " + localData->launcher_file_);
    }

    uint8_t go = 1;
    if (send(syncFD[1], &go, 1, MSG_NOSIGNAL) != 1) {
      int errnoSaved = errno;
      throw std::runtime_error(std::string("syncing with child process, failed ") + 
          std::strerror(errnoSaved) + ": " + std::to_string(errnoSaved));
    }
    close(syncFD[1]);
    syncFD[1] = -1;

    int retvalRead = 0;
    do {
      retvalRead = read(syncFD[2], childError, 255);
    } while ((retvalRead == -1) && (errno == EINTR));
    if (retvalRead > 0) {
      throw std::runtime_error("step process error: " + std::string(childError));
    }
  } catch(std::exception const& e) {
    LOGE << "RunShutdown " << step.ID() << ". Fatal error: " << e.what() << Log::Flags::End;
    if (syncFD[0] != -1) close(syncFD[0]);
    if (syncFD[1] != -1) close(syncFD[1]);
    if (syncFD[2] != -1) close(syncFD[2]);
    if (syncFD[3] != -1) close(syncFD[3]);
    for(auto ptr : args_chars) {
      if (ptr != nullptr) free(ptr);
    }
    if (localData != nullptr) {
      if (strcmp(childError, "execv") != 0) {
        std::ofstream ofs = std::ofstream(localData->fatalerror_file_, std::ios::trunc);
        ofs << e.what();
        ofs.close();
        if (ofs.fail()) {
          LOGE << "Unable to create " << localData->fatalerror_file_ << 
              " for " << step.ID() << Log::Flags::End;
        }
      }
    }
    if (pid == -1) throw;
  }
  return pid;
}

void ns_Executor::Local::EndRun(ns_Schedule::Step& step, LocalData* localData, bool releaseCores) {

  if (!localData->cgroup_path_.empty()) {
    KillCGroupSession(localData->cgroup_path_, &step, "End run");
  }

  // The files the step declares as streams (e.g. the fuzzer's error log) are read from its run folder, which goes away:
  // keep their state at the end of the step next to its stdout and stderr (logs/<index>.<step>.txt, archived with the
  // task), so that a finished task still shows them. At most the last 16 MB of each.
  for (size_t index = 0; index < step.readable_files_.size(); ++index) {
    std::error_code ec;
    std::filesystem::path const source = localData->run_path_ / step.readable_files_[index].path;
    if (!std::filesystem::is_regular_file(source, ec)) {
      continue;
    }
    std::filesystem::path const target = std::filesystem::path(step.stdout_).parent_path() /
        (std::to_string(index) + "." + step.ID() + ".txt");
    constexpr std::uintmax_t maxSize = 16 * 1024 * 1024;
    std::uintmax_t const size = std::filesystem::file_size(source, ec);
    std::ifstream in(source, std::ios::binary);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (ec || !in || !out) {
      continue;
    }
    if (size > maxSize) {
      in.seekg(static_cast<std::streamoff>(size - maxSize));
    }
    out << in.rdbuf();
  }

  localData->fdCaptureThread_.RemoveFD(localData->pipeFDOut[0]);
  localData->fdCaptureThread_.RemoveFD(localData->pipeFDErr[0]);
  close(localData->pipeFDOut[1]);
  close(localData->pipeFDErr[1]);
  localData->pipeFDOut[0] = -1;
  localData->pipeFDOut[1] = -1;
  localData->pipeFDErr[0] = -1;
  localData->pipeFDErr[1] = -1;

  std::string userStateFile = localData->user_state_file_;
  std::ifstream ifs(userStateFile);
  if (ifs.is_open()) {
    std::stringstream oss;
    oss << ifs.rdbuf();
    ifs.close();
    step.SetUserRunState(oss.str());
  } else {
    LOGD << "Unable to open user state: " + userStateFile << Log::Flags::End;
  }

  if (releaseCores) {
    ReleaseCores(localData->cores_);
    ReleaseCores(localData->idle_cores_);
  }

  std::error_code ec;
  if ((step.group_status_ == ns_Schedule::Step::stepsGroup_None_) || 
      (step.group_status_ == ns_Schedule::Step::stepsGroup_End_) ||
      step.task_->request_cancel_) {
    SaveArtefacts(step);
    std::filesystem::remove_all(localData->run_path_, ec);
  }
  std::filesystem::remove(localData->step_parameters_file_, ec);
  std::filesystem::remove(localData->user_state_file_, ec);
  std::filesystem::remove(localData->launcher_file_, ec);
  std::filesystem::remove(localData->done_file_, ec);
  std::filesystem::remove(localData->fatalerror_file_, ec);
}

std::pair<uint64_t, std::vector<std::vector<uint64_t>>> ns_Executor::Local::SuggestCores(ns_Schedule::Step const& step, 
    std::vector<bool> const& coresState, bool withLoad, ns_Schedule::SMT::Mode mode) const {
  try {
    return ChooseCores(os_.Cores().SystemView(&coresState, withLoad), step.nb_cores_, mode);
  } catch(std::runtime_error const& e) {
    LOGE << "Fatal error SuggestCores for step: " << step.ID() << " : " << e.what() << Log::Flags::End;
    return {};
  }
}

std::pair<std::vector<uint64_t>, std::vector<uint64_t>> ns_Executor::Local::AssignCores(
    ns_Schedule::Step const& step, ns_Schedule::SMT::Mode& mode) {
  std::lock_guard<std::mutex> lock(coresLock_);

  mode = step.request_smt_mode_;
  if (mode == ns_Schedule::SMT::Mode::UnSet) {
    return {};
  }
  std::pair<uint64_t, std::vector<std::vector<uint64_t>>> allocated = SuggestCores(step, coresFree_, true, mode);
  uint64_t& nbCores = allocated.first;
  std::vector<std::vector<uint64_t>>& cpus = allocated.second;
  if ((nbCores == 0) && (step.request_smt_mode_ != ns_Schedule::SMT::Mode::Any)) {
    mode = ns_Schedule::SMT::Mode::Any;
    auto const& [nbCoresAny, cpusAny] = SuggestCores(step, coresFree_, true, mode);
    LOGW << "Step " << step.ID() << ": no " << step.nb_cores_ << " cores on whole CPU (" <<
          ns_Schedule::SMT::Label(step.request_smt_mode_) << "), logical cores instead" << Log::Flags::End;
    nbCores = nbCoresAny;
    cpus = cpusAny;
  }
  std::vector<uint64_t> coresUsed, coresIdle;
  for (std::vector<uint64_t> const& cores : cpus) {
    for(size_t i=0; i<cores.size(); ++i) {
      auto const& coreID = cores[i];
      coresFree_[coreID] = false;
      switch (mode)
      {
      case ns_Schedule::SMT::Mode::Any:
        coresUsed.push_back(coreID);
        break;
      case ns_Schedule::SMT::Mode::One:
        if (i == 0) {
          coresUsed.push_back(coreID);
        } else {
          coresIdle.push_back(coreID);
        }
        break;
      case ns_Schedule::SMT::Mode::Whole:
        if (coresUsed.size() < step.nb_cores_) {
          coresUsed.push_back(coreID);
        } else {
          coresIdle.push_back(coreID);
        }
        break;
      case ns_Schedule::SMT::Mode::UnSet:
        break;
      }
    }
  }
  nbCoresUsed_ += nbCores;

  UpdateSlicesCpuset();

  return { coresUsed, coresIdle };
}

void ns_Executor::Local::ReAssignCores(std::vector<uint64_t> const& cores) {
  std::lock_guard<std::mutex> lock(coresLock_);
  uint64_t nbCores = 0;
  for (uint64_t core: cores) {
    if (core < coresFree_.size()) {
      coresFree_[core] = false;
      ++nbCores;
    }
  }

  nbCoresUsed_ += nbCores;

  UpdateSlicesCpuset();
}

void ns_Executor::Local::ReleaseCores(std::vector<uint64_t> const& cores) {
  std::lock_guard<std::mutex> lock(coresLock_);
  for(uint64_t core: cores) {
    if (core < coresFree_.size()) {
      coresFree_[core] = true;
    }
  }
  nbCoresUsed_ = nbCoresUsed_ > cores.size() ? nbCoresUsed_ - cores.size() : 0;

  UpdateSlicesCpuset();
}

void ns_Executor::Local::UpdateSlicesCpuset() {
  if (slicesRestricted_.empty() && serverCgroup_.empty()) {
    return;
  }
  // the CPUs no step holds: free ones and those outside the executor's (given and idle CPUs of the steps excluded)
  std::vector<uint64_t> const cpus = ns_System::CpusNoStepHolds(coresFree_, config_.cores_);
  if (cpus.empty()) {
    return;
  }
  std::string const cpuList = CpuList(cpus);
  for (auto const& slice : slicesRestricted_) {
    if (!SetSliceCpus(slice, cpuList)) {
      LOGE << "Failed to update " << slice << " AllowedCPUs to " << cpuList << Log::Flags::End;
    }
  }
  // the scheduler's own threads too (else they can run on the CPUs a step holds)
  if (!serverCgroup_.empty() && !ns_System::WriteCgroupCpus(serverCgroup_, cpuList)) {
    LOGE << "Failed to update " << serverCgroup_ << "/cpuset.cpus to " << cpuList << Log::Flags::End;
  }
}


std::vector<std::string> ns_Executor::Local::BuildExecutorArgs(
    ns_Schedule::Step const& step) {
  LocalData* localData = dynamic_cast<LocalData*>(step.executor_data_);

  std::vector<std::string> arg_strings;
  arg_strings.push_back("task");
  arg_strings.push_back(localData->launcher_file_);
  arg_strings.push_back("---");

  return arg_strings;
}

int16_t ns_Executor::Local::CheckExternalProcessIsRunning(pid_t pid, std::vector<std::string> const& arguments, 
    std::string const& fatalFile, std::string const& doneFile, std::stringstream& log) {

  if (kill(pid, 0) != 0) {
    std::error_code ec;
    log << "\tNot running" << std::endl;
    if (std::filesystem::exists(fatalFile, ec)) {
      log << "\tFound fatal error file "<< fatalFile << std::endl;
      return ns_Schedule::Step::exitCode_LaunchError_;
    } else if (std::filesystem::exists(doneFile, ec)) {
      log << "\tFound done file in "<< doneFile << std::endl;
      uint8_t status = 0;
      std::ifstream ifs(doneFile);
      if (ifs >> status) {
        log << "\tDone file have status: " << status << std::endl;
        return status;
      } else {
        log << "\tDdone file corrupted: " << doneFile << std::endl;
        return ns_Schedule::Step::exitCode_Lost_;
      }
    }
    log << "\tprocess " << pid << " not running" << std::endl;
    return ns_Schedule::Step::exitCode_Lost_;
  }

  if (!VerifyProcessArgs(pid, arguments)) {
    log << "\tFound a pid but with diffents run args, need restart" << std::endl;
    return ns_Schedule::Step::exitCode_Lost_;
  }

  return ns_Schedule::Step::exitCode_NotSet_;
}

bool ns_Executor::Local::VerifyProcessArgs(pid_t pid, 
    std::vector<std::string> const& expectedArgs) {
  if (expectedArgs.size() < 3) {
    return false;
  }
  std::ifstream cmdline("/proc/" + std::to_string(pid) + "/cmdline");
  if (!cmdline.is_open()) {
    return false;
  }

  size_t expectedArgsSize = expectedArgs.size();

  std::vector<std::string> actualArgs;
  std::string arg;
  char c;
  while (cmdline.get(c)) {
    if (c == '\0') {
      actualArgs.push_back(arg);
      arg.clear();
    } else {
      arg += c;
    }
  }
  if (!arg.empty()) {
    actualArgs.push_back(arg);
  }

  if (actualArgs.size() < expectedArgsSize) {
    return false;
  }

  size_t startIndex = 1;
  for(; startIndex<actualArgs.size(); ++startIndex) {
    if (actualArgs[startIndex].compare(expectedArgs[1]) == 0) {
      startIndex;
      break;
    }
  }

  if ((startIndex >= actualArgs.size()) || 
      ((expectedArgsSize - 1) > (actualArgs.size() - startIndex))) {
    return false;
  }
  for(size_t i=2; i<expectedArgsSize; ++i) {
    if (actualArgs[startIndex+i-1].compare(expectedArgs[i]) != 0) {
      return false;
    }
  }

  return true;
}

int32_t ns_Executor::Local::DetectCGroupSupport(std::filesystem::path& cgroupRoot, std::string& capabilitiesString) const {
  capabilitiesString.clear();
  if (faccessat(AT_FDCWD, cgroupRoot.c_str(), W_OK | X_OK, AT_EACCESS) != 0) {
    LOGW << "No access to " << cgroupRoot << Log::Flags::End;
    cgroupRoot.clear();
    return 0;
  }

  std::filesystem::path serverFolder = cgroupRoot / "server";
  std::error_code ec;
  std::filesystem::create_directory(serverFolder, ec);
  if (!std::filesystem::exists(serverFolder)) {
    LOGW << "Unable to create folder " << serverFolder << Log::Flags::End;
    cgroupRoot.clear();
    return 0;
  }

  pid_t pid = getpid();
  if (WriteCGroup(serverFolder / "cgroup.procs", pid)) {
    cgroupRoot.clear();
    return 0;
  }

  std::string capabilitiesFile = cgroupRoot / "cgroup.subtree_control";
  int32_t capabilities = 7;
  std::vector<std::string> capabilitiesName {"+memory", "+cpuset", "+pids"};
  for(size_t i=0; i<capabilitiesName.size(); ++i) {
    if (WriteCGroup(capabilitiesFile, capabilitiesName[i])) {
      capabilities -= (1 << i);
    } else {
      capabilitiesString += capabilitiesName[i] + " ";
    }
  }

  if (capabilities == 0) {
    cgroupRoot.clear();
    return 0;
  }

  cgroupRoot /= ("scheduler-" + std::to_string(pid));
  if ((!std::filesystem::create_directories(cgroupRoot, ec)) || ec) {
    LOGE << "Unable to create " << cgroupRoot << Log::Flags::End;
    capabilitiesString.clear();
    cgroupRoot.clear();
    return 0;
  }

  capabilitiesFile = cgroupRoot / "cgroup.subtree_control";
  if (WriteCGroup(capabilitiesFile, capabilitiesString)) {
    std::filesystem::remove(cgroupRoot);
    capabilitiesString.clear();
    cgroupRoot.clear();
    return 0;
  }

  return capabilities;
}

bool ns_Executor::Local::CGroupMemoryUsed(std::filesystem::path const& cgroupMemoryPath, int8_t& percentOfUsedMemory) const {
  percentOfUsedMemory = 0;
  std::ifstream ifs(cgroupMemoryPath);
  if (!ifs.is_open()) {
    return false;
  }
  uint64_t usedMemory = 0;
  std::string key;
  uint64_t value;
  while (ifs >> key >> value) {
    if (key == "anon") usedMemory += value;
    else if (key == "shmem") usedMemory += value;
  }
  if (usedMemory == 0) {
    return false;
  }
  percentOfUsedMemory = ((double)usedMemory / (double)os_.Memory().Total()) * 100.0;
  return true;
}

void ns_Executor::Local::GatherStats() {
  ns_System::CoreStats global;
  std::vector<ns_System::CoreStats> perCores;
  ns_System::MemoryMonitor::MemoryStats memory;
  os_.GetLoad(global, perCores, memory, stats_.storages);
  stats_.memory = memory.UsedRatio() * 100.0;
  stats_.freeMemory = memory.available_kb * 1024;
  stats_.totalMemory = memory.total_kb * 1024;
  stats_.cores = 100 - (global.values_[ns_System::CoreStats::IDLE_INDEX] * 100.0);
  stats_.perCores.resize(perCores.size());
  for(size_t i=0; i<perCores.size(); ++i) {
    stats_.perCores[i] =  perCores[i].id_ == -1 ? -1 : 
        100 - (perCores[i].values_[ns_System::CoreStats::IDLE_INDEX] * 100.0);
  }
}

bool ns_Executor::Local::PinCoresToProcess(pid_t pid, std::vector<uint64_t> const& cores_) {
  std::set<uint64_t> coresSet;
  cpu_set_t mask;
  CPU_ZERO(&mask);
  for(uint64_t core : cores_) {
    CPU_SET(core, &mask);
    coresSet.insert(core);
  }

  if (sched_setaffinity(pid, sizeof(mask), &mask) != 0) {
    int savedErrno = errno;
    std::stringstream oss;
    oss << "sched_setaffinity failed: " << strerror(savedErrno) << " core(s): ";
    for(uint64_t core : cores_) {
      oss << core << " ";
    }
    LOGE << oss.str() << Log::Flags::End;
    return false;
  }

  CPU_ZERO(&mask);
  if (sched_getaffinity(pid, sizeof(mask), &mask) == 0) {
    for (int c = 0; c < CPU_SETSIZE; ++c) {
      if (CPU_ISSET(c, &mask)) {
        coresSet.erase(c);
      }
    }
  }

  return coresSet.empty();
}

void ns_Executor::Local::SaveArtefacts(ns_Schedule::Step& step) {
  LocalData const* localData = static_cast<LocalData*>(step.executor_data_);
  if (!std::filesystem::exists(localData->artefacts_file_)) {
    return;
  }

  std::ifstream ifs(localData->artefacts_file_);
  if (!ifs.is_open()) {
    throw std::runtime_error("Cannot open artefacts file: " + 
        localData->artefacts_file_.string());
  }

  std::filesystem::path const finalDir = step.task_->artefacts_path_;
  //std::filesystem::create_directories(finalDir);

  rapidjson::Document metadataJSON;
  metadataJSON.SetObject();
  rapidjson::MemoryPoolAllocator<>& metadataAlloc = metadataJSON.GetAllocator();
  rapidjson::Value metadata(rapidjson::kArrayType);

  std::string line;
  int lineNumber = 0;

  while (std::getline(ifs, line)) {
    ++lineNumber;
    if (line.empty()) continue;

    rapidjson::Document doc;
    doc.Parse(line.c_str());

    if (doc.HasParseError() || !doc.IsObject()) {
      LOGW << "Invalid JSON on line " << lineNumber << ": " << line << Log::Flags::End;
      continue;
    }

    if (!doc.HasMember("path") || !doc["path"].IsString()) {
      LOGW << "Missing or invalid 'path' on line " << lineNumber << Log::Flags::End;
      continue;
    }

    std::string srcPath = doc["path"].GetString();

    struct stat srcStat;
    if ((!std::filesystem::exists(srcPath)) || 
        (stat(srcPath.c_str(), &srcStat) != 0)) {
      LOGE << "Failed to move artefact: " << srcPath << 
          " (does not exist))" << Log::Flags::End;
      continue;
    }

    std::string destName;
    if (doc.HasMember("name") && doc["name"].IsString()) {
      destName = doc["name"].GetString();
    } else {
      destName = std::filesystem::path(srcPath).filename().string();
    }

    std::filesystem::path destPath = finalDir / destName;
    std::filesystem::path destDir = destPath.parent_path();
    std::filesystem::create_directories(destDir);
    struct stat dstStat;
    if (stat(destDir.c_str(), &dstStat) != 0) {
      LOGE << "Failed to move artefact: " << srcPath << " -> " << destPath
          << " (error while creating destination)" << Log::Flags::End;
      continue;
    }
    bool canMove = srcStat.st_dev == dstStat.st_dev;

    try {
      if (canMove) {
        std::filesystem::rename(srcPath, destPath);
      } else {
        std::filesystem::copy_options copyOptions = 
            std::filesystem::copy_options::overwrite_existing |
            std::filesystem::copy_options::recursive;
            std::filesystem::copy(srcPath, destPath, copyOptions);
      }
      LOGI << "Saved artefact to: " << destPath << Log::Flags::End;

      metadata.PushBack(rapidjson::Value(doc, metadataAlloc), metadataAlloc);
    } catch (const std::exception& ex) {
      LOGE << "Failed to move artefact: " << srcPath << " -> " << destPath
          << " (" << ex.what() << ")" << Log::Flags::End;
    }
  }

  std::string const metadataKey = (step.group_id_ == 0) ? step.ID() : step.GID();
  metadataJSON.AddMember(rapidjson::Value(metadataKey.c_str(), metadataAlloc), 
      metadata, metadataAlloc);

  std::lock_guard<std::mutex> lock(step.task_->metadata_index_lock_);
  rapidjson::StringBuffer metadataBuffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(metadataBuffer);
  metadataJSON.Accept(writer);
  std::ofstream outFile(finalDir / "metadata.json", std::ios::app);
  outFile << metadataBuffer.GetString() << std::endl;
  outFile.close();

  std::error_code ec;
  std::filesystem::remove(localData->artefacts_file_, ec);
}

inline uint64_t ns_Executor::Local::EstimatedFinishTime(ns_Schedule::Step const* step) {
  if (step->IsDone()) {
    auto endTP = step->StartTime() + step->RunTime();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        endTP.time_since_epoch()).count();
  }

  if (step->IsRunning()) {
    uint64_t const nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return ns_Schedule::DurationHistory::Instance().EstimatedEnd(*step, nowMs);
  }
  return step->estimatedStartTime_ + ns_Schedule::DurationHistory::Instance().Estimate(*step);
}

namespace {
enum class CorePool {
  CPUsFull, CoresFull, Cores, Cores1Full, CoresSMTFull
};
}

template<typename Iterator>
static uint32_t ExtractCoresFrom(uint32_t resourcesWanted, 
    Iterator resourcesBegin, Iterator resourcesEnd, CorePool pool, 
    std::vector<std::tuple<uint64_t, uint64_t, CorePool>>& selectedNodes) {
  uint32_t resourcesAllocated = 0;
  for (auto it = resourcesBegin; it != resourcesEnd; ++it) {
    for (auto const& nodeID: it->second) {
      uint32_t allocating = std::min(it->first, resourcesWanted - resourcesAllocated);
      resourcesAllocated += allocating;
      selectedNodes.emplace_back(nodeID, allocating, pool);
      if (resourcesAllocated >= resourcesWanted) {
        return resourcesAllocated;
      }
    }
  }
  return resourcesAllocated;
}

static void ExtractFullCPUFrom(uint32_t resourcesWanted, 
    std::map<uint32_t, std::vector<uint32_t>> const& resources, CorePool pool, 
    std::vector<std::tuple<uint64_t, uint64_t, CorePool>>& selectedNodes) {
  for (auto const& [nbFree, nodes]: resources) {
    if (nbFree >= resourcesWanted) {
      selectedNodes.emplace_back(nodes.front(), resourcesWanted, pool);
      return;
    }
  }
  if (ExtractCoresFrom(resourcesWanted, resources.rbegin(), resources.rend(), pool, selectedNodes) < resourcesWanted) {
    selectedNodes.clear();
  }
}

std::pair<uint64_t, std::vector<std::vector<uint64_t>>> ns_Executor::Local::ChooseCores(
      ns_System::CoresTopologyView const& coresLoad, uint32_t resourcesWanted, ns_Schedule::SMT::Mode smtMode) {

  std::vector<std::tuple<uint64_t, uint64_t, CorePool>> selectedNodes;

  switch(smtMode) {
    case ns_Schedule::SMT::Mode::UnSet:
      throw std::runtime_error("SMT is unset, aborting cores search");
      break;
    case ns_Schedule::SMT::Mode::One: {
      std::map<uint32_t, std::vector<uint32_t>> countsCPUFull;
      for(auto const& node: coresLoad.nodes_) {
        uint32_t nbCPUFull = 0;
        for(auto const& [counts, coresInfos] : node.cores) {
          if (counts.first == counts.second) {
            uint32_t nbCPU = coresInfos.size() / counts.second;
            nbCPUFull += nbCPU;
          }
        }
        if (nbCPUFull > 0) {
          countsCPUFull[nbCPUFull].push_back(node.id);
        }
      }
      ExtractFullCPUFrom(resourcesWanted, countsCPUFull, CorePool::CPUsFull, selectedNodes);
      break;
    }
    case ns_Schedule::SMT::Mode::Whole: {
      std::map<uint32_t, std::vector<uint32_t>> countsCoresFull;
      for(auto const& node: coresLoad.nodes_) {
        uint32_t nbCoreFull = 0;
        for(auto const& [counts, coresInfos] : node.cores) {
          if (counts.first == counts.second) {
            nbCoreFull += coresInfos.size();
          }
        }
        if (nbCoreFull > 0) {
          countsCoresFull[nbCoreFull].push_back(node.id);
        }
      }
      ExtractFullCPUFrom(resourcesWanted, countsCoresFull, CorePool::CoresFull, selectedNodes);
      break;
    }
    case ns_Schedule::SMT::Mode::Any: {
      std::map<uint32_t, std::vector<uint32_t>> countsCore;
      std::map<uint32_t, std::vector<uint32_t>> countsCores1Full;
      std::map<uint32_t, std::vector<uint32_t>> countsCoresSMTFull;
      for(auto const& node: coresLoad.nodes_) {
        uint32_t nbCore = 0;
        uint32_t nbCore1Full = 0;
        uint32_t nbCore2AndMoreFull = 0;
        for(auto const& [counts, coresInfos] : node.cores) {
          if (counts.first == counts.second) {
            if (counts.first == 1) {
              nbCore1Full += coresInfos.size();
            } else {
              nbCore2AndMoreFull += coresInfos.size();
            }
          } else {
            nbCore += coresInfos.size();
          }
        }
        if (nbCore1Full > 0) {
           countsCores1Full[nbCore1Full].push_back(node.id);
        }
         if (nbCore2AndMoreFull > 0) {
           countsCoresSMTFull[nbCore2AndMoreFull].push_back(node.id);
        }
        if (nbCore > 0) {
          countsCore[nbCore].push_back(node.id);
        }
      }

      uint32_t resourcesAllocated = 0;
      resourcesAllocated += ExtractCoresFrom(resourcesWanted, 
          countsCore.rbegin(), countsCore.rend(), CorePool::Cores, selectedNodes);
      if (resourcesAllocated == resourcesWanted) {
        break;
      }
      resourcesAllocated += ExtractCoresFrom(resourcesWanted - resourcesAllocated, 
          countsCores1Full.begin(), countsCores1Full.end(), CorePool::Cores1Full, selectedNodes);
      if (resourcesAllocated == resourcesWanted) {
        break;
      }
      resourcesAllocated += ExtractCoresFrom(resourcesWanted - resourcesAllocated, 
          countsCoresSMTFull.begin(), countsCoresSMTFull.end(), 
          CorePool::CoresSMTFull, selectedNodes);
      if (resourcesAllocated != resourcesWanted) {
        selectedNodes.clear();
      }
      break;
    }
  }
  if (selectedNodes.empty()) {
    return {};
  }

  std::vector<std::vector<uint64_t>> coresID;
  uint64_t nbCores = 0;
  for(auto [nodeID, nbElt, src]: selectedNodes) {
    ns_System::CoresTopologyView::sNumaInfos const* currentNode = nullptr;
    for(auto const& node: coresLoad.nodes_) {
      if (node.id == nodeID) {
        currentNode = &node;
        break;
      }
    }
    if (currentNode == nullptr) {
      throw std::runtime_error("currentNode is NULL, aborting cores search");
    }

    bool (*Test)(std::pair<uint32_t, uint32_t> threadsCount) = nullptr;
    switch(src) {
      case CorePool::CPUsFull:
        for(auto const& [threadsCount, coresInfo]: currentNode->cores) {
          uint32_t nbThread = threadsCount.first;
          if (nbThread != threadsCount.second) {
            continue;
          }
          size_t maxElt = std::min(nbElt * nbThread, coresInfo.size());
          nbElt -= maxElt / nbThread;
          for(size_t i=0; i<maxElt; i+=nbThread) {
            std::vector<uint64_t> cpuCoresID;
            for(size_t j=0; j<nbThread; j++) {
              cpuCoresID.push_back(coresInfo[i+j].id);
              ++nbCores;
            }
            coresID.push_back(cpuCoresID);
          }
          if (nbElt == 0) {
            break;
          }
        }
        break;
      case CorePool::CoresFull:
        for(auto it = currentNode->cores.rbegin(); it != currentNode->cores.rend(); ++it) {
          auto const& [threadsCount, coresInfo] = *it;
          uint32_t nbThread = threadsCount.first;
          if (nbThread != threadsCount.second) {
            continue;
          }
          size_t maxElt = std::min(nbElt, coresInfo.size());
          nbElt -= maxElt;
          if ((maxElt < coresInfo.size()) && ((maxElt % nbThread) != 0)) {
            maxElt = ((maxElt / nbThread) + 1) * nbThread;
          }
          for(size_t i=0; i<maxElt; i+=nbThread) {
            std::vector<uint64_t> cpuCoresID;
            for(size_t j=0; j<nbThread; j++) {
              cpuCoresID.push_back(coresInfo[i+j].id);
              ++nbCores;
            }
            coresID.push_back(cpuCoresID);
          }
          if (nbElt == 0) {
            break;
          }
        }
        break;
      case CorePool::Cores:
        Test = [](std::pair<uint32_t, uint32_t> threadsCount) -> bool {
          return threadsCount.first == threadsCount.second;
        };
        break;
      case CorePool::Cores1Full:
        Test = [](std::pair<uint32_t, uint32_t> threadsCount) -> bool {
          return (threadsCount.first != 1) || (threadsCount.first != threadsCount.second);
        };
        break;
      case CorePool::CoresSMTFull:
        Test = [](std::pair<uint32_t, uint32_t> threadsCount) -> bool {
          return (threadsCount.first == 1) || (threadsCount.first != threadsCount.second);
        };
        break;
    }
    if (Test != nullptr) {
      for(auto const& [threadsCount, coresInfo]: currentNode->cores) {
        uint32_t nbThread = threadsCount.second;
        if (Test(threadsCount)) {
            continue;
        }
        size_t maxElt = std::min(nbElt, coresInfo.size());
        nbElt -= maxElt;
        std::vector<uint64_t> cpuCoresID;
        for(size_t i=0; i<maxElt; ++i) {
          if ((i>0) && ((i%nbThread) == 0)) {
            coresID.push_back(cpuCoresID);
            cpuCoresID.clear();
          }
          cpuCoresID.push_back(coresInfo[i].id);
          ++nbCores;
        }
        if (!cpuCoresID.empty()) {
          coresID.push_back(cpuCoresID);
        }
        if (nbElt == 0) {
          break;
        }
      }
    }
  }

  return { nbCores, coresID };
}
