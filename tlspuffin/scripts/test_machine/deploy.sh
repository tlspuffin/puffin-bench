#!/bin/bash
#
# Build puffin-bench from the checkout containing this script and install it into PB_BIN and PB_DATA.
# Runs WITHOUT root, as the user given to setup_root.sh (same directory), which must have been
# run once before, with the same variables (system packages, Nix, systemd units and timers, folders owned by this user).
#
# Usage: bash deploy.sh
#   PB_ROOT   install root                      (default /srv/puffin-bench)
#   PB_BIN    the binaries and their configs    (default <PB_ROOT>/bin: the installer's --binpath)
#   PB_DATA   the data                          (default <PB_ROOT>/data: the installer's --datapath)
#   PB_CORES  cores the scheduler's tasks may use at once (default: 80 % of the cores; core 0 is never used, and the
#             cores not in use stay available to the users' sessions)
#
# The services must be stopped while their binaries are replaced:
#   sudo systemctl stop puffin-bench.target     # updates only
#   bash deploy.sh
#   sudo systemctl start puffin-bench.target
# Re-running it rebuilds and re-installs the binaries and extracted files; generated configs are kept.

set -euo pipefail

PB_ROOT="${PB_ROOT:-/srv/puffin-bench}"
PB_BIN="${PB_BIN:-${PB_ROOT}/bin}"
PB_DATA="${PB_DATA:-${PB_ROOT}/data}"
PB_CORES="${PB_CORES:-$(( $(nproc) * 80 / 100 ))}"
SRC="$( cd "$( dirname "$( realpath "${BASH_SOURCE[0]}" )" )/../../.." && pwd )"
SERVICES=( scheduler git_restapi publisher vis_comparator )

Step() { echo -e "\n==== $*"; }
Fail() { echo "ERROR: $*" >&2; exit 1; }

[ "$( id -u )" -ne 0 ] || Fail "do not run as root; run it as the user given to setup_root.sh"
[ -f "${SRC}/CMakeLists.txt" ] && [ -d "${SRC}/tlspuffin" ] || Fail "not a puffin-bench checkout: ${SRC}"
(( PB_CORES > 0 )) || Fail "PB_CORES must be > 0"
for tool in cmake git readelf ldd jq zip xxd flock setarch; do
  command -v "${tool}" > /dev/null || Fail "${tool} missing: run setup_root.sh first"
done
command -v nix-shell > /dev/null || [ -x /nix/var/nix/profiles/default/bin/nix-shell ] ||
    Fail "Nix missing: run setup_root.sh first"
[ -w "${PB_BIN}" ] && [ -w "${PB_DATA}" ] || Fail "${PB_BIN} or ${PB_DATA} not writable by $( id -un ): run setup_root.sh first"
[ -f /etc/systemd/system/puffin-bench.target ] || Fail "systemd units missing: run setup_root.sh first"
# vm.mmap_rnd_bits is only readable by root: check the setting written by setup_root.sh
[ -f /etc/sysctl.d/60-puffin-bench-asan.conf ] ||
    echo "WARNING: vm.mmap_rnd_bits not limited to 28 (re-run setup_root.sh): ASAN runs of older commits may crash at random" >&2
for s in "${SERVICES[@]}"; do
  # also while it stops ("deactivating": the scheduler ends its tasks first, systemd kills it after 90 s)
  state="$( systemctl is-active "puffin-${s}.service" 2> /dev/null || true )"
  case "${state}" in
    inactive|failed|unknown|'') ;;
    *) Fail "puffin-${s} is ${state}: sudo systemctl stop puffin-bench.target, wait until it is inactive, then re-run" ;;
  esac
  # a copy started by hand
  if pgrep -f "^${PB_BIN}/${s}( |$)|^\./${s}( |$)" > /dev/null; then
    Fail "a ${s} process still runs: $( pgrep -a -f "^${PB_BIN}/${s}( |$)|^\./${s}( |$)" | head -3 | tr '\n' ' ')"
  fi
done

# The run folders left by tasks (the scheduler does not restore its tasks after a stop, and keeps their folders: one
# may hold the only copy of a run that was not archived). Nothing is removed unless the person deploying says so here;
# without a terminal, or on any answer but "delete", they are kept (the Board's disk window lists them later).
RUNS="$( jq -r '.schedule.runPath // empty' "${PB_BIN}/config.json" 2> /dev/null || true )"
RUNS="${RUNS:-${PB_DATA}/runs}"
mapfile -t LEFT < <( find "${RUNS}" -mindepth 1 -maxdepth 1 -type d -regextype posix-extended -regex '.*/[0-9]{1,18}' 2> /dev/null | sort )
if (( ${#LEFT[@]} )); then
  Step "${#LEFT[@]} run folder(s) of tasks the scheduler no longer holds, in ${RUNS}"
  for d in "${LEFT[@]}"; do
    id="${d##*/}"
    printf '  %s  task of %s UTC, last change %s, %s\n' "${id}" "$( date -u -d "@$(( 10#${id} / 1000 ))" '+%F %R' 2> /dev/null || echo '?' )" \
        "$( date -u -r "${d}" '+%F %R' )" "$( du -sh "${d}" 2> /dev/null | cut -f1 )"
  done
  echo "  They are not archived: removing them loses their builds, logs and results. Kept unless you type: delete"
  answer=''
  [ -t 0 ] && read -r -p "  keep or delete? [keep] " answer
  if [ "${answer}" = 'delete' ]; then
    for d in "${LEFT[@]}"; do rm -rf --one-file-system -- "${d}"; echo "  removed ${d}"; done
  else
    echo "  kept"
  fi
fi

Step "Build puffin-bench from ${SRC} ($( git -C "${SRC}" rev-parse --abbrev-ref HEAD ) $( git -C "${SRC}" rev-parse --short HEAD ))"
cmake -S "${SRC}" -B "${SRC}/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "${SRC}/build" -j"$( nproc )"

Step "Install into ${PB_BIN} and ${PB_DATA} (${PB_CORES} cores)"
INSTALLER="$( find "${SRC}/build" -type f -name installer-static -perm -u+x | head -1 )"
[ -n "${INSTALLER}" ] || Fail "installer-static not found in ${SRC}/build"
FORCE=''
[ -x "${PB_BIN}/scheduler" ] && FORCE='--force-files'
"${INSTALLER}" --binpath "${PB_BIN}" --datapath "${PB_DATA}" \
    --nb-cores "${PB_CORES}" --username "$( id -un )" ${FORCE} < /dev/null
# the job scripts, generated again here so that they record the commit being deployed (CMake regenerates them only
# when their sources change; build.sh stamps PR_version.sh), over the copies the installer wrote
bash "${SRC}/tlspuffin/scripts/build.sh" > /dev/null &&
    cp "${SRC}/tlspuffin/scripts/PR_perf_full.sh" "${SRC}/tlspuffin/scripts/PR_vulnerabilities_full.sh" \
       "${SRC}/tlspuffin/data/html/jobsscripts/tlspuffin/vuln_targets.json" "${PB_DATA}/html/jobsscripts/tlspuffin/" ||
    Fail "the job scripts could not be generated"
# the scheduler places its tasks in the cgroup of its own unit
sed -i 's|"cgroupPath": "/sys/fs/cgroup/scheduler.service"|"cgroupPath": "/sys/fs/cgroup/puffin-scheduler.service"|' \
    "${PB_BIN}/config.json"

# version shown by the top bar of every page (the tlspuffin plugin of the board, custom/tlspuffin/bar.js)
jq -n --arg commit "$( git -C "${SRC}" rev-parse HEAD )" \
      --arg branch "$( git -C "${SRC}" rev-parse --abbrev-ref HEAD )" \
      --arg date "$( git -C "${SRC}" log -1 --format=%cs )" \
      --argjson dirty "$( [ -z "$( git -C "${SRC}" status --porcelain --untracked-files=no )" ] && echo false || echo true )" \
      --arg deployed "$( date -Iseconds )" \
      '{commit: $commit, branch: $branch, date: $date, dirty: $dirty, deployed: $deployed,
        repository: "https://github.com/tlspuffin/puffin-bench"}' \
    > "${PB_DATA}/html/board/custom/tlspuffin/version.json"

Step "Checks"
status=0
for s in "${SERVICES[@]}"; do
  [ -x "${PB_BIN}/${s}" ] && echo "OK      ${s} installed" || { echo "FAILED  ${s} missing"; status=1; }
done
grep -q 'COMPAT RULES START' "${PB_DATA}/html/jobsscripts/tlspuffin/PR_perf_full.sh" &&
    echo "OK      job scripts with compat rules" || { echo "FAILED  job scripts"; status=1; }
# the timers of the objectives tools (setup_root.sh): this checkout's tools, on this data
for t in live report; do
  unit="$( systemctl cat "puffin-objectives-${t}.service" 2> /dev/null || true )"
  if [ -z "${unit}" ]; then
    echo "FAILED  timer puffin-objectives-${t} missing: re-run setup_root.sh with the same PB_BIN / PB_DATA"; status=1
  elif ! grep -qxF "Environment=PB_DATA=${PB_DATA}" <<< "${unit}" || ! grep -qF "${SRC}/tlspuffin/scripts/tools/" <<< "${unit}"; then
    echo "FAILED  timer puffin-objectives-${t}: not on ${PB_DATA} with the tools of ${SRC}: re-run setup_root.sh"; status=1
  else
    echo "OK      timer puffin-objectives-${t}"
  fi
done

HOST="$( hostname -f 2> /dev/null || hostname )"
cat <<EOF

Installed. Start (or restart) the services:
  sudo systemctl start puffin-bench.target

Board (launch jobs):   http://${HOST}:10082/files/board/board.html
Results:               http://${HOST}:10083/files/tlspuffin
Comparisons:           http://${HOST}:10084/files/tlspuffin/index.html
(open ports 10081-10084 in the firewall if needed; git_restapi clones tlspuffin on first start)
Service logs:          journalctl -u puffin-scheduler (git_restapi, publisher, vis_comparator)
EOF
exit ${status}
