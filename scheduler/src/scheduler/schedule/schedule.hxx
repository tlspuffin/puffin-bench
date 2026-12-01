#pragma once

#include "config.hxx"
#include "step.hxx"
#include "tasksmanager.hxx"
#include "archiver.hxx"
#include "folder_remover.hxx"
#include "executor/executors_provider.hxx"
#include "executor/executor.hxx"
#include "monitor/monitor.hxx"
#include "../api/users_api.hxx"
#include "../system/linux.hxx"
#include "../../utils/file.hxx"
#include <vector>
#include <list>
#include <string>
#include <mutex>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <rapidjson/document.h>

namespace ns_Schedule {

class Schedule : public ns_Executor::ExecutorsProvider {
public:
  Schedule(ns_Schedule::Config const& config, ns_API::UsersAPI& users, 
      ns_System::Linux& os, uint16_t serverPort);
  ~Schedule();
  std::string TaskManagerStateFile() const;
  // Health of the schedule thread as seen by a submission: time needed to take the
  // schedule lock, capped at timeoutMs. Returns false when the lock could not be taken.
  bool ProbeLock(uint32_t timeoutMs, uint64_t& waitedMs);
  bool IsStopping() const { return stopping_.load(); }

  uint64_t AddTask(std::string const& name, std::string const& tasksListPattern, 
      std::string const& functions, 
      std::unordered_map<std::string, std::vector<uint8_t>>& files,
      std::unordered_map<std::string, std::string>& args,
      std::string const& replaceInJSONTaskRoot, 
      std::unordered_map<std::string, std::string>& runtimeConfig, 
      std::string const& user, std::string const& jobType);
  bool CancelStep(uint64_t taskID, uint64_t stepUUID);
  bool CancelTask(uint64_t taskID, std::string const& source);
  bool TaskUpdatePriority(uint64_t taskID, int64_t newPriority);
  // a temporary maximum of cores of an executor (see Executor::SetMaxCores)
  // the folders of tasks that no longer exist in the run path (FolderRemover::UnknownFolders); removes those of them
  // named in names (chosen by a person who saw the list), returns the names removed
  std::vector<FolderRemover::UnknownFolder> UnknownRunFolders();
  std::vector<std::string> CleanupRunFolders(std::vector<std::string> const& names);
  bool ExecutorSetMaxCores(std::string const& name, uint64_t maxCores, uint64_t durationSec, std::string& error);
  bool TaskUpdateArgs(uint64_t taskID, 
      std::unordered_map<std::string, std::string>& newArgs);
  bool DeleteTaksDone(uint64_t taskID);

  ns_Executor::Executor* GetExecutor(std::string const& name) const;
  void GetOutput(
      std::string const& type, std::string const& taskID,
      uint64_t stepUUID, std::string const& stepID, 
      struct FileExtractedText& data);
  bool GetTaskData(std::string const& taskId, 
    std::string& fileStateJSON, std::string& fileArtefacts);
  bool GetTaskFinalData(std::string const& taskId, 
    std::string& fileStateJSON, std::string& fileArtefacts) const;


private:
  void ScheduleLoop();
  void ShutdownAtExit();
  std::list<ns_Schedule::Step*> SearchTasksToRun();
  bool ProcessDelayedCleanup(std::list<ns_Schedule::Step*>& delayedSteps, 
      std::ofstream& stepsDoneFile);
  void ManageEndOfStep(ns_Schedule::Step* step, std::ofstream& stepsDoneFile);
  void ExportRunningSteps(
      std::string const& filename, std::list<ns_Schedule::Step*> const& steps) const;
  void SaveStatus(bool exportRunningSteps);
  static void AppendStepToFinishLog(std::ofstream& log, ns_Schedule::Step const& step);
  bool LimitRessourcesUsages();

  ns_Schedule::Config const& config_;
  std::filesystem::path exportPath_;

  ns_Schedule::TasksManager tasksManager_;

  std::timed_mutex lockThread_;
  std::thread thread_;
  bool threadRunning_;
  // Set as soon as the stop begins: submissions still in flight are refused.
  std::atomic<bool> stopping_;
  std::list<ns_Schedule::Step*> steps_;
  std::list<ns_Schedule::Step*> stepsRunning_;
  std::list<ns_Schedule::Step*> stepsDone_;
  std::string defaultExecutor_;
  std::unordered_map<std::string, ns_Executor::Executor*> executors_;

  ns_Monitor::Monitor monitor_;

  Archiver archiver_;

  ns_System::Linux& os_;

  ns_API::UsersAPI& users_;

  static bool shutdownTasksAtExit__;
  static void HandlerUSR1(int sig);
  static int InstallSigUSRHandler();
};

inline std::string Schedule::TaskManagerStateFile() const {
  return config_.exportPath_ / "tasksmanager.json";
}

};
