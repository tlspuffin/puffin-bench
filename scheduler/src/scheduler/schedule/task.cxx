#include "task.hxx"
#include "step.hxx"
#include "schedule.hxx"
#include "folder_remover.hxx"
#include "executor/executor.hxx"
#include "../../utils/logs.hxx"
#include "../../utils/rapidjson.hxx"
#include "../../utils/variables.hxx"
#include "../../utils/dir.hxx"
#include "../../utils/md5_poco.hxx"
#include <unordered_set>
#include <map>
#include <fstream>
#include <algorithm>
#include <rapidjson/ostreamwrapper.h>
#include <rapidjson/prettywriter.h>

static std::string Args2String(std::unordered_map<std::string, std::string> const& args) {
  std::map<std::string, std::string> const sorted(args.begin(), args.end());
  std::string text;
  for (auto const& [key, value] : sorted) {
    text += key + "=" + value + ";";
  }
  return text;
}

ns_Schedule::Task::Task(uint64_t id, std::string const& name, 
    rapidjson::Value const& configJSON, 
    std::filesystem::path const& inDataPath, 
    std::filesystem::path const& functionsFile, 
    std::unordered_map<std::string, std::vector<uint8_t>> const& files,
    std::filesystem::path const& toolsFolders, 
    std::filesystem::path const& runRootPath, 
    std::filesystem::path const& monitorsRootPath, 
    std::unordered_map<std::string, PublisherConfig> const& publishersConfig, 
    std::unordered_map<std::string, std::string>& args, 
    std::string const& user, std::string const& jobType, 
    std::map<std::string, std::string> md5, std::string apiURL, 
    ns_Executor::ExecutorsProvider const& executorsProvider) 
    : id_(id), name_(name), files_path_(inDataPath), 
    functions_path_(functionsFile), 
    tools_path_(toolsFolders), 
    run_root_path_(runRootPath / std::to_string(id)), 
    logs_path_(run_root_path_ / "logs"), 
    env_path_(run_root_path_ / ".taskenv"), 
    outputs_path_(run_root_path_ / "output"), 
    artefacts_path_(run_root_path_ / "artefacts"), 
    monitors_path_(monitorsRootPath), args_(args), executor_data_(nullptr), 
    root_steps_(), steps_file_(), user_(user), job_type_(jobType), 
    request_cancel_(false), cancel_source_(), publish_(), 
    md5_(std::move(md5)), state_(Task::State::Pending), publish_link_(), 
    flag_(), apiURL_(apiURL), priority_(0), duration_context_(), estimatedEndTime_(0), 
    launcher_(), argsToUpdate_()
{
  if (name_.empty()) {
    name_ = GetOrDefault<std::string>(configJSON, "name", "");
  }

  static rapidjson::Value const emptyObject(rapidjson::kObjectType);
  rapidjson::Value const& extraArgs = GetOrDefault<rapidjson::Value const&>(configJSON, "args", emptyObject);
  for(auto it = extraArgs.MemberBegin(); it != extraArgs.MemberEnd(); ++it) {
    if ((!it->name.IsString()) || (!it->value.IsString())) {
      continue;
    }
    args_.emplace(it->name.GetString(), it->value.GetString());
  }

  std::unordered_map<std::string, std::string> variables;
  for (const auto& [key, value] : args_) {
    variables.emplace(key, value);
  }
  variables.emplace("task_id", std::to_string(id_));
  name_ = ResolveVariables(name_, variables);
  // letters, digits and @ - _ . space, and / for branch names (pr/vuln-catalogue); a name is never part of a path
  name_.erase(std::remove_if(name_.begin(), name_.end(), [](char c) {
    return !std::isalnum(c) && c != '@' && c != '-' && c != '_' && c != '.' && c != ' ' && c != '/';
  }), name_.end());

  executor_name_ = GetOrDefault<std::string>(
      configJSON, "executor_name", "default");
  executor_ = executorsProvider.GetExecutor(executor_name_);
  if (executor_ == nullptr) {
    throw std::runtime_error("Task error, unable to find executor " + executor_name_);
  }

  auto const publishField = configJSON.FindMember("publish");
  if (publishField != configJSON.MemberEnd()) {
    if (!(publishField->value.IsObject())) {
      throw std::runtime_error("Invalid 'publish' in JSON");
    }
    publish_.ReadJSON(publishersConfig, publishField->value, true);
  }

  priority_ = GetOrDefault<int64_t>(configJSON, "priority", priority_);

  launcher_ = ParseJSONObject(configJSON, "launcher", false);

  {
    std::unordered_map<std::string, std::string> alteredVariables(variables);
    alteredVariables.erase("task_id");
    if (configJSON.HasMember("duration_context") && configJSON["duration_context"].IsString()) {
      duration_context_ = ResolveVariables(configJSON["duration_context"].GetString(), alteredVariables);
      if (!duration_context_.empty()) {
        duration_context_ = MD5(duration_context_);
      }
    } else {
      duration_context_ = MD5(ResolveVariables(Args2String(args_), alteredVariables));
    }
  }

  default_smt_mode_ = ns_Schedule::SMT::Mode::UnSet;
  std::string default_smt_mode = GetOrDefault<std::string>(configJSON, "smt_mode", "");
  if (!default_smt_mode.empty()) {
    if (!ns_Schedule::SMT::Parse(default_smt_mode, default_smt_mode_)) {
      throw std::runtime_error("Task error, invalid smt mode " + default_smt_mode);
    }
  }

  for(auto const& [name, _]: files) {
    inputsFiles_.emplace_back(name);
  }

  CreateStepsFromJson(configJSON);
}

ns_Schedule::Task::Task(rapidjson::Value const& config, 
    std::unordered_map<std::string, PublisherConfig> const& publishersConfig, 
    ns_Executor::ExecutorsProvider const& executorsProvider, 
    std::list<ns_Schedule::Step*>& stepsPending, 
    std::list<ns_Schedule::Step*>& stepsRunning, 
    std::list<ns_Schedule::Step*>& stepsDone) 
    : executor_data_(nullptr) {
  if (!config.IsObject()) {
    throw std::runtime_error("Task JSON must be an object");
  }

  try {
    id_ = Get<uint64_t>(config, "id");
    name_ = Get<std::string>(config, "name");
    files_path_ = GetPath(config, "files_path");
    functions_path_ = GetPath(config, "functions_path");
    tools_path_ = GetPath(config, "tools_path");
    run_root_path_ = GetPath(config, "run_root_path");
    logs_path_ = GetPath(config, "logs_path");
    env_path_ = GetPath(config, "env_path");
    outputs_path_ = GetPath(config, "outputs_path");
    artefacts_path_ = GetPath(config, "artefacts_path");
    monitors_path_ = GetPath(config, "monitors_path");
    executor_name_ = Get<std::string>(config, "executor_name");
    executor_ = executorsProvider.GetExecutor(executor_name_);
    if (executor_ == nullptr) {
      throw std::runtime_error("Task error, unable to find executor " + executor_name_);
    }
    if (config.HasMember("executor_data") && config["executor_data"].IsObject()) {
      executor_data_ = executor_->CreateLocalTaskData(config["executor_data"]);
    }

    if ((config.HasMember("args")) && (config["args"].IsArray())) {
    rapidjson::Value const& argsArray = config["args"];
      for (rapidjson::SizeType i = 0; i < argsArray.Size(); i++) {
        rapidjson::Value const& argObject = argsArray[i];
        if (!argObject.IsObject()) {
          LOGE << "Invalid arg object at index " << i << Log::Flags::End;
          continue;
        }
        try {
          std::string key = Get<std::string>(argObject, "key");
          std::string value = Get<std::string>(argObject, "value");
          if (!key.empty()) {
            args_[key] = value;
          }
        } catch (const std::exception& e) {
          LOGE << "Failed to parse arg at index " << i << 
               ": " << e.what() << Log::Flags::End;
        }
      }
    }

    ns_Schedule::SMT::Parse(GetOrDefault<std::string>(config, "smt_mode", ""), default_smt_mode_);

    std::list<ns_Schedule::Step*> loadedSteps;
    std::unordered_map<uint64_t, ns_Schedule::Step*> loadedStepsIndex;
    std::unordered_map<uint64_t, ns_Schedule::Step::UUIDDependencies> loadedStepsDeps;
    if (config.HasMember("steps") && config["steps"].IsObject()) {
      rapidjson::Value const& stepsObject = config["steps"];
      for (auto stepIt = stepsObject.MemberBegin(); 
          stepIt != stepsObject.MemberEnd(); ++stepIt) {
        uint64_t stepUUID = std::stoull(stepIt->name.GetString());
        const rapidjson::Value& stepConfig = stepIt->value;
        ns_Schedule::Step::UUIDDependencies& dependencies = loadedStepsDeps[stepUUID];
        ns_Schedule::Step* step = new Step(this, stepConfig, dependencies);
        steps_.push_back(step);
        loadedSteps.push_back(step);
        loadedStepsIndex.emplace(stepUUID, step);
      }
    }
    for (ns_Schedule::Step* step: loadedSteps) {
      uint64_t uuid = step->uuid_;
      step->next_ = loadedStepsIndex.at(loadedStepsDeps.at(uuid).next);
      step->previous_ = loadedStepsIndex.at(loadedStepsDeps.at(uuid).previous);
      for(auto& stepUUID: loadedStepsDeps.at(uuid).depend_from) {
        step->depend_from_.push_back(loadedStepsIndex.at(stepUUID));
      }
      for(auto& stepUUID: loadedStepsDeps.at(uuid).dependencies) {
        step->dependencies_.push_back(loadedStepsIndex.at(stepUUID));
      }
      if (step->IsRunning()) {
        executor_->CheckReloadRunning(*step);
        if (step->IsRunning()) {
          stepsRunning.push_back(step);
          stepsPending.push_back(step);
        } else if (step->IsDone()) {
          stepsDone.push_back(step);
          stepsPending.push_back(step);
        }
      }
      if (step->IsReady()) {
        stepsPending.push_back(step);
      }
    }

    if (config.HasMember("root_steps") && config["root_steps"].IsArray()) {
      const rapidjson::Value& rootStepsArray = config["root_steps"];
      for (rapidjson::SizeType i = 0; i < rootStepsArray.Size(); i++) {
        if (!rootStepsArray[i].IsUint64()) {
          LOGW << "Invalid root_step UUID at index " << i << Log::Flags::End;
          continue;
        }
        uint64_t stepUUID = rootStepsArray[i].GetUint64();
        root_steps_.push_back(loadedStepsIndex.at(stepUUID));
      }
    }

    if (root_steps_.empty()) {
      throw std::runtime_error("Task must have at least one root step");
    }

    std::filesystem::path stepsFile = logs_path_ / ".steps.json";
    steps_file_.open(stepsFile, std::ios::app);
    if (!steps_file_.is_open()) {
      throw std::runtime_error("Unable to create file " + 
          stepsFile.string());
    }

    user_ = GetOrDefault<std::string>(config, "user", "anonymous");
    job_type_ = GetOrDefault<std::string>(config, "job_type", "unknown");

    request_cancel_ = Get<bool>(config, "request_cancel");
    cancel_source_ = Get<std::string>(config, "cancel_source");

    if (config.HasMember("publish")) {
      publish_.ReadJSON(publishersConfig, config["publish"], false);
    }

    rapidjson::Value::ConstObject md5Object = Get<rapidjson::Value::ConstObject>(config, "md5");
    for(auto const& md5: md5Object) {
      if ((!md5.name.IsString()) || (!md5.value.IsString())) {
        throw std::runtime_error("Task have malformated md5 informations");
      }
      md5_[md5.name.GetString()] = md5.value.GetString();
    }

    state_ = StateStringToEnum(Get<std::string>(config, "state"));
    publish_link_ = Get<std::string>(config, "publish_link");
    flag_ = ParseJSONObject(config, "flag", false);

    apiURL_ = Get<std::string>(config, "api_url");

    priority_ = Get<int64_t>(config, "priority");

    if (config.HasMember("duration_context") && config["duration_context"].IsString()) {
      duration_context_ = Get<std::string>(config, "duration_context");
    } else {
      std::unordered_map<std::string, std::string> variables;
      for (const auto& [key, value] : args_) {
        variables.emplace(key, value);
      }
      duration_context_ = MD5(ResolveVariables(Args2String(args_), variables));
    }
    estimatedEndTime_ = Get<int64_t>(config, "estimated_end_time");

    launcher_ = Get<std::string>(config, "launcher");

    if ((config.HasMember("argsToUpdate")) && (config["argsToUpdate"].IsArray())) {
      rapidjson::Value const& argsArray = config["argsToUpdate"];
      for (rapidjson::SizeType i = 0; i < argsArray.Size(); i++) {
        rapidjson::Value const& argObject = argsArray[i];
        if (!argObject.IsObject()) {
          LOGE << "Invalid arg object at index " << i << Log::Flags::End;
          continue;
        }
        try {
          std::string key = Get<std::string>(argObject, "key");
          std::string value = Get<std::string>(argObject, "value");
          if (!key.empty()) {
            argsToUpdate_[key] = value;
          }
        } catch (const std::exception& e) {
          LOGE << "Failed to parse arg at index " << i << 
               ": " << e.what() << Log::Flags::End;
        }
      }
    }

    auto const inputsFilesIt = config.FindMember("input_files");
    if (inputsFilesIt != config.MemberEnd() && inputsFilesIt->value.IsArray()) {
      rapidjson::Value const& inputFilesArray = inputsFilesIt->value;
      for (rapidjson::SizeType i = 0; i < inputFilesArray.Size(); i++) {
        rapidjson::Value const& inputFile = inputFilesArray[i];
        if (!inputFile.IsString()) {
          LOGE << "Invalid input file at index " << i << Log::Flags::End;
          continue;
        }
        inputsFiles_.emplace_back(inputFile.GetString());
      }
    }
  } catch(std::exception const& e) {
    Destroy();
    throw;
  }
}

ns_Schedule::Task::~Task() {
  Destroy();
}

void ns_Schedule::Task::Cancel(std::string const& source) {
  if (!request_cancel_) {
    cancel_source_ = source;
  }
  state_ = Task::State::Cancelled;
  request_cancel_ = true;
  LOGI << "Cancel task " << id_ << " 1st source:" << cancel_source_ << Log::Flags::End;
}

void ns_Schedule::Task::Execute(ns_Schedule::Step* step, bool uniqueStep) {
  if (uniqueStep) {
    ApplyPendingArgs();
  }
  if (state_ == Task::State::Pending) {
    PrepareToRun();
  }
  executor_->Execute(*step);
}

bool ns_Schedule::Task::PrepareToRun() {
  executor_->TaskPrepareToRun(this);

  CreateRunFolders();

  SaveGlobalParameters(args_, env_path_);

  std::filesystem::path stepsFile = logs_path_ / ".steps.json";
  steps_file_.open(stepsFile);
  if (!steps_file_.is_open()) {
    throw std::runtime_error("Unable to create file " + 
        stepsFile.string());
  }

  state_ = Task::State::Running;

  return true;
}

struct ns_Schedule::ArchiveJob ns_Schedule::Task::FinalizeAndArchive(
    std::filesystem::path const& savePath) {
  estimatedEndTime_ = 
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();

  if (steps_file_.is_open()) {
    steps_file_.close();
  }

  // a task that never started has no run folders (nor global parameters). Cancelled, it is archived like any cancelled
  // task, with empty logs and artefacts, so that the history keeps it (UsersAPI::UserTasks drops an entry without its
  // <id>.json); a task ends without starting only when cancelled.
  bool const started = !IsPending();
  if (!started && !request_cancel_) {
    DeleteRunFolders();
    return ArchiveJob();
  }

  std::string id = std::to_string(id_);
  std::filesystem::path finalSavePath = savePath / id;

  std::filesystem::path taskJSONfile = savePath / (id+".json");

  std::unordered_map<std::string, std::string> variables;
  if (started) {
    variables = LoadGlobalParameters(env_path_);
  }
  for (const auto& [key, value] : args_) {
    variables.emplace(key, value);
  }
  variables.emplace("TASK_ID", id);
  variables.emplace("TASK_USER", user_);
  variables.emplace("TASK_JOB_TYPE", job_type_);

  publish_link_ = (request_cancel_ ? "" : publish_.ViewLink(variables));

  try {
    if (!std::filesystem::create_directory(finalSavePath)) {
      throw std::runtime_error("Unable to create save directory (" + finalSavePath.string() + ")");
    }

    if (state_ == Task::State::Running) {
      state_ = Task::State::Done;
    }

    rapidjson::Document doc;
    doc.SetObject();
    rapidjson::MemoryPoolAllocator<>& alloc = doc.GetAllocator();
    rapidjson::Value taskJSON(rapidjson::kObjectType);
    ToJSON(taskJSON, alloc, nullptr);
    doc.AddMember("task", taskJSON, alloc);
    std::ofstream ofs(taskJSONfile);
    if (ofs.is_open()) {
      rapidjson::OStreamWrapper osw(ofs);
      rapidjson::PrettyWriter<rapidjson::OStreamWrapper> writer(osw);
      doc.Accept(writer);
      ofs.close();
    } else {
      LOGE << "Error while saving task informations in save storage: " << taskJSONfile << Log::Flags::End;
    }

    if (started) {
      std::filesystem::rename(artefacts_path_, finalSavePath / "artefacts");
      std::filesystem::rename(logs_path_, finalSavePath / "logs");
    } else {
      std::filesystem::create_directory(finalSavePath / "artefacts");
      std::filesystem::create_directory(finalSavePath / "logs");
    }
  } catch(std::runtime_error const& e) {
    LOGE << "Error while moving resultats from running to save storage\n" <<
        "All keep in " << run_root_path_ << "\n\t" << e.what() << Log::Flags::End;
    return ArchiveJob();
  } catch(...) {
    LOGE << "Unknown Error while moving resultats from running to save storage\n" <<
        "All keep in " << run_root_path_ << Log::Flags::End;
    return ArchiveJob();
  }

  if (started) {
    executor_->TaskFinalize(executor_data_, this);
  }

  DeleteRunFolders();

  return ArchiveJob(publish_, variables, finalSavePath.string() + ".zip", 
      { taskJSONfile, finalSavePath / "artefacts", finalSavePath / "logs" }, 
      finalSavePath, finalSavePath);
}

void ns_Schedule::Task::ToJSON(rapidjson::Value& out, 
    rapidjson::Document::AllocatorType& alloc, 
    ns_Schedule::Step const* step) {
  out.AddMember("id", id_, alloc);
  out.AddMember("name", rapidjson::Value(name_.c_str(), alloc), alloc);
  out.AddMember("files_path", rapidjson::Value(files_path_.c_str(), alloc), alloc);
  out.AddMember("functions_path", rapidjson::Value(functions_path_.c_str(), alloc), alloc);
  out.AddMember("tools_path", rapidjson::Value(tools_path_.c_str(), alloc), alloc);
  out.AddMember("run_root_path", rapidjson::Value(run_root_path_.c_str(), alloc), alloc);

  out.AddMember("logs_path", rapidjson::Value(logs_path_.c_str(), alloc), alloc);
  out.AddMember("env_path", rapidjson::Value(env_path_.c_str(), alloc), alloc);
  out.AddMember("outputs_path", rapidjson::Value(outputs_path_.c_str(), alloc), alloc);
  out.AddMember("artefacts_path", rapidjson::Value(artefacts_path_.c_str(), alloc), alloc);

  out.AddMember("monitors_path", rapidjson::Value(monitors_path_.c_str(), alloc), alloc);

  out.AddMember("user", rapidjson::Value(user_.c_str(), alloc), alloc);
  out.AddMember("job_type", rapidjson::Value(job_type_.c_str(), alloc), alloc);

  out.AddMember("request_cancel", request_cancel_, alloc);
  out.AddMember("cancel_source", rapidjson::Value(cancel_source_.c_str(), alloc), alloc);

  out.AddMember("executor_name", rapidjson::Value(executor_name_.c_str(), alloc), alloc);
  if (executor_data_ != nullptr) {
    rapidjson::Value executorDataJSON(rapidjson::kObjectType);
    executor_data_->ToJSON(executorDataJSON, alloc);
    out.AddMember("executor_data", executorDataJSON, alloc);
  }

  std::unordered_set<ns_Schedule::Step*> uniqueSteps;
  for (ns_Schedule::Step* const step : root_steps_) {
    uniqueSteps.insert(step);
  }
  rapidjson::Value rootStepsArray(rapidjson::kArrayType);
  for (ns_Schedule::Step* const step: uniqueSteps) {
    rootStepsArray.PushBack(step->uuid_, alloc);
  }
  out.AddMember("root_steps", rootStepsArray, alloc);

  if (step == nullptr) {
    rapidjson::Value stepsObject(rapidjson::kObjectType);
    while (uniqueSteps.size() > 0) {
      std::unordered_set<ns_Schedule::Step*> uniqueDependenciesSteps;
      for (ns_Schedule::Step* const step: uniqueSteps) {
        for(ns_Schedule::Step* dependency: step->dependencies_) {
          uniqueDependenciesSteps.insert(dependency);
        }
        rapidjson::Value stepObject(rapidjson::kObjectType);
        step->ToJSON(stepObject, alloc, false);
        stepsObject.AddMember(
            rapidjson::Value(std::to_string(step->uuid_).c_str(), alloc), stepObject, alloc);
      }
      uniqueSteps.swap(uniqueDependenciesSteps);
    }
    out.AddMember("steps", stepsObject, alloc);
  }

  rapidjson::Value argsArray(rapidjson::kArrayType);
  rapidjson::Value argsToUpdateArray(rapidjson::kArrayType);
  {
    std::lock_guard lock(argsMutex_);
    for (const auto& pair : args_) {
      rapidjson::Value argObject(rapidjson::kObjectType);
      argObject.AddMember("key", 
          rapidjson::Value(pair.first.c_str(), alloc), alloc);
      argObject.AddMember("value", 
          rapidjson::Value(pair.second.c_str(), alloc), alloc);
      argsArray.PushBack(argObject, alloc);
    }
    for (const auto& pair : argsToUpdate_) {
      rapidjson::Value argObject(rapidjson::kObjectType);
      argObject.AddMember("key", 
          rapidjson::Value(pair.first.c_str(), alloc), alloc);
      argObject.AddMember("value", 
          rapidjson::Value(pair.second.c_str(), alloc), alloc);
      argsToUpdateArray.PushBack(argObject, alloc);
    }
  }
  out.AddMember("args", argsArray, alloc);
  out.AddMember("argsToUpdate", argsToUpdateArray, alloc);

  rapidjson::Value publishObject(rapidjson::kObjectType);
  publish_.ToJSON(publishObject, alloc);
  out.AddMember("publish", publishObject, alloc);

  rapidjson::Value md5Object(rapidjson::kObjectType);
  for (auto const& [file, md5]: md5_) {
    md5Object.AddMember(
        rapidjson::Value(file.c_str(), alloc), rapidjson::Value(md5.c_str(), alloc), alloc);
  }
  out.AddMember("md5", md5Object, alloc);

  out.AddMember("state", rapidjson::Value(StateEnumToString(state_).c_str(), alloc), alloc);
  out.AddMember("publish_link", rapidjson::Value(publish_link_.c_str(), alloc), alloc);
  out.AddMember("flag", FlagJSON(alloc), alloc);

  out.AddMember("api_url", rapidjson::Value(apiURL_.c_str(), alloc), alloc);

  out.AddMember("priority", priority_, alloc);

  out.AddMember("duration_context", rapidjson::Value(duration_context_.c_str(), alloc), alloc);
  out.AddMember("estimated_end_time", estimatedEndTime_, alloc);

  out.AddMember("launcher", StringToJSON(alloc, launcher_), alloc);

  out.AddMember("smt_mode", rapidjson::Value(ns_Schedule::SMT::Label(default_smt_mode_).c_str(), alloc), alloc);

  rapidjson::Value inFiles(rapidjson::kArrayType);
  {
    for (std::string const& file : inputsFiles_) {
      inFiles.PushBack(rapidjson::Value(file.c_str(), alloc), alloc);
    }
  }
  out.AddMember("input_files", inFiles, alloc);
}

bool ns_Schedule::Task::CreateRunFolders() {
  std::error_code ec;
  for(std::filesystem::path path : {
      run_root_path_, logs_path_, 
      outputs_path_, artefacts_path_
  }) {
    if (!std::filesystem::create_directories(path, ec)) {
      throw std::runtime_error(
          "create dir " + path.string() + std::string(" failed: errno=") + 
          std::to_string(ec.value()) + " (" + ec.message() + ")"
      );
    }
  }

  std::filesystem::copy(functions_path_, logs_path_ / "script.sh", ec);
  if (ec) {
    throw std::runtime_error(
        "copy script.sh failed: errno=" + std::to_string(ec.value()) + " (" + ec.message() + ")"
    );
  }
  std::filesystem::create_directories(logs_path_ / "job", ec);
  if (ec) {
    throw std::runtime_error(
        "create dir " + (logs_path_ / "job").string() + std::string(" failed: errno=") + 
        std::to_string(ec.value()) + " (" + ec.message() + ")"
    );
  }
  for(std::string const& file: inputsFiles_) {
    std::filesystem::copy(files_path_ / file, logs_path_ / "job" / file, ec);
    if (ec) {
      throw std::runtime_error(
          "copy " + file + " failed: errno=" + std::to_string(ec.value()) + " (" + ec.message() + ")"
      );
    }
  }

  return true;
}

bool ns_Schedule::Task::DeleteRunFolders() {
  bool success = true;
  for(std::filesystem::path const& path:
      { run_root_path_, functions_path_, files_path_ }) {
    // the run folder (checkouts, builds) is removed in the background: removing it here held the schedule
    // lock, and new task submissions, for minutes
    if ((path == run_root_path_) && FolderRemover::Instance().Remove(path)) {
      continue;
    }
    std::error_code ec;
    if (std::filesystem::remove_all(path, ec) == -1) {
      success = false;
      LOGE << "Error while removing " << path << "\n" <<
          "\t" << ec.value() << ": " << ec.message() << Log::Flags::End;
    }
  }
  return success;
}

struct ns_Schedule::SRessourcesSummary ns_Schedule::Task::UpdateStats(std::vector<ns_Schedule::Step*> steps) {
  std::chrono::milliseconds running_time = std::chrono::milliseconds(1);
  std::chrono::time_point<std::chrono::system_clock> now = 
      std::chrono::time_point<std::chrono::system_clock>::clock::now();
  std::vector<ns_Executor::ExecutorData*> stepsExecutorData;
  stepsExecutorData.reserve(steps.size());
  for(ns_Schedule::Step const* step: steps) {
    if (step->IsRunning()) {
      stepsExecutorData.push_back(step->executor_data_);
      running_time += std::chrono::duration_cast<std::chrono::milliseconds>(now - step->StartTime());
    } else {
      running_time += step->RunTime();
    }
  }
  std::pair<int8_t, int8_t> ressourcesUsage = executor_->UpdateTaskStats(executor_data_, stepsExecutorData);
  return { ressourcesUsage.first, ressourcesUsage.second, this, running_time };
}

bool ns_Schedule::Task::AllOtherStepsProcessedAfterCancel(ns_Schedule::Step* step) const {
  if (!request_cancel_) {
    throw std::runtime_error("ns_Schedule::Task::AllOtherStepsProcessedAfterCancel can only be called on canceled task");
  }
  bool isLastStep = true;
  for(ns_Schedule::Step const* astep: steps_) {
    if (step == astep) {
      continue;
    }
    if ((!astep->IsPending()) && (!astep->WasProcessed())) {
      isLastStep = false;
    }
  }
  return isLastStep;
}

void ns_Schedule::Task::UpdateArgs(std::unordered_map<std::string, std::string>& newArgs) {
  std::lock_guard<std::mutex> lock(argsMutex_);
  if (argsToUpdate_.empty()) {
    argsToUpdate_.swap(newArgs);
  } else {
    for(auto const& [key, value]: newArgs) {
      argsToUpdate_[key] = value;
    }
  }
}

void ns_Schedule::Task::ApplyPendingArgs() {
  std::lock_guard<std::mutex> lock(argsMutex_);
  if (state_ == State::Pending)  {
    for (const auto& [key, value] : argsToUpdate_) {
      args_[key] = value;
    }
  } else if (state_ == State::Running){
    executor_->SyncTaskEnvironment(executor_data_);
    args_ = LoadGlobalParameters(env_path_);
    for (const auto& [key, value] : argsToUpdate_) {
      args_[key] = value;
    }
    SaveGlobalParameters(args_, env_path_);
    executor_->UpdateTaskEnvironment(executor_data_);
  }
  argsToUpdate_.clear();
}

void ns_Schedule::Task::CreateStepsFromJson(
    rapidjson::Value const& configJSON) {
  std::list<ns_Schedule::Step*> parent_stack;
  std::list<ns_Schedule::Step*> current_stack;
  bool is_root_steps = true;

  std::vector<rapidjson::Value const*> configurationsList;
  std::unordered_map<std::string, rapidjson::Value const*> configurationsMap;
  auto const configurationsField = configJSON.FindMember("configurations");
  if (configurationsField != configJSON.MemberEnd()) {
    if (!(configurationsField->value.IsObject())) {
      throw std::runtime_error("Invalid 'configurations' in JSON");
    }
    for(auto entry = configurationsField->value.MemberBegin(); 
        entry != configurationsField->value.MemberEnd(); ++entry) {
      if (!(entry->value.IsObject())) {
        throw std::runtime_error(std::string("Invalid configuration '") + 
            entry->name.GetString() + "', should be an object");
      }
      configurationsMap.emplace(entry->name.GetString(), &entry->value);
      configurationsList.emplace_back(&entry->name);
    }
  }

  if (!configJSON.HasMember("flow") || !configJSON["flow"].IsArray()) {
    throw std::runtime_error("Invalid or missing 'flow' in JSON");
  }

  uint64_t step_id = 0;

  rapidjson::Value const& flow = configJSON["flow"];

  for (rapidjson::SizeType i = 0; i < flow.Size(); ++i) {
    uint64_t run_id = 0;
    rapidjson::Value const& flowElement = flow[i];

    std::vector<rapidjson::Value const*> runList;

    rapidjson::Value const* streamsConfigJSON[2] = {nullptr, nullptr};

    std::vector<rapidjson::Value const*> configurationsJSON {nullptr, nullptr};

    std::queue<rapidjson::Value const*> flowElements;
    ns_Schedule::Step* step = nullptr;
    try {
      if (flowElement.IsObject()) {
        flowElements.push(&flowElement);
      } else if (flowElement.IsArray()) {
        for(auto const& element: flowElement.GetArray()) {
          if (!element.IsObject()) {
            continue;
          }
          if (!element.HasMember("step")) {
            auto groupConfigurationField = element.FindMember("configuration");
            if (groupConfigurationField != element.MemberEnd()) {
              if (!(groupConfigurationField->value.IsObject())) {
                throw std::runtime_error("invalid group configuration type, should be an object");
              }
              configurationsJSON[0] = &groupConfigurationField->value;
            }
            if (element.HasMember("streams") && element["streams"].IsArray()) {
              streamsConfigJSON[0] = &element["streams"];
            }
            if (element.HasMember("run") && element["run"].IsArray()) {
              rapidjson::Value const& run_array = element["run"];
              if (run_array.Size() != 0) {
                for (rapidjson::SizeType j = 0; j < run_array.Size(); ++j) {
                  runList.push_back(&(run_array[j]));
                }
              } else {
                if (configurationsList.empty()) {
                  throw std::runtime_error("empty run array requiere a global configuration object");
                }
                runList = configurationsList;
              }
            }
          } else if (element.HasMember("step")) {
            flowElements.push(&element);
          }
        }
      } else {
        continue;
      }

      size_t flowElementsSize = flowElements.size();
      if (flowElementsSize == 0) {
        throw std::runtime_error("empty flow is not supported");
      }

      uint64_t group_id = flowElementsSize == 1 ? 0 : (step_id + 1);
      bool stepsGroupStart = group_id != 0;
      do {
        rapidjson::Value const& stepJSON = *(flowElements.front());
        flowElements.pop();

        if (!stepJSON.HasMember("step") || !stepJSON["step"].IsString()) {
          continue;
        }

        uint16_t stepsGroupStatus = Step::stepsGroup_None_;
        if (group_id != 0) {
          if (stepsGroupStart) {
            stepsGroupStatus = Step::stepsGroup_Begin_;
          } else if (flowElements.empty()) {
            stepsGroupStatus = Step::stepsGroup_End_;
          } else {
            stepsGroupStatus = Step::stepsGroup_In_;
          }
        }

        current_stack.clear();

        std::string const& step_name = stepJSON["step"].GetString();

        rapidjson::Value const* monitorJSON = nullptr;
        if (stepJSON.HasMember("monitor") && (stepJSON["monitor"].IsObject())) {
          monitorJSON = &(stepJSON["monitor"]);
        }

        streamsConfigJSON[1] = nullptr;
        if (stepJSON.HasMember("streams") && stepJSON["streams"].IsArray()) {
          streamsConfigJSON[1] = &stepJSON["streams"];
        }

        configurationsJSON[1] = nullptr;
        auto stepConfigurationField = stepJSON.FindMember("configuration");
        if (stepConfigurationField != stepJSON.MemberEnd()) {
          if (!(stepConfigurationField->value.IsObject())) {
            throw std::runtime_error("invalid step configuration type, should be an object");
          }
          configurationsJSON[1] = &stepConfigurationField->value;
        }

        step = new ns_Schedule::Step(this, step_name, 
            run_id++, step_id, group_id, stepsGroupStatus, parent_stack, 
            configurationsJSON, monitorJSON, streamsConfigJSON);

        ns_Schedule::Step* first_step = step;
        if (stepJSON.HasMember("run") && stepJSON["run"].IsArray()) {
          if (stepsGroupStatus != Step::stepsGroup_None_) {
            throw std::runtime_error("step inside a group can not have a run field");
          }
          rapidjson::Value const& run_array = stepJSON["run"];
          if (run_array.Size() != 0) {
            for (rapidjson::SizeType j = 0; j < run_array.Size(); ++j) {
              runList.push_back(&(run_array[j]));
            }
          } else {
            if (configurationsList.empty()) {
              throw std::runtime_error("empty run array requiere a global configuration object");
            }
            runList = configurationsList;
          }
        }
        if (!runList.empty()) {
          for(size_t j=0; j<runList.size(); ++j) {
            rapidjson::Value const& run = *(runList[j]);
            if (j != 0) {
              step->next_ = new ns_Schedule::Step(*step, run_id++, j, 0, group_id, 
                  parent_stack, configurationsMap, configurationsJSON, &run);
              step = step->next_;
            } else {
              step->ResetConfig(configurationsMap, configurationsJSON, &run);
            }
            ns_Schedule::SMT::Mode supportedSMTMode = ns_Schedule::SMT::Mode::UnSet;
            uint64_t nbCores = executor_->CanRun(step, supportedSMTMode);
            if (nbCores == 0) {
              throw std::runtime_error("Step " + step->ID() + " requires too many resources");
            }
            step->request_smt_mode_ = supportedSMTMode;
            step->nb_cores_reserved_ = nbCores;

            current_stack.push_back(step);
            steps_.push_front(step);
            ns_Schedule::Step* attemptStep = step;
            for (uint64_t attempt=1; attempt<step->nb_retry_; ++attempt) {
              attemptStep->next_ = new ns_Schedule::Step(*attemptStep, run_id++, attempt, parent_stack);
              attemptStep = attemptStep->next_;
              current_stack.push_back(attemptStep);
              steps_.push_front(attemptStep);
            }
            step = attemptStep;
          }
        } else {
          ns_Schedule::SMT::Mode supportedSMTMode = ns_Schedule::SMT::Mode::UnSet;
          uint64_t nbCores = executor_->CanRun(step, supportedSMTMode);
          if (nbCores == 0) {
            throw std::runtime_error("Step "+ step->ID() +" requires too many resources");
          }
          step->request_smt_mode_ = supportedSMTMode;
          step->nb_cores_reserved_ = nbCores;
          current_stack.push_back(step);
          steps_.push_front(step);
          ns_Schedule::Step* attemptStep = step;
          for (uint64_t attempt=1; attempt<step->nb_retry_; ++attempt) {
            attemptStep->next_ = new ns_Schedule::Step(*attemptStep, run_id++, attempt, parent_stack);
            attemptStep = attemptStep->next_;
            current_stack.push_back(attemptStep);
            steps_.push_front(attemptStep);
          }
        }
        first_step->previous_ = current_stack.back();
        first_step->previous_->next_ = first_step;

        if (!parent_stack.empty()) {
          if ((parent_stack.front()->group_status_ == Step::stepsGroup_None_) || 
            (parent_stack.front()->group_status_ == Step::stepsGroup_End_)) {
            for(auto& parent : parent_stack) {
              parent->dependencies_.insert(
                  parent->dependencies_.end(),
                  current_stack.rbegin(), current_stack.rend()
              );
            }
          } else {
            for(auto& parent : parent_stack) {
              for(auto& step : current_stack) {
                if ((parent->rank_id_ == step->rank_id_) && (parent->attempt_id_ == step->attempt_id_)) {
                  parent->dependencies_.push_back(step);
                }
              }
            }
          }
        }

        if (is_root_steps) {
          root_steps_ = current_stack;
          is_root_steps = false;
        }

        parent_stack = current_stack;

        step_id++;
        stepsGroupStart = false;
      } while (!flowElements.empty());
    } catch (std::exception const& e) {
      bool doDelete = true;
      for(ns_Schedule::Step* s: steps_) {
        doDelete &= (s != step);
        delete s;
      }
      if (doDelete) {
        delete step;
      }
      root_steps_.clear();
      steps_.clear();
      throw;
    }
    step = nullptr;
  }
  if (root_steps_.empty()) {
    Destroy();
    throw std::runtime_error("empty flow is not supported");
  }
}

void ns_Schedule::Task::Destroy() {
  for(ns_Schedule::Step* step: steps_) {
    delete step;
  }
  root_steps_.clear();
  steps_.clear();
  if (steps_file_.is_open()) {
    steps_file_.close();
  }
  if (executor_data_ != nullptr) {
    delete executor_data_;
    executor_data_ = nullptr;
  }
}

std::unordered_map<std::string, std::string> 
ns_Schedule::Task::LoadGlobalParameters(std::filesystem::path const& file) {
  std::ifstream ifs(file);
  if (!ifs.is_open()) {
    throw std::runtime_error("[Task::LoadGlobalParameters] Unable to open parameters file: " + 
        file.string());
  }
  std::unordered_map<std::string, std::string> parameters;
  std::string line;
  while (std::getline(ifs, line)) {
    size_t pos = line.find("=");
    if ((pos == std::string::npos) || (pos == 0)) {
      continue;
    }
    parameters.emplace(line.substr(0, pos), line.substr(pos + 1));
  }
  return parameters;
}

void ns_Schedule::Task::SaveGlobalParameters(
    std::unordered_map<std::string, std::string> const& parameters, 
    std::filesystem::path const& file) {
  std::string tmpFile = file.string() + ".c.tmp";
  std::ofstream ofs = std::ofstream(tmpFile, std::ios::trunc);
  if (!ofs.is_open()) {
    throw std::runtime_error("[Task::SaveGlobalParameters] Unable to open for write paramerters file: " + 
        tmpFile);
  }
  for(auto const& parameter: parameters) {
    ofs << parameter.first << "=" << parameter.second << '\n';
  }
  ofs.close();
  if (ofs.fail()) {
    throw std::runtime_error("[Task::SaveGlobalParameters] Error while writting: " + 
        tmpFile);
  }
  std::error_code ec;
  std::filesystem::rename(tmpFile, file, ec);
  if (ec) {
    throw std::runtime_error("[Task::SaveGlobalParameters] Unable to rename " + tmpFile + " in " + 
        file.string());
  }
}

std::string ns_Schedule::Task::StateEnumToString(ns_Schedule::Task::State state) {
  static std::unordered_map<ns_Schedule::Task::State, std::string> map {
      { Task::State::Pending, "Pending" }, 
      { Task::State::Running, "Running" }, 
      { Task::State::Done, "Done" }, 
      { Task::State::Cancelled, "Cancelled" },
  };
  return map.at(state);
}

ns_Schedule::Task::State ns_Schedule::Task::StateStringToEnum(std::string const& state) {
  static std::unordered_map<std::string, ns_Schedule::Task::State> map {
      { "Pending", Task::State::Pending }, 
      { "Running", Task::State::Running }, 
      { "Done", Task::State::Done }, 
      { "Cancelled", Task::State::Cancelled },
  };
  return map.at(state);
}

rapidjson::Value ns_Schedule::Task::HistorySummaryJSON(rapidjson::Document::AllocatorType& alloc) const {
  uint64_t total = 0, ok = 0, failed = 0, timedOut = 0, cancelled = 0, other = 0;
  uint64_t start = 0, end = 0;
  double coreMs = 0;
  for (ns_Schedule::Step const* step : steps_) {
    ++total;
    std::string const state = step->StateName();
    if (state == "Done") {
      (step->exit_code_ == 0) ? ++ok : ++failed;
    } else if (state == "TimedOut") {
      ++timedOut;
    } else if (state == "Cancelled") {
      ++cancelled;
    } else {
      ++other;
    }
    uint64_t const stepStart = step->StartMs();
    uint64_t const stepEnd = step->EndMs();
    if ((stepStart > 0) && ((start == 0) || (stepStart < start))) {
      start = stepStart;
    }
    if (stepEnd > end) {
      end = stepEnd;
    }
    if ((stepStart > 0) && (stepEnd > stepStart)) {
      coreMs += static_cast<double>(stepEnd - stepStart) * static_cast<double>(step->nb_cores_);
    }
  }
  rapidjson::Value steps(rapidjson::kObjectType);
  steps.AddMember("total", total, alloc);
  steps.AddMember("ok", ok, alloc);
  steps.AddMember("failed", failed, alloc);
  steps.AddMember("timed_out", timedOut, alloc);
  steps.AddMember("cancelled", cancelled, alloc);
  steps.AddMember("other", other, alloc);
  rapidjson::Value summary(rapidjson::kObjectType);
  summary.AddMember("steps", steps, alloc);
  summary.AddMember("core_hours", coreMs / 3600000.0, alloc);
  summary.AddMember("start_timestamp", start, alloc);
  summary.AddMember("end_steps_timestamp", end, alloc);
  return summary;
}

