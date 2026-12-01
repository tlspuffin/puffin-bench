#include "duration_history.hxx"
#include "folder_remover.hxx"
#include "schedule.hxx"
#include <chrono>
#include <thread>
#include <vector>
#include "task.hxx"
#include "executor/local.hxx"
#include "../../utils/file.hxx"
#include "../../utils/variables.hxx"
#include "../../utils/file_compressed.hxx"
#include "../../utils/logs.hxx"
#include "../../utils/rapidjson.hxx"
#include "../../utils/dir.hxx"
#include <stdlib.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <stack>
#include <unordered_set>
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <signal.h>
#include <rapidjson/filereadstream.h>
#include <rapidjson/error/en.h>
#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/filewritestream.h>

#undef RAPIDJSON_ASSERT
#define RAPIDJSON_ASSERT(x) { throw std::runtime_error(x); }
#define DEBUG_STEP_MSG(label, step) {\
  std::stringstream oss;\
  oss << label << ": " << step->task_->id_ << " / " << step->ID()  << \
      " uuid: " << step->uuid_;\
  LOGD << oss.str() << Log::Flags::End;\
}

bool ns_Schedule::Schedule::shutdownTasksAtExit__ = true;

ns_Schedule::Schedule::Schedule(ns_Schedule::Config const& config, ns_API::UsersAPI& users, 
    ns_System::Linux& os, uint16_t serverPort) 
    : config_(config), exportPath_(config.exportPath_), tasksManager_(config), 
      threadRunning_(false), stopping_(false), steps_(), stepsRunning_(), defaultExecutor_("local"), 
      monitor_(config.monitorsPath_), archiver_(), os_(os), users_(users)
{
  static int installHandler = InstallSigUSRHandler();

  // how long the steps take, for the estimated start and end times (see DurationHistory)
  DurationHistory::Instance().Load(config.exportPath_);
  // run folders of finished tasks whose removal was interrupted by a stop (see FolderRemover)
  FolderRemover::Instance().RemoveLeftovers(config.runPath_);
  // the folders of the tasks of the previous run (tasks are not restored, a stop leaves their folders) are kept: one
  // may hold the only copy of a run; listed here and on the Board (disk window), where a person removes them
  for (auto const& folder : FolderRemover::Instance().UnknownFolders(config.runPath_, {})) {
    LOGW << "Run folder of a task that no longer exists, kept (remove it from the Board's disk window): " <<
        (config.runPath_ / folder.name_).string() << Log::Flags::End;
  }

  for (auto const& executorConfig : config.executors_) {
    ns_Executor::Executor* executor = ns_Executor::Executor::Build(executorConfig.second, serverPort, os_);
    executors_.insert(std::make_pair<>(executor->Name(), executor));
  }

  //if (resetStatus) { true because LoadStatus call disable
    SaveStatus(true);
  //}

  // Disable LoadStatus, step group not managed by Executor::Local reload system
  // To remove disable too true in Taskmanager constructor
  // (and pass the restored task ids to UnknownFolders above, which otherwise lists their run folders)
  /*auto [pendingsSteps, stepsRunning, stepsDone] = tasksManager_.LoadStatus(this);
  steps_.insert(steps_.end(), pendingsSteps.begin(), pendingsSteps.end());
  stepsRunning_.insert(stepsRunning_.end(), stepsRunning.begin(), stepsRunning.end());
  stepsDone_.insert(stepsDone_.end(), stepsDone.begin(), stepsDone.end());*/

  //if (steps_.empty()) {
    ExportRunningSteps(config_.exportPath_ / "status.json", stepsRunning_);
  /*} else {
    monitor_.Add(stepsRunning_);
    threadRunning_ = true;
    thread_ = std::thread(&ns_Schedule::Schedule::ScheduleLoop, this);
  }*/

  threadRunning_ = true;
  thread_ = std::thread(&ns_Schedule::Schedule::ScheduleLoop, this);
}

ns_Schedule::Schedule::~Schedule() {
  // A request already being served when the stop began must not add a task to a scheduler
  // that is going away.
  stopping_.store(true);
  lockThread_.lock();
  if (threadRunning_) {
    threadRunning_ = false;
  }
  if (thread_.joinable()) {
    lockThread_.unlock();
    thread_.join();
    lockThread_.lock();
  }
  try {
    tasksManager_.DeleteTasks();
  } catch(std::exception const& e) {
    LOGE << "DeleteTasks exception: " << e.what() << Log::Flags::End;
  }

  for(auto& executor : executors_) {
    delete executor.second;
  }

  lockThread_.unlock();
}

uint64_t ns_Schedule::Schedule::AddTask(std::string const& name, 
    std::string const& tasksListPattern, 
    std::string const& functions, 
    std::unordered_map<std::string, std::vector<uint8_t>>& files,
    std::unordered_map<std::string, std::string>& args, 
    std::string const& replaceInJSONTaskRoot, 
    std::unordered_map<std::string, std::string>& runtimeConfig, 
    std::string const& user, std::string const& jobType) {

  if (stopping_.load()) {
    throw std::runtime_error(
        "The scheduler is stopping and cannot accept a task; try again once it is back up");
  }

  rapidjson::Document replaceInTaskRoot(rapidjson::kObjectType);
  if (!replaceInJSONTaskRoot.empty()) {
    replaceInTaskRoot.Parse(replaceInJSONTaskRoot.c_str());
    if (replaceInTaskRoot.HasParseError()) {
      throw std::runtime_error(
          std::string("Parsing JSON Error : ") +
          rapidjson::GetParseError_En(replaceInTaskRoot.GetParseError()) +
          " byte " + std::to_string(replaceInTaskRoot.GetErrorOffset())
      );
    }
    if (!replaceInTaskRoot.IsObject()) {
      throw std::runtime_error("json to update task is expected as a JSON object");
    }
  }

  std::string tasksList;
  {
    std::unordered_map<std::string, std::string> variablesValue;
    for (auto const& [key, value, defaultValue]: {
          std::tuple{"NB_RUN", "RUNTIME_NB_RUN", "1"},
          std::tuple{"NB_CORES", "RUNTIME_NB_CORES", "1"},
          std::tuple{"TIMEOUT", "RUNTIME_TIMEOUT", "3h"},
          std::tuple{"MEMORY_CORE", "RUNTIME_MEMORY_CORE", "0"},
          std::tuple{"MEMORY_CONSUMPTION", "RUNTIME_MEMORY_CONSUMPTION", "0"},
          std::tuple{"RUN_SELECT", "RUNTIME_RUN_SELECT", ""},
          std::tuple{"RUN_CONFIG", "RUNTIME_RUN_CONFIG", ""},
          std::tuple{"PRIORITY", "RUNTIME_PRIORITY", "0"},
        }) {
      auto const it = runtimeConfig.find(key);
      variablesValue.emplace(value, it != runtimeConfig.end() ? it->second : defaultValue);
    }
    tasksList = ResolveVariables(tasksListPattern, variablesValue);
  }

  rapidjson::Document stepsJSON;
  rapidjson::Document::AllocatorType& alloc = stepsJSON.GetAllocator();
  stepsJSON.Parse(tasksList.c_str());

  if (stepsJSON.HasParseError()) {
    throw std::runtime_error(
        std::string("Parsing JSON Error : ") +
        rapidjson::GetParseError_En(stepsJSON.GetParseError()) +
        " byte " + std::to_string(stepsJSON.GetErrorOffset())
    );
  }
  if (!stepsJSON.IsObject()) {
    throw std::runtime_error("task is expected as a JSON object");
  }

  for (auto it=replaceInTaskRoot.MemberBegin(); it!=replaceInTaskRoot.MemberEnd(); ++it) {
    char const* fieldName = it->name.GetString();
    auto dst = stepsJSON.FindMember(fieldName);
    if (dst != stepsJSON.MemberEnd()) {
      dst->value.CopyFrom(it->value, alloc);
    } else {
      stepsJSON.AddMember(rapidjson::Value(it->name, alloc), rapidjson::Value(it->value, alloc), alloc);
    }
  }

  if (stepsJSON.HasMember("launcher")) {
    throw std::runtime_error("task is expected as a JSON object without launcher field");
  }

  {
    rapidjson::Document launcherJSON(&alloc);
    auto const it = runtimeConfig.find("LAUNCHER");
    if (it != runtimeConfig.end()) {
      launcherJSON.Parse(it->second.c_str());
      if (launcherJSON.HasParseError()) {
        throw std::runtime_error(
            std::string("Parsing RUNTIME_LAUNCHER JSON Error : ") +
            rapidjson::GetParseError_En(launcherJSON.GetParseError()) +
            " byte " + std::to_string(launcherJSON.GetErrorOffset())
        );
      }
      if (!launcherJSON.IsObject()) {
        throw std::runtime_error(
            "runtime[RUNTIME_LAUNCHER]: a JSON object with a non-empty string project is expected");
      }
      auto projectIT = launcherJSON.FindMember("project");
      if ((projectIT == launcherJSON.MemberEnd()) || (!projectIT->value.IsString()) || 
          (projectIT->value.GetStringLength() == 0)) {
        throw std::runtime_error(
            "runtime[RUNTIME_LAUNCHER]: a JSON object with a non-empty string project is expected");
      }
      stepsJSON.AddMember("launcher", launcherJSON, alloc);
    }
  }

  ns_Schedule::Task* task = 
      tasksManager_.CreateTask(name, stepsJSON, functions, files, args, user, jobType, *this);

  stepsJSON.RemoveMember("launcher");
  std::string taskFilePath = (config_.userPath_ / std::to_string(task->id_) / 
      std::string(std::to_string(task->id_) + ".json")).string();
  if (!SaveJSONFile(taskFilePath, stepsJSON, true)) {
    throw std::runtime_error("Unable to write '" + taskFilePath + "'");
  }

  lockThread_.lock();

  users_.Add(task, true);
  SaveStatus(false);

  int64_t priority = task->priority_;
  auto stepIT = steps_.begin();
  for(; stepIT != steps_.end(); ++stepIT) {
    if ((*stepIT)->task_->priority_ < priority) {
      break;
    }
  }
  for(ns_Schedule::Step* step : task->root_steps_) {
    steps_.insert(stepIT, step);
  }

  if (!threadRunning_) {
    if (thread_.joinable()) {
      lockThread_.unlock();
      thread_.join();
      lockThread_.lock();
    }
    threadRunning_ = true;
    thread_ = std::thread(&ns_Schedule::Schedule::ScheduleLoop, this);
  }
  lockThread_.unlock();

  return task->id_;
}

bool ns_Schedule::Schedule::CancelStep(uint64_t taskID, uint64_t stepUUID) {
  std::lock_guard<std::timed_mutex> lock(lockThread_);
  for(ns_Schedule::Step* step : steps_) {
    if ((step->task_->id_ != taskID) || (step->uuid_ != stepUUID)) {
      continue;
    }
    step->request_cancel_ = true;
    SaveStatus(false);
    return true;
  }
  return false;
}

bool ns_Schedule::Schedule::CancelTask(uint64_t taskID, std::string const& source) {
  std::lock_guard<std::timed_mutex> lock(lockThread_);
  for (auto it = steps_.begin(); it != steps_.end(); ++it) {
    ns_Schedule::Step* step = *it;
    if (step->task_->id_ == taskID) {
      step->task_->Cancel(source);
      SaveStatus(false);
      return true;
    }
  }
  return false;
}

std::vector<ns_Schedule::FolderRemover::UnknownFolder> ns_Schedule::Schedule::UnknownRunFolders() {
  std::lock_guard<std::timed_mutex> lock(lockThread_);
  return FolderRemover::Instance().UnknownFolders(config_.runPath_, tasksManager_.TaskIDs());
}

std::vector<std::string> ns_Schedule::Schedule::CleanupRunFolders(std::vector<std::string> const& names) {
  // under the schedule lock: no task is being created (a submission takes it) while the folders are listed
  std::lock_guard<std::timed_mutex> lock(lockThread_);
  auto removed = FolderRemover::Instance().RemoveUnknown(config_.runPath_, tasksManager_.TaskIDs(), names);
  for (auto const& name : removed) {
    LOGI << "Run folder of a task that no longer exists removed: " << name << Log::Flags::End;
  }
  return removed;
}

bool ns_Schedule::Schedule::ExecutorSetMaxCores(std::string const& name, uint64_t maxCores, uint64_t durationSec,
    std::string& error) {
  std::lock_guard<std::timed_mutex> lock(lockThread_);
  auto it = executors_.find(name);
  if (it == executors_.end()) {
    error = "no executor " + name;
    return false;
  }
  if (!it->second->SetMaxCores(maxCores, durationSec, error)) {
    return false;
  }
  SaveStatus(false);
  return true;
}

bool ns_Schedule::Schedule::TaskUpdatePriority(uint64_t taskID, int64_t newPriority) {
  std::lock_guard<std::timed_mutex> lock(lockThread_);
  auto itBegin = steps_.begin();
  auto itEnd = steps_.end();
  bool found = false;
  for (auto it = steps_.begin(); it != steps_.end(); ++it) {
    ns_Schedule::Step* step = *it;
    if ((step->task_->id_ == taskID) && (!found)) {
      itBegin = it;
      found = true;
      if (step->task_->priority_ == newPriority) {
        return true;
      }
    } else if ((found) && (step->task_->id_ != taskID)) {
      itEnd = it;
      break;
    }
  }
  if (!found) {
    return false;
  }
  auto stepIT = steps_.begin();
  for(; stepIT != steps_.end(); ++stepIT) {
    if ((*stepIT)->task_->priority_ < newPriority) {
      break;
    }
  }
  (*itBegin)->task_->priority_ = newPriority;
  if (stepIT != itBegin) {
    steps_.splice(stepIT, steps_, itBegin, itEnd);
  }
  SaveStatus(false);
  return true;
}

bool ns_Schedule::Schedule::TaskUpdateArgs(uint64_t taskID, 
    std::unordered_map<std::string, std::string>& newArgs) {
  std::lock_guard<std::timed_mutex> lock(lockThread_);
  if (!tasksManager_.TaskUpdateArgs(taskID, newArgs)) {
    return false;
  }
  SaveStatus(false);
  return true;
}

bool ns_Schedule::Schedule::DeleteTaksDone(uint64_t taskID) {
  std::string taskIDStr = std::to_string(taskID);
  bool isSymLink = false;
  std::filesystem::path artefact;
  for(auto const& name: { 
      config_.exportPath_ / (taskIDStr + ".zip"), 
      config_.exportCanceledPath_ / (taskIDStr + ".zip"), 
      config_.exportPath_ / (taskIDStr + ".tgz"), 
      config_.exportCanceledPath_ / (taskIDStr + ".tgz") }) {

    std::error_code ec;
    if (std::filesystem::is_symlink(name, ec)) {
      artefact = name;
      isSymLink = true;
      break;
    } else if (std::filesystem::exists(name, ec)) {
      artefact = name;
      break;
    }
  }
  if (artefact.empty()) {
    LOGW << "Error deleting task " << taskIDStr << ", artefact not found" << Log::Flags::End;
    return false;
  }

  std::string json = artefact.parent_path() / (taskIDStr + ".json");
  std::error_code ec;
  if (!std::filesystem::exists(json, ec)) {
    LOGW << "Error deleting task " << taskIDStr << ", json not found" << Log::Flags::End;
    return false;
  }

  int remoteDelete = 0;
  try {
    rapidjson::Document doc;
    if (!ReadJSONFile(json, doc)) {
      return false;
    }
    auto const& itTask = doc.FindMember("task");
    if ((itTask == doc.MemberEnd()) || (!itTask->value.IsObject())) {
      return false;
    }
    auto const& task = itTask->value;
    auto const& itTaskPublish = task.FindMember("publish");
    if ((itTaskPublish == task.MemberEnd()) || (!itTaskPublish->value.IsObject())) {
      return false;
    }
    Publish publish;
    publish.ReadJSON(config_.publishers_, itTaskPublish->value, false);
    remoteDelete = publish.DeleteResults(taskID);
    if (remoteDelete >= 2) {
      LOGW << "Error deleting task " << taskIDStr << ", publish server error" << Log::Flags::End;
      return false;
    }
  } catch (std::exception const& e) {
    LOGW << "Error deleting task " << taskIDStr << ": " << e.what() << Log::Flags::End;
    return false;
  }

  std::vector<std::string> toDeleteLocal = { artefact, json };
  std::vector<std::string> toDeleteRemote;
  if (isSymLink && (remoteDelete == 0)) {
    for (std::string const& file: toDeleteLocal) {
      std::filesystem::path remoteFile;
      bool status = std::filesystem::exists(file, ec);
      if (status && (!ec)) {
        remoteFile = std::filesystem::read_symlink(file, ec);
        if (ec) {
          LOGW << "Error deleting task " << taskIDStr << ": " << 
              " unable to read link " << file << Log::Flags::End;
          return false;
        }
      }
      toDeleteRemote.emplace_back(remoteFile);
    }
  }
  bool success = true;
  std::vector<size_t> deletedRemote;
  for(size_t i=0; i<toDeleteRemote.size(); ++i) {
    if (toDeleteRemote[i].empty()) {
      deletedRemote.push_back(i);
      continue;
    }
    std::filesystem::remove(toDeleteRemote[i], ec);
    if (!ec) {
      deletedRemote.push_back(i);
    } else {
      success = false;
    }
  }
  if (toDeleteRemote.empty()) {
    for (std::string const& file: toDeleteLocal) {
      std::filesystem::remove(file, ec);
      if (ec) {
        LOGW << "Error deleting task " << taskIDStr << ": delete fail on " << 
            file << Log::Flags::End;
        success = false;
      }
    }
  } else {
    if (!toDeleteRemote[0].empty()) {
      std::filesystem::path prefix =
          std::filesystem::path(toDeleteRemote[0]).replace_extension(".");
      if (!DeleteFilesWithPrefix(prefix)) {
        LOGW << "Error deleting task " << taskIDStr <<
            ": unable to delete the files generated from " << toDeleteRemote[0] <<
            Log::Flags::End;
        success = false;
      }
    }
    for(size_t i=0; i<deletedRemote.size(); ++i) {
      std::filesystem::remove(toDeleteLocal[deletedRemote[i]], ec);
      if (ec) {
        LOGW << "Error deleting task " << taskIDStr << ": delete fail on " << 
            toDeleteLocal[deletedRemote[i]] << Log::Flags::End;
        success = false;
      }
    }
  }
  if (success) {
    users_.DeleteTask(taskID);
  }
  return success;
}

ns_Executor::Executor* ns_Schedule::Schedule::GetExecutor(std::string const& name) const {
  auto const& executorIT = executors_.find(name);
  if (executorIT == executors_.end()) {
    auto const& executorIT = executors_.find(defaultExecutor_);
    if (executorIT != executors_.end()) {
      return executorIT->second;
    }
    LOGE << "Unable to retrieve default executor " << defaultExecutor_ << Log::Flags::End;
    return nullptr;
  }
  return executorIT->second;
}

void ns_Schedule::Schedule::GetOutput(
    std::string const& type, std::string const& taskID, 
    uint64_t stepUUID, std::string const& stepID,
    struct FileExtractedText& data) {

  int64_t constexpr maxRequestReadSize = 64LL * 1024 * 1024;
  if (data.requestReadSize > maxRequestReadSize) {
    LOGW << "GetOutput error: max request read size is " << maxRequestReadSize << 
        " asked " << data.requestReadSize << Log::Flags::End;
    return;
  }
  if (data.requestReadSize < 0) {
    LOGW << "GetOutput error: can not request read size below zero: " << data.requestReadSize << 
        " for logs/" << type << "." << stepID << ".txt for task " << taskID << Log::Flags::End;
    return;
  }

  tasksManager_.GetRunningOutput(type, 
      std::stoull(taskID), stepUUID, data);
  if (data.state != FileReadState::NotExecuted) {
    return;
  }

  // stdout, stderr, the commands of the step (executor.sh), or a stream declared by the step: its index, kept at the
  // end of the step (see Local::EndRun)
  if ((type.compare("stdout") != 0) && (type.compare("stderr") != 0) && (type.compare("commands") != 0) &&
      (type.empty() || (type.find_first_not_of("0123456789") != std::string::npos))) {
    return;
  }

  std::string archiveName;
  for(auto const& name: { 
      config_.exportPath_ / (taskID + ".zip"), 
      config_.exportCanceledPath_ / (taskID + ".zip"), 
      config_.exportPath_ / (taskID + ".tgz"), 
      config_.exportCanceledPath_ / (taskID + ".tgz") }) {
    if (std::filesystem::exists(name)) {
      archiveName = name;
      break;
    }
  }
  if (archiveName.empty()) {
    return;
  }
  FileCompressed fileCompressed(archiveName);
  std::string outputFile = "logs/" + type + "." + stepID + ".txt";
  data.supportSeek = true;
  data.partialFile = false;
  try {
    if (fileCompressed.ExtractFileData(outputFile, 0, nullptr, &data.filesize) == -1) {
      fileCompressed.StopExtractFileData();
      data.startOffset = 0;
      data.filesize = 0;
      data.fileStartOffset = 0;
      data.buffer.resize(0);
      data.state = FileReadState::Error_Access;
      return;
    }
    if (data.requestReadOffset >= 0) {
      data.startOffset = data.requestReadOffset;
    } else if (data.requestReadOffset < 0) {
      data.startOffset = 0;
      if (data.requestReadOffset >= (-data.filesize)) {
        data.startOffset = data.filesize + data.requestReadOffset;
      }
    }
    if (data.startOffset < data.filesize) {
      if (data.startOffset > 0) {
        int64_t constexpr skipSize = 64LL * 1024 * 1024;
        std::string discardBuffer;
        discardBuffer.resize(skipSize);
        int64_t remaining = data.startOffset;
        while(remaining != 0) {
          int64_t requested = static_cast<int64_t>(std::min<int64_t>(remaining, skipSize));
          int64_t readSize = fileCompressed.ExtractFileData(outputFile, requested, discardBuffer.data(), nullptr);
          if (readSize != requested) {
            LOGW << "GetOutput error: Read in archive returned " << readSize << Log::Flags::End;
            throw std::exception();
          }
          remaining -= requested;
        }
      }
      data.buffer.resize(data.requestReadSize);
      int64_t readSize = fileCompressed.ExtractFileData(outputFile, data.buffer.size(), data.buffer.data(), nullptr);
      if (readSize < 0) {
        LOGW << "GetOutput error: Read in archive returned " << readSize << Log::Flags::End;
        throw std::exception();
      }
      data.buffer.resize(readSize);
    }
    data.state = data.buffer.size() == data.requestReadSize ? FileReadState::Ok : FileReadState::EndOfFile;
    fileCompressed.StopExtractFileData();
  } catch(...) {
    LOGW << "GetOutput error: unable to find " << outputFile << " in " << archiveName << Log::Flags::End;
    data.buffer.resize(0);
    data.state = FileReadState::Error_Access;
    return;
  }
}

bool ns_Schedule::Schedule::GetTaskData(std::string const& taskID, 
    std::string& fileStateJSON, std::string& fileArtefacts) {
  if (GetTaskFinalData(taskID, fileStateJSON, fileArtefacts)) {
    return true;
  }
  fileStateJSON = tasksManager_.GetTaskState(stoull(taskID));
  return !fileStateJSON.empty();
}

bool ns_Schedule::Schedule::GetTaskFinalData(std::string const& taskID, 
    std::string& fileStateJSON, std::string& fileArtefacts) const {
  fileStateJSON = config_.exportPath_ / (taskID + ".json");
  fileArtefacts = config_.exportPath_ / (taskID + ".zip");
  bool artefactFound = std::filesystem::exists(fileArtefacts);
  if (!artefactFound) {
    fileArtefacts = config_.exportPath_ / (taskID + ".tgz");
    artefactFound = std::filesystem::exists(fileArtefacts);
  }
  if (std::filesystem::exists(fileStateJSON) && artefactFound) {
    return true;
  }
  fileStateJSON = config_.exportCanceledPath_ / (taskID + ".json");
  fileArtefacts = config_.exportCanceledPath_ / (taskID + ".zip");
  artefactFound = std::filesystem::exists(fileArtefacts);
  if (!artefactFound) {
    fileArtefacts = config_.exportCanceledPath_ / (taskID + ".tgz");
    artefactFound = std::filesystem::exists(fileArtefacts);
  }
  if (std::filesystem::exists(fileStateJSON) && artefactFound) {
    return true;
  }
  fileStateJSON.clear();
  fileArtefacts.clear();
  return false;
}

std::list<ns_Schedule::Step*> ns_Schedule::Schedule::SearchTasksToRun() {
  std::list<ns_Schedule::Step*> result;

  for(auto const& [name, executor] : executors_) {
    executor->EstimatedStepsStartTime(steps_);
    std::list<ns_Schedule::Step*> elements = executor->FindRunnableSteps(steps_);
    result.insert(result.end(), elements.begin(), elements.end());
  }

  return result;
}

void ns_Schedule::Schedule::ScheduleLoop() {
  std::ofstream stepsDoneFile(config_.exportPath_ / "steps_done.json", std::ios::app);
  std::runtime_error fatal_error("");
  std::list<ns_Schedule::Step*> stepDelayedDelete;

  bool updateStatus = false;
  lockThread_.lock();
  while(/*(!steps_.empty()) &&*/ (threadRunning_)) {
    std::list<ns_Schedule::Step*> toRun = SearchTasksToRun();
    lockThread_.unlock();

    for(ns_Schedule::Step* step : toRun) {
      step->Execute();
      DEBUG_STEP_MSG("Step execute", step);
    }
    stepsRunning_.insert(stepsRunning_.end(), toRun.begin(), toRun.end());
    monitor_.Add(toRun);

    updateStatus |= LimitRessourcesUsages();

    //if ((toRun.size() > 0) || updateStatus) {
      lockThread_.lock();
      SaveStatus(true);
      lockThread_.unlock();
      updateStatus = false;
    //}

    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    for(auto& executor : executors_) {
      std::list<ns_Schedule::Step*> executorStepsDone = executor.second->CheckFinishedSteps(stepsRunning_);
      stepsDone_.insert(stepsDone_.end(), executorStepsDone.begin(), executorStepsDone.end());
      for(ns_Schedule::Step* step : executorStepsDone) {
        DEBUG_STEP_MSG("Step done", step);
        if (step->IsOSKilled()) {
          CancelTask(step->task_->id_, "Killed by SIGKILL (maybe cgroup memory.max)");
        }
      }
    }

    for (ns_Schedule::Step* step : stepsRunning_) {
      if (step->IsRunning() && step->IsTimedOut()) {
        DEBUG_STEP_MSG("Step timeouted", step);
        step->KillAndMarkTimedout();
        stepsDone_.push_back(step);
      }
    }

    updateStatus |= monitor_.GetChange();

    lockThread_.lock();
    try {
      for (ns_Schedule::Step* step : steps_) {
        if (step->task_->request_cancel_ || step->request_cancel_) {
          if (step->IsRunning()) {
            DEBUG_STEP_MSG("Running step / task cancelled", step);
            step->KillAndMarkCancel();
            stepsDone_.push_back(step);
          } else if (step->IsPending()) {
            DEBUG_STEP_MSG("Step / Task cancelled", step);
            step->MarkCancel();
            stepsDone_.push_back(step);
          }
        }
      }

      updateStatus |= ProcessDelayedCleanup(stepDelayedDelete, stepsDoneFile);

      monitor_.Remove(stepsDone_);
      for(ns_Schedule::Step* step : stepsDone_) {
        if (step->monitor_count_ > 0) {
          stepDelayedDelete.push_back(step);
        } else {
          ManageEndOfStep(step, stepsDoneFile);
          updateStatus = true;
        }
      }
    } catch (std::runtime_error& e) {
      fatal_error = e;
      goto ns_Schedule__Schedule__ScheduleLoop_fatal;
    }

    stepsDone_.clear();
  }

  SaveStatus(true);
  ShutdownAtExit();

  threadRunning_ = false;
  lockThread_.unlock();
  return;

ns_Schedule__Schedule__ScheduleLoop_fatal:
  threadRunning_ = false;
  lockThread_.unlock();
  throw fatal_error;
}

inline bool ns_Schedule::Schedule::ProcessDelayedCleanup(
    std::list<ns_Schedule::Step*>& delayedSteps, 
    std::ofstream& stepsDoneFile) {
  bool aStepProcessed = false;
  for (auto it = delayedSteps.begin(); it != delayedSteps.end(); ) {
    ns_Schedule::Step* step = *it;
    if (step->monitor_count_ == 0) {
      ManageEndOfStep(step, stepsDoneFile);
      it = delayedSteps.erase(it);
      aStepProcessed = true;
    } else {
      ++it;
    }
  }
  return aStepProcessed;
}

void ns_Schedule::Schedule::ManageEndOfStep(
    ns_Schedule::Step* step, std::ofstream& stepsDoneFile) {
  DEBUG_STEP_MSG("Step removed", step);

  step->EndOfRun();

  AppendStepToFinishLog(step->task_->steps_file_, *step);
  AppendStepToFinishLog(stepsDoneFile, *step);
  DurationHistory::Instance().Add(*step);

  stepsRunning_.remove(step);
  auto itStep = std::find(steps_.begin(), steps_.end(), step);
  if (itStep == steps_.end()) {
    throw std::runtime_error("Trying to delete an unknown step: name=" +
        step->name_ + ", id=" + step->ID());
  }

  if (!step->TaskCancelled()) {
    for (auto rit = step->dependencies_.rbegin(); rit != step->dependencies_.rend(); ++rit) {
      ns_Schedule::Step* stepChild = *rit;
      stepChild->depend_from_.remove(step);
      if (stepChild->depend_from_.size() == 0) {
        steps_.insert(itStep, stepChild);
      }
    }
  }
  steps_.remove(step);

  if (step->TaskLastStep()) {
    uint64_t task_id = step->TaskID();
    ArchiveJob archiveJob = step->FinalizeAndArchive(
        step->task_->request_cancel_ ? config_.exportCanceledPath_ : config_.exportPath_);
    if (archiveJob.sources_.size() > 0) {
      archiveJob.doPublish_ = !step->task_->request_cancel_;
      archiver_.AddJob(archiveJob);
    }
    users_.Add(step->task_, false);
    tasksManager_.TaskEnded(step->task_);
    LOGI << "Tasks " << task_id << " done" << Log::Flags::End;
  }

  SaveStatus(false);
}

void ns_Schedule::Schedule::ExportRunningSteps(std::string const& filename, 
    std::list<ns_Schedule::Step*> const& steps) const {
  rapidjson::Document doc;
  doc.SetObject();
  rapidjson::MemoryPoolAllocator<>& alloc = doc.GetAllocator();

  rapidjson::Value arr(rapidjson::kArrayType);
  for (Step const* step : steps) {
    rapidjson::Value val;
    step->ToJSON(val, alloc, true);
    arr.PushBack(val, alloc);
  }
  doc.AddMember("running_steps", arr, alloc);

  FILE* fp = std::fopen((filename + "tmp").c_str(), "w");
  if (!fp) {
    throw std::system_error(errno, std::generic_category(), "Impossible d'ouvrir " + filename);
  }
  char buffer[65536];
  rapidjson::FileWriteStream os(fp, buffer, sizeof(buffer));
  rapidjson::PrettyWriter<rapidjson::FileWriteStream> writer(os);
  doc.Accept(writer);
  std::fclose(fp);

  std::filesystem::rename((filename + "tmp"), filename);
}

void ns_Schedule::Schedule::SaveStatus(bool exportRunningSteps) {
  rapidjson::Document doc;
  doc.SetObject();
  rapidjson::MemoryPoolAllocator<>& alloc = doc.GetAllocator();
  rapidjson::Value tasksManagerJSON(rapidjson::kObjectType);
  tasksManager_.ToJSON(tasksManagerJSON, alloc);
  doc.AddMember("tasksmanager", tasksManagerJSON, alloc);
  rapidjson::Value executorsJSON(rapidjson::kArrayType);
  for(auto const& [name, executor] : executors_) {
    rapidjson::Value executorJSON(rapidjson::kObjectType);
    executor->ToJSON(executorJSON, alloc);
    executorsJSON.PushBack(executorJSON, alloc);
  }
  doc.AddMember("executors", executorsJSON, alloc);
  std::string filename = TaskManagerStateFile();
  FILE* fp = std::fopen((filename + "tmp").c_str(), "w");
  if (!fp) {
    throw std::system_error(errno, std::generic_category(), "Unable to open " + filename);
  }
  char buffer[65536];
  rapidjson::FileWriteStream os(fp, buffer, sizeof(buffer));
  rapidjson::PrettyWriter<rapidjson::FileWriteStream> writer(os);
  doc.Accept(writer);
  std::fclose(fp);

  std::filesystem::rename((filename + "tmp"), filename);

  if (exportRunningSteps) {
    ExportRunningSteps(config_.exportPath_ / "status.json", stepsRunning_);
  }
}

void ns_Schedule::Schedule::AppendStepToFinishLog(std::ofstream& log, ns_Schedule::Step const& step) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);

  rapidjson::Document doc;
  doc.SetObject();
  step.ToJSON(doc, doc.GetAllocator(), true);
  doc.Accept(writer);

  log << buffer.GetString() << std::endl;
  log.flush();
}

bool ns_Schedule::Schedule::LimitRessourcesUsages() {
  bool updateStatus = false;
  std::unordered_map<ns_Executor::Executor*, std::vector<struct SRessourcesSummary>> executorsMemoryFull;
  std::unordered_map<ns_Executor::Executor*, std::vector<struct SRessourcesSummary>> executorsCPUFull;
  for(auto& executor : executors_) {
    auto const& [cpuFull, memFull] = executor.second->LimitsState();
    if (memFull) {
      executorsMemoryFull[executor.second] = {};
    }
    if (cpuFull) {
      executorsCPUFull[executor.second] = {};
    }
  }
  std::unordered_map<ns_Schedule::Task*, std::vector<ns_Schedule::Step*>> runningTasksAndSteps;
  for (ns_Schedule::Step* step : stepsRunning_) {
    runningTasksAndSteps[step->task_].push_back(step);
    step->UpdateStats();
    updateStatus = true;
  }
  for (auto& [task, steps] : runningTasksAndSteps) {
    struct SRessourcesSummary ressourcesSummary = task->UpdateStats(steps);
    auto itMem = executorsMemoryFull.find(task->executor_);
    if (itMem != executorsMemoryFull.end()) {
      itMem->second.push_back(ressourcesSummary);
    }
    auto itCPU = executorsCPUFull.find(task->executor_);
    if (itCPU != executorsCPUFull.end()) {
      itCPU->second.push_back(ressourcesSummary);
    }
  }
  for (auto& [executor, tasks] : executorsMemoryFull) {
    if (tasks.empty()) {
      continue;
    }
    SRessourcesSummary const* worst = SRessourcesSummary::ToKillMem(tasks);
    CancelTask(worst->task->id_, "memory pressure too high");

    auto it = executorsCPUFull.find(executor);
    if (it == executorsCPUFull.end()) {
      continue;
    }
    auto toRemove = std::find_if(it->second.begin(), it->second.end(),
        [&worst](SRessourcesSummary const& summary) { return summary.task->id_ == worst->task->id_; });
    if (toRemove != it->second.end()) {
      it->second.erase(toRemove);
    }
  }
  for (auto& [executor, tasks] : executorsCPUFull) {
    if (tasks.empty()) {
      continue;
    }
    SRessourcesSummary const* worst = SRessourcesSummary::ToKillCPU(tasks);
    CancelTask(worst->task->id_, "cpu load is too high");
  }
  return updateStatus;
}

void ns_Schedule::Schedule::HandlerUSR1(int sig) {
  shutdownTasksAtExit__ = !shutdownTasksAtExit__;
  std::stringstream oss;
  oss << "ctl + c will shutdown tasks at exit: " << 
      (shutdownTasksAtExit__ ? "true" : "false");
  LOGE << oss.str() << Log::Flags::End;
}

int ns_Schedule::Schedule::InstallSigUSRHandler() {
    struct sigaction sa = {0};
    sa.sa_handler = HandlerUSR1;
    return sigaction(SIGUSR1, &sa, NULL);
}

// Called by ScheduleLoop holding lockThread_; returns holding it again. The running steps are shut
// down in parallel, without the lock: each one costs the kill grace of its session (up to 4 s
// without cgroups, 2 s with) plus its shutdown script, and they used to run one after the other
// with the lock held.
void ns_Schedule::Schedule::ShutdownAtExit() {
  std::list<ns_Schedule::Step*> toShutdown;
  if (shutdownTasksAtExit__) {
    for (ns_Schedule::Step* step: steps_) {
      if (step->IsRunning()) {
        toShutdown.push_back(step);
      }
    }
  }
  lockThread_.unlock();

  std::vector<std::thread> shutdowns;
  shutdowns.reserve(toShutdown.size());
  for (ns_Schedule::Step* step : toShutdown) {
    shutdowns.emplace_back([step]() {
      try {
        step->Shutdown();
      } catch (std::exception const& e) {
        LOGE << "Shutdown of step " << step->ID() << " failed: " << e.what() << Log::Flags::End;
      } catch (...) {
        LOGE << "Shutdown of step " << step->ID() << " failed" << Log::Flags::End;
      }
    });
  }
  for (std::thread& t : shutdowns) {
    t.join();
  }
  archiver_.WaitForCompletion();

  lockThread_.lock();
}

bool ns_Schedule::Schedule::ProbeLock(uint32_t timeoutMs, uint64_t& waitedMs) {
  auto const start = std::chrono::steady_clock::now();
  bool const taken = lockThread_.try_lock_for(std::chrono::milliseconds(timeoutMs));
  waitedMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start).count());
  if (taken) {
    lockThread_.unlock();
  }
  return taken;
}
