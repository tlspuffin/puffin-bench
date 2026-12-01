#include "cpuset.hxx"

#include <fstream>
#include <cstring>
#include <thread>
#include <algorithm>
#include <chrono>
#include <unistd.h>
#include <errno.h>

std::vector<uint64_t> ns_System::CpusNoStepHolds(std::vector<bool> const& coresFree, std::vector<bool> const& coresOfExecutor) {
  std::vector<uint64_t> cpus;
  for (size_t i = 0; i < coresFree.size(); ++i) {
    if (coresFree[i] || (i >= coresOfExecutor.size()) || !coresOfExecutor[i]) {
      cpus.push_back(i);
    }
  }
  return cpus;
}

std::string ns_System::CpuList(std::vector<uint64_t> const& cpus) {
  std::string list;
  for (uint64_t cpu : cpus) {
    list += (list.empty() ? "" : ",") + std::to_string(cpu);
  }
  return list;
}

bool ns_System::WriteCgroupCpus(std::filesystem::path const& cgroup, std::string const& cpus) {
  std::error_code ec;
  if (cgroup.empty() || !std::filesystem::exists(cgroup / "cpuset.cpus", ec)) {
    return false;
  }
  std::ofstream ofs(cgroup / "cpuset.cpus");
  ofs << cpus;
  ofs.close();
  return !ofs.fail();
}

static std::vector<std::filesystem::path> CgroupsDeepestFirst(std::filesystem::path const& cgroup) {
  std::vector<std::filesystem::path> cgroups { cgroup };
  std::error_code ec;
  for (std::filesystem::recursive_directory_iterator it(cgroup, ec); 
      ((!ec) && (it != std::filesystem::recursive_directory_iterator())); it.increment(ec)) {
    std::error_code ecEntry;
    if (it->is_directory(ecEntry)) {
      cgroups.push_back(it->path());
    }
  }
  std::reverse(cgroups.begin(), cgroups.end());
  return cgroups;
}

bool ns_System::RemoveCgroupTree(std::filesystem::path const& cgroup, std::string& error) {
  std::error_code ec;
  if (!std::filesystem::exists(cgroup, ec)) {
    return true;
  }
  std::ofstream ofs(cgroup / "cgroup.kill");
  if (ofs.is_open()) {
    ofs << 1;
  }
  ofs.close();

  std::vector<std::filesystem::path> cgroups = CgroupsDeepestFirst(cgroup);
  for (std::filesystem::path const& one : cgroups) {
    int rc = ::rmdir(one.c_str());
    // the killed processes take a moment to leave
    for (int attempt = 0; (rc != 0) && (errno == EBUSY) && (attempt < 20); ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      rc = ::rmdir(one.c_str());
    }
    if ((rc != 0) && (errno != ENOENT)) {
      error = one.string() + ": " + std::strerror(errno);
      return false;
    }
  }
  return true;
}
