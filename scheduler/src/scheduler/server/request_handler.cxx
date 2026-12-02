#include "request_handler.hxx"
#include "server.hxx"
#include "parts_handler.hxx"
#include "../../utils/logs.hxx"
#include "../../utils/rapidjson.hxx"
#include <fstream>
#include <unordered_map>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Stringifier.h>
#include <Poco/Net/HTTPServerRequest.h>
#include <Poco/Base64Encoder.h>
#include <Poco/StreamCopier.h>
#include <Poco/URI.h>
#include <sys/stat.h>
#include <Poco/DateTime.h>
#include <Poco/DateTimeFormat.h>
#include <Poco/DateTimeFormatter.h>
#include <Poco/DateTimeParser.h>
#include <Poco/Timestamp.h>

namespace {
// Static files are revalidated on every load ("Cache-Control: no-cache" with their modification time as
// Last-Modified): an unchanged file costs a 304, a changed one is sent at once. Without these headers browsers reused
// files of an earlier version (a page script after an update) until a hard reload.
// True when the request's If-Modified-Since is not older than the file: the 304 is sent.
bool NotModifiedSince(Poco::Net::HTTPServerRequest const& request, Poco::Net::HTTPServerResponse& response,
    std::filesystem::path const& file) {
  response.set("Cache-Control", "no-cache");
  struct stat info {};
  if (::stat(file.c_str(), &info) != 0) {
    return false;
  }
  Poco::Timestamp const modified = Poco::Timestamp::fromEpochTime(info.st_mtime);
  response.set("Last-Modified", Poco::DateTimeFormatter::format(modified, Poco::DateTimeFormat::HTTP_FORMAT));
  if (!request.has("If-Modified-Since")) {
    return false;
  }
  try {
    int tzd = 0;
    Poco::DateTime const since = Poco::DateTimeParser::parse(Poco::DateTimeFormat::HTTP_FORMAT,
        request.get("If-Modified-Since"), tzd);
    if (since.timestamp().epochTime() - tzd >= modified.epochTime()) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_NOT_MODIFIED);
      response.setContentLength(0);
      response.send();
      return true;
    }
  } catch (...) {
    // an unreadable date: the file is sent
  }
  return false;
}
};


inline static bool ToBool(std::string const& v) {
  return v == "1" || v == "true" || v == "on" || v == "yes";
};

bool ns_Server::RequestHandler::ManageCORS(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  response.set("Access-Control-Allow-Origin", "*");
  response.set("Access-Control-Allow-Methods", "GET, POST, OPTIONS, DELETE, PATCH, PUT");
  response.set("Access-Control-Allow-Headers", "Content-Type");

  if (request.getMethod() == Poco::Net::HTTPRequest::HTTP_OPTIONS) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_OK);
    response.send();
    return true;
  }
  return false;
}

bool ns_Server::RequestHandler::SendFile(std::filesystem::path const& filename,
    Poco::Net::HTTPServerResponse& response, std::ostream*& responseStream) {
  responseStream = nullptr;

  static std::unordered_map<std::string, std::pair<std::string, std::ios_base::openmode>> 
      mimeType {
          {".txt", {"text/text", std::ios_base::in}},
          {".html", {"text/html", std::ios_base::in}}, 
          {".css", {"text/css", std::ios_base::in}},
          {".json", {"application/json; charset=utf-8", std::ios_base::in}},
          {".js", {"text/javascript", std::ios_base::in}}, 
          {".jpg", {"image/jpeg", std::ios_base::binary}}, 
          {".jpeg", {"image/jpeg", std::ios_base::binary}}, 
          {".png", {"image/png", std::ios_base::binary}}, 
          {".svg", {"image/svg+xml", std::ios_base::in}}, 
      };
  std::string extension = filename.extension().string();

  std::string contentType = "application/octet-stream";
  std::ios_base::openmode openmode = std::ios_base::in;
  auto const& mimeTypeIT = mimeType.find(extension);
  if (mimeTypeIT != mimeType.end()) {
    contentType = mimeTypeIT->second.first;
    openmode = mimeTypeIT->second.second;
  }

  std::ifstream file(filename, openmode);
  if (!file.is_open()) {
    //detectHostileIP_.RecordFailedRequest(srcIP);
    //char cwd[4096] = {};
    //getcwd(cwd, 4096);
    ///LOGWARNING("[%s][%s] unable to access %s cwd: %s", GenerateHumanTS().c_str(), srcIP.c_str(), filename.c_str(), cwd);
    throw std::runtime_error("file open failed");
  }

  response.setContentType(contentType);
  response.setContentLength(std::filesystem::file_size(filename));
  responseStream = &response.send();
  Poco::StreamCopier::copyStream(file, *responseStream);
  responseStream->flush();
  return true;
}

void ns_Server::RequestHandlerError::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  response.setStatus(Poco::Net::HTTPResponse::HTTP_NOT_FOUND);
  response.setContentType("text/plain");
  response.send() << "404 - Path not found: " << request.getURI();
}


void ns_Server::RequestHandlerOptions::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  ManageCORS(request, response);
}

void ns_Server::RequestHandlerTaskNew::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  PartsHandler partsHandler;
  Poco::Net::HTMLForm form(request, request.stream(), partsHandler);
  std::unordered_multimap<std::string, ns_Server::PartsHandler::PartData> const& parts = 
      partsHandler.GetParts();

  std::ostream& out = response.send();
  try {
    std::string name = form.get("name", "");
    auto flow = parts.find("config");
    auto functions = parts.find("script");

    if ((flow == parts.end()) || (functions == parts.end())) {
      out << R"({"success": false, "error": "Missing config or script file."})";
      out.flush();
      return;
    }

    std::string user = form.get("user", "anonymous");
    std::string jobType = form.get("job_type", "unknown");

    std::unordered_map<std::string, std::vector<uint8_t>> files;
    auto range = parts.equal_range("files[]");
    for (auto it = range.first; it != range.second; ++it) {
      const auto& partData = it->second;
      files.emplace(partData.filename, std::move(partData.content));
    }

    std::unordered_map<std::string, std::string> args;
    for (auto& [fullkey, value] : form) {
      if ((fullkey.find("args[") != 0) || (fullkey.rfind("]") != (fullkey.size()-1))) {
        continue;
      }
      std::string key = fullkey.substr(5, fullkey.size() - 6);
      if (key.empty()) {
        throw std::runtime_error("Empty key in args[]");
      }
      auto success = args.emplace(key, value);
      if (!success.second) {
        throw std::runtime_error("args[] value duplicate key found");
      }
    }

    if (std::count_if(form.begin(), form.end(), [](auto const& f) { return f.first == "update_task"; }) > 1) {
      throw std::runtime_error("update_task given twice");
    }
    std::string const replaceInJSONTaskRoot = form.get("update_task", "{}");

    std::unordered_map<std::string, std::string> runtimeConfig;
    for (auto& [fullkey, value] : form) {
      if ((fullkey.find("runtime[") != 0) || (fullkey.rfind("]") != (fullkey.size()-1))) {
        continue;
      }
      // Field names are "runtime[RUNTIME_<key>]"
      // 16 = strlen("runtime[") + strlen("RUNTIME_");
      std::string key = fullkey.substr(16, fullkey.size() - 17);
      if (key.empty()) {
        throw std::runtime_error("Empty key in runtime[]");
      }
      auto success = runtimeConfig.emplace(key, value);
      if (!success.second) {
        throw std::runtime_error("runtime[] value duplicate key found");
      }
    }

    uint64_t taskID = apis_->scheduleAPI_.AddTask(name, flow->second.content, 
        functions->second.content, files, args, replaceInJSONTaskRoot, 
        runtimeConfig, user, jobType);

    out << R"({"success": true, "task_id": ")" << taskID << R"("})";
  } catch (const std::exception& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out.flush();
}

namespace {
// A submission that waits longer than this is already a bad experience; the light turns
// orange. The probe itself gives up after probeTimeoutMs__ and reports "busy".
constexpr uint32_t probeTimeoutMs__ = 2000;
constexpr uint64_t slowLockMs__ = 500;
};

void ns_Server::RequestHandlerHealth::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  // Unlike /api/tasks/running, which only reads the state file, this takes the schedule
  // lock: it is the lock a submission waits for, so it is what a status light must probe.
  uint64_t waitedMs = 0;
  bool const stopping = apis_->scheduleAPI_.IsStopping();
  bool const lockTaken = apis_->scheduleAPI_.ProbeLock(probeTimeoutMs__, waitedMs);

  struct ns_Server::HTTPStats stats;
  bool const haveStats = ns_Server::GetHTTPStats(stats);

  char const* state = "up";
  if (stopping) {
    state = "stopping";
  } else if (!lockTaken) {
    state = "busy";
  } else if (waitedMs >= slowLockMs__) {
    state = "slow";
  }

  std::ostream& out = response.send();
  out << R"({"success": true, "data": {"state": ")" << state
      << R"(", "stopping": )" << (stopping ? "true" : "false")
      << R"(, "lock_taken": )" << (lockTaken ? "true" : "false")
      << R"(, "lock_wait_ms": )" << waitedMs
      << R"(, "lock_timeout_ms": )" << probeTimeoutMs__;
  if (haveStats) {
    out << R"(, "http": {"threads": )" << stats.threads_
        << R"(, "threads_max": )" << stats.threadsMax_
        << R"(, "queued": )" << stats.queued_
        << R"(, "connections": )" << stats.connections_
        << R"(, "connections_max": )" << stats.connectionsMax_
        << R"(, "refused": )" << stats.refused_
        << R"(, "total": )" << stats.total_
        << "}";
  }
  out << "}}";
  out.flush();
}

void ns_Server::RequestHandlerTasksRunning::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  std::ostream& out = response.send();
  try {
    std::ifstream ifs(apis_->scheduleAPI_.TaskManagerStateFile());
    if (!ifs.is_open()) {
      throw std::runtime_error("Server can't read schedule status");
    }
    std::stringstream buffer;
    buffer << ifs.rdbuf();
    out << R"({"success": true, "data": )" << buffer.str() << "}";
  } catch(std::runtime_error const& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out.flush();
}

void ns_Server::RequestHandlerTaskOutputs::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  response.setContentType("application/json; charset=utf-8");
  response.setChunkedTransferEncoding(true);

  std::ostream* out = nullptr;
  try {
    std::string const& taskid = std::get<0>(args_);
    uint64_t stepuuid = std::stoull(std::get<1>(args_));
    std::string const& stepid = std::get<2>(args_);
    std::string const& type = std::get<3>(args_);
    ssize_t readsize = std::stoll(std::get<4>(args_));
    ssize_t readoffset = std::stoll(std::get<5>(args_));

    if ((type.empty()) || (taskid.empty()) || (stepid.empty())) {
      throw std::runtime_error("Missing required parameter(s)");
    }

    struct FileExtractedText data;
    data.requestReadOffset = readoffset;
    data.requestReadSize = readsize;
    apis_->scheduleAPI_.GetOutput(type, taskid, stepuuid, stepid, data);
    if ((data.state != FileReadState::Ok) && (data.state != FileReadState::EndOfFile)) {
      throw std::runtime_error("Server can't read requested output");
    } else if (data.partialFile) {
      response.set("Cache-Control", "no-store, no-cache, must-revalidate");
      response.set("Pragma", "no-cache");
    }

    std::ostringstream oss;
    Poco::Base64Encoder encoder(oss);
    encoder.rdbuf()->setLineLength(0);
    encoder << data.buffer;
    encoder.close();

    out = &(response.send());

    *out << R"({"success": true, "data": ")" << oss.str() << R"(", "partial": )" << data.partialFile << 
        R"(, "size": )" << data.buffer.size() << R"(, "filesize": )" << data.filesize << 
        R"(, "state": )" << (int)(data.state) << R"(, "support_seek": )" << data.supportSeek << 
        R"(, "start_offset": )" << data.startOffset << R"(, "file_start_offset": )" << data.fileStartOffset << 
        R"(, "live": )" << data.live << "}";
  } catch(std::exception const& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    if (out == nullptr) {
      out = &(response.send());
    }
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out->flush();
}

void ns_Server::RequestHandlerTaskCancelOrDelete::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  std::ostream* out = nullptr;
  try {
    uint64_t taskID = std::stoull(std::get<0>(args_));

    Poco::Net::HTMLForm form;
    form.read(request.stream());
    std::string source = form.get("source", "rest api request");

    if (!apis_->scheduleAPI_.CancelOrDeleteTask(taskID, source)) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
      throw std::runtime_error("task cancel/delete failed");
    }
    out = &(response.send());
    *out << R"({"success": true})";
  } catch(std::exception const& e) {
    out = &(response.send());
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out->flush();
}

void ns_Server::RequestHandlerTaskCancelStep::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  std::ostream* out = nullptr;
  try {
    uint64_t taskID = std::stoull(std::get<0>(args_));
    uint64_t stepUUID = std::stoull(std::get<1>(args_));

    if (!apis_->scheduleAPI_.CancelStep(taskID, stepUUID)) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
      throw std::runtime_error("step cancel failed");
    }
    out = &(response.send());
    *out << R"({"success": true})";
  } catch(std::exception const& e) {
    out = &(response.send());
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out->flush();
}

// the folders of tasks that no longer exist (left by a stop), kept until a person removes them: their names and dates
void ns_Server::RequestHandlerRunsUnknown::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  std::ostream* out = nullptr;
  try {
    auto const unknown = apis_->scheduleAPI_.UnknownRunFolders();
    out = &(response.send());
    *out << R"({"success": true, "folders": [)";
    for (size_t i = 0; i < unknown.size(); ++i) {
      *out << (i ? ", " : "") << R"({"id": ")" << unknown[i].name_ << R"(", "modified": )" << unknown[i].modifiedMs_ << '}';
    }
    *out << "]}";
    out->flush();
  } catch(std::exception const& e) {
    if (out == nullptr) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
      out = &(response.send());
    }
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
    out->flush();
  }
}

// of those, the ones named in the form field ids (comma separated): removed in the background; their names. Without
// ids nothing is removed (a request must name what it removes).
void ns_Server::RequestHandlerRunsCleanup::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  std::ostream* out = nullptr;
  try {
    Poco::Net::HTMLForm form;
    form.read(request.stream());
    std::vector<std::string> names;
    std::stringstream ids(form.get("ids", ""));
    for (std::string id; std::getline(ids, id, ',');) {
      if (!id.empty()) {
        names.push_back(id);
      }
    }
    if (names.empty()) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_BAD_REQUEST);
      out = &(response.send());
      *out << R"J({"success": false, "error": "no ids: name the folders to remove (GET /api/runs/unknown lists them)"})J";
      out->flush();
      return;
    }
    auto removed = apis_->scheduleAPI_.CleanupRunFolders(names);
    out = &(response.send());
    *out << R"({"success": true, "removed": [)";
    for (size_t i = 0; i < removed.size(); ++i) {
      *out << (i ? ", " : "") << '"' << removed[i] << '"';
    }
    *out << "]}";
    out->flush();
  } catch(std::exception const& e) {
    if (out == nullptr) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
      out = &(response.send());
    }
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
    out->flush();
  }
}

void ns_Server::RequestHandlerExecutorMaxCores::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  std::ostream* out = nullptr;
  try {
    std::string error;
    if (!apis_->scheduleAPI_.ExecutorSetMaxCores(std::get<0>(args_), std::stoull(std::get<1>(args_)),
            std::stoull(std::get<2>(args_)), error)) {
      throw std::runtime_error(error);
    }
    out = &(response.send());
    *out << R"({"success": true})";
    out->flush();
  } catch(std::exception const& e) {
    if (out == nullptr) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_BAD_REQUEST);
      out = &(response.send());
    }
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
    out->flush();
  }
}

void ns_Server::RequestHandlerTaskUpdatePriority::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  std::string taskIDStr = std::get<0>(args_);
  std::string newPriorityStr = std::get<1>(args_);
  if (ManageCORS(request, response)) {
    return;
  }
  std::ostream* out = nullptr;
  Poco::Net::HTTPResponse::HTTPStatus status = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
  try {
    uint64_t taskID = std::stoull(taskIDStr);
    int64_t newPriority = std::stoll(newPriorityStr);

    if (!apis_->scheduleAPI_.TaskUpdatePriority(taskID, newPriority)) {
      status = Poco::Net::HTTPResponse::HTTP_BAD_REQUEST;
      throw std::runtime_error("update task priority failed");
    }

    out = &(response.send());
    *out << R"({"success": true})";
    out->flush();
  } catch(std::exception const& e) {
    if (out == nullptr) {
      response.setStatus(status);
      out = &(response.send());
    }
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
    out->flush();
  }
}

void ns_Server::RequestHandlerTaskUpdateArgs::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  std::string taskIDStr = std::get<0>(args_);
  if (ManageCORS(request, response)) {
    return;
  }
  std::ostream* out = nullptr;
  Poco::Net::HTTPResponse::HTTPStatus status = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
  try {
    Poco::Net::HTMLForm form;
    form.read(request.stream());
    std::unordered_map<std::string, std::string> newArgs;
    for (auto& [fullkey, value] : form) {
      if ((fullkey.find("args[") != 0) || (fullkey.rfind("]") != (fullkey.size()-1))) {
        continue;
      }
      std::string key = fullkey.substr(5, fullkey.size() - 6);
      if (key.empty()) {
        throw std::runtime_error("Empty key in args[]");
      }
      newArgs[key] = value;
    }

    uint64_t taskID = std::stoull(taskIDStr);
    if (!apis_->scheduleAPI_.TaskUpdateArgs(taskID, newArgs)) {
      status = Poco::Net::HTTPResponse::HTTP_BAD_REQUEST;
      throw std::runtime_error("update task args failed");
    }

    out = &(response.send());
    *out << R"({"success": true})";
    out->flush();
  } catch(std::exception const& e) {
    if (out == nullptr) {
      response.setStatus(status);
      out = &(response.send());
    }
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
    out->flush();
  }
}

void ns_Server::RequestHandlerTaskGetArtefacts::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  std::ostream* out = nullptr;
  Poco::Net::HTTPResponse::HTTPStatus status = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
  try {
    std::string taskID = std::get<0>(args_);
    std::string fileStateJSON;
    std::string fileArtefacts;
    if (!apis_->scheduleAPI_.GetTaskFinalData(taskID, fileStateJSON, fileArtefacts)) {
      status = Poco::Net::HTTPResponse::HTTP_BAD_REQUEST;
      throw std::runtime_error("task does not exist");
    }
    size_t extensionOffset = fileArtefacts.rfind(".");
    if (extensionOffset == std::string::npos) {
      throw std::runtime_error("task artefact filename invalid");
    }
    response.set("Content-Disposition", "attachment; filename=\"" + taskID + "-artefacts" + 
        fileArtefacts.substr(extensionOffset) + "\"");
    SendFile(fileArtefacts, response, out);
  } catch(std::runtime_error const& e) {
    if (out == nullptr) {
      response.setStatus(status);
      out = &(response.send());
    }
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
    out->flush();
  }
}

void ns_Server::RequestHandlerTaskGetState::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  std::ostream* out = nullptr;
  Poco::Net::HTTPResponse::HTTPStatus status = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
  try {
    bool final = std::get<0>(args_);
    std::string taskID = std::get<1>(args_);
    std::string fileStateJSON;
    std::string fileArtefacts;
    if (!apis_->scheduleAPI_.GetTaskData(taskID, fileStateJSON, fileArtefacts)) {
      status = Poco::Net::HTTPResponse::HTTP_BAD_REQUEST;
      throw std::runtime_error("task does not exist");
    }
    if (fileArtefacts.empty()) {
      if (final) {
        status = Poco::Net::HTTPResponse::HTTP_BAD_REQUEST;
        throw std::runtime_error("task does not exist");
      }
      response.setChunkedTransferEncoding(true);
      response.setContentType("application/json; charset=utf-8");
      response.set("Cache-Control", "no-store, no-cache, must-revalidate");
      response.set("Pragma", "no-cache");
      out = &(response.send());
      *out << R"({"task": )" << fileStateJSON << "}";
      out->flush();
    } else {
      response.set("Content-Disposition", "attachment; filename=\"" + taskID + ".json\"");
      SendFile(fileStateJSON, response, out);
    }
  } catch(std::runtime_error const& e) {
    if (out == nullptr) {
      response.setStatus(status);
      out = &(response.send());
    }
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
    out->flush();
  }
}

void ns_Server::RequestHandlerUsersList::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  std::ostream* out = nullptr;
  try {
    std::vector<std::string> users = apis_->usersAPI_.Users();
    out = &(response.send());
    *out << R"({"success": true, "data": [)";
    for (size_t i = 0; i < users.size(); ++i) {
      if (i > 0) {
        *out << ",";
      }
      *out << R"(")" << users[i] << R"(")";
    }
    *out << "]}";
  } catch(std::runtime_error const& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    out = &(response.send());
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out->flush();
}

void ns_Server::RequestHandlerUserJobsTypeList::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  std::ostream* out = nullptr;
  std::string user = std::get<0>(args_);
  try {
    std::vector<std::string> jobsType;
    if (!apis_->usersAPI_.UserJobTypes(user, jobsType)) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
      throw std::runtime_error("get user job's type failed");
    }
    out = &(response.send());
    *out << R"({"success": true, "data": [)";
    for (size_t i = 0; i < jobsType.size(); ++i) {
      if (i > 0) {
        *out << ",";
      }
      *out << R"(")" << jobsType[i] << R"(")";
    }
    *out << "]}";
  } catch(std::runtime_error const& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    out = &(response.send());
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out->flush();
}

void ns_Server::RequestHandlerUserTasksList::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  std::ostream* out = nullptr;
  std::string user = std::get<0>(args_);
  std::string jobType = std::get<1>(args_);
  try {
    rapidjson::Document doc(rapidjson::kObjectType);
    auto& allocator = doc.GetAllocator();
    rapidjson::Value data(rapidjson::kArrayType);
    if (!apis_->usersAPI_.UserTasks(user, jobType, data, allocator)) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
      throw std::runtime_error("getting user task's list failed");
    }
    doc.AddMember("success", true, allocator);
    doc.AddMember("data", data, allocator);
    out = &(response.send());
    rapidjson::StringBuffer sb;
    rapidjson::Writer<rapidjson::StringBuffer> writer(sb);
    doc.Accept(writer);
    *out << sb.GetString();
  } catch(std::runtime_error const& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    out = &(response.send());
    *out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out->flush();
}

void ns_Server::RequestHandlerCachePut::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  std::ostream& out = response.send();
  try {
    std::istream& stream = request.stream();
    std::string jsonBody;
    std::getline(stream, jsonBody, '\0');

    rapidjson::Document doc;
    doc.Parse(jsonBody.c_str());
    if (doc.HasParseError()) {
      throw std::runtime_error("Invalid JSON format");
    }

    std::string const& id = std::get<0>(args_);
    std::string srcPath = GetOrDefault<std::string>(doc, "path", "");
    bool computeMD5 = GetOrDefault<bool>(doc, "computeMD5", false);
    bool force = GetOrDefault<bool>(doc, "force", false);

    if (id.empty() || srcPath.empty()) {
      throw std::runtime_error("Missing required parameters id and/or path");
    }

    bool result = apis_->cacheAPI_.Put(srcPath, id, force, computeMD5);
    out << R"({"success": )"<< (result ? "true" : "false") << R"(})";
  } catch (const std::exception& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out.flush();
}

void ns_Server::RequestHandlerCacheGet::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  response.setChunkedTransferEncoding(true);
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");

  std::string const& id = std::get<0>(args_);

  std::ostream& out = response.send();
  try {
    if (id.empty()) {
      out << R"({"success": false, "error": "Missing required parameters id."})";
      out.flush();
      return;
    }

    std::filesystem::path path;
    std::string state = apis_->cacheAPI_.Get(id, path);

    out << R"({"success": true, "state": ")" + state + R"(", "path": ")" + path.string() + R"(" })";
  } catch (const std::exception& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    out << R"({"success": false, "error": ")" << e.what() << R"("})";
  }
  out.flush();
}

void ns_Server::RequestHandlerFiles::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }

  std::string const& prefix = std::get<0>(args_);

  std::ostream* out = nullptr;
  try {
    Poco::URI uri(request.getURI());
    std::string path = uri.getPath();
    path = path.substr(prefix.size());

    if (path.compare("/") == 0) {
      path = "index.html";
    } else if (path[0] == '/') {
      path = path.substr(1);
    }

    std::filesystem::path filename = config_->html_ / path;
    try {
      filename = std::filesystem::canonical(filename);
    } catch(...) {
      //detectHostileIP_.SetHostileIP(srcIP);
      response.setStatusAndReason(Poco::Net::HTTPResponse::HTTP_NOT_FOUND);
      response.send();
      return;
    }

    std::filesystem::path rootPath = config_->html_;
    std::error_code ec;
    std::string relativePath = std::filesystem::relative(filename, rootPath, ec).string();
    if (ec || (relativePath.find("..") == 0)) {
      //detectHostileIP_.SetHostileIP(srcIP);
      response.setStatusAndReason(Poco::Net::HTTPResponse::HTTP_BAD_REQUEST);
      response.send();
      return;
    }

    if (NotModifiedSince(request, response, filename)) {
      return;
    }
    SendFile(filename, response, out);
  } catch (const std::exception& e) {
    LOGW << "File server error: " << e.what() << Log::Flags::End;
    if (out != nullptr) {
      out->flush();
    } else if (!response.sent()) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
      response.send();
    }
  }
}

// ── Saved benchmarks (api/benchmarks_api.hxx) ──────────────────────────────────

namespace {

// {"success": false, "error": "<why>"}, the reason escaped as a JSON string
std::string BenchmarkError(std::string const& why) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.StartObject();
  writer.Key("success");
  writer.Bool(false);
  writer.Key("error");
  writer.String(why.c_str());
  writer.EndObject();
  return buffer.GetString();
}

void BenchmarkHeaders(Poco::Net::HTTPServerResponse& response) {
  response.setContentType("application/json; charset=utf-8");
  response.set("Cache-Control", "no-store, no-cache, must-revalidate");
  response.set("Pragma", "no-cache");
}

}

void ns_Server::RequestHandlerBenchmarksList::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  BenchmarkHeaders(response);
  try {
    std::string const list = apis_->benchmarksAPI_.List(std::get<0>(args_));
    response.send() << R"({"success": true, "data": )" << list << "}";
  } catch (std::exception const& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    response.send() << BenchmarkError(e.what());
  }
}

void ns_Server::RequestHandlerBenchmarkSave::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  BenchmarkHeaders(response);
  try {
    // the definition, read up to one byte over the limit (the store refuses it then)
    std::string body;
    std::istream& stream = request.stream();
    char buffer[8192];
    while (body.size() <= ns_API::BenchmarksAPI::kMaxDefinitionSize && (stream.read(buffer, sizeof buffer) || stream.gcount() > 0)) {
      body.append(buffer, static_cast<std::size_t>(stream.gcount()));
    }
    std::string error;
    if (!apis_->benchmarksAPI_.Save(std::get<0>(args_), std::get<1>(args_), body, error)) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_BAD_REQUEST);
      response.send() << BenchmarkError(error);
      return;
    }
    response.send() << R"({"success": true})";
  } catch (std::exception const& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    response.send() << BenchmarkError(e.what());
  }
}

void ns_Server::RequestHandlerBenchmarkDelete::handleRequest(Poco::Net::HTTPServerRequest& request,
    Poco::Net::HTTPServerResponse& response) {
  if (ManageCORS(request, response)) {
    return;
  }
  BenchmarkHeaders(response);
  try {
    if (!apis_->benchmarksAPI_.Delete(std::get<0>(args_), std::get<1>(args_))) {
      response.setStatus(Poco::Net::HTTPResponse::HTTP_NOT_FOUND);
      response.send() << BenchmarkError("no saved benchmark " + std::get<1>(args_) + " for " + std::get<0>(args_));
      return;
    }
    response.send() << R"({"success": true})";
  } catch (std::exception const& e) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
    response.send() << BenchmarkError(e.what());
  }
}
