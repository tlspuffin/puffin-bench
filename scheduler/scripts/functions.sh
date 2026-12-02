#!/bin/bash

declare -A THEJOB_GLBPARMS=()
declare -A THEJOB_GLBPARMS_KEYS=()
declare THEJOB_GLBPARMS_MODIFIED=

THEJOB_UTILS_PATH="$( realpath "${BASH_SOURCE[0]}" )"

QueryCache() {
  local quiet=0
  while [[ "$1" == -* ]]; do
    case "$1" in
      -q) quiet=1; shift ;;
      *) break ;;
    esac
  done

  local cache_id="$1"
  local timeout="${2:-0}"
  local server_url="http://localhost:${THEJOB_SERVER_PORT}/api/cache"
  local delay=1
  if [ -z "$cache_id" ]; then
    #echo "Usage: $0 <cache_id> [timeout_seconds]"
    echo "Missing requiered parmeter cache id"
    return 1
  fi

  [[ "$quiet" -eq 0 ]] && echo "Waiting file '$cache_id' to be ready in cache..."

  START_TIME=$(date +%s)

  while true; do
    local response=$(curl -s -X GET "$server_url/$cache_id")

    local success=$(echo "$response" | jq -r '.success')
    local error=$(echo "$response" | jq -r '.error')
    local state=$(echo "$response" | jq -r '.state')
    local path_val=$(echo "$response" | jq -r '.path // empty')

    [[ "$quiet" -eq 0 ]] && echo "Got: success=$success, state=$state, error='$error', path=$path_val"

    if [[ "$state" == "Ok" ]]; then
      [[ "$quiet" -eq 0 ]] && echo "File ready: $path_val" || echo ${path_val}
      break
    elif [[ "$state" == "Locked" ]]; then
      [[ "$quiet" -eq 0 ]] && echo "File locked, new try in $delay s..."
    elif [[ "$state" == "Not Available" ]]; then
      [[ "$quiet" -eq 0 ]] && echo "File unavailable (Not Available). Aborting."
      return 2
    else
      [[ "$quiet" -eq 0 ]] && echo "Unknown state or invalid response. Raw response: $response"
      return 3
    fi

    if [[ "$timeout" -gt 0 ]]; then
      NOW=$(date +%s)
      ELAPSED=$((NOW - START_TIME))
      if [[ "$ELAPSED" -ge "$timeout" ]]; then
        [[ "$quiet" -eq 0 ]] && echo "Timeout reached after $ELAPSED seconds. Aborting."
        return 4
      fi
    fi

    sleep "$delay"
  done

  return 0
}

SetCache() {
  local cache_id="$1"
  [ -z "${cache_id}" ] && return 64;
  shift
  local file="$1"
  [ ! -r "${file}" ] && return 64;
  shift
  curl -s -X PUT "http://localhost:${THEJOB_SERVER_PORT}/api/cache/${cache_id}" -H "Content-Type: application/json" --data-binary "{\"path\": \"${file}\"}"
  return $?
}

AddGlobalParam() {
  local key="$1"
  local value="$2"
  THEJOB_GLBPARMS[$key]="$key=$value"
  THEJOB_GLBPARMS_KEYS[$key]=$key
  THEJOB_GLBPARMS_MODIFIED='true';
}

SaveGlobalParam() {
  local file="$1"
  local key
  local tmpfile="${file}.sh.tmp"
  : > "${tmpfile}" || return 1;
  for key in "${!THEJOB_GLBPARMS[@]}"; do
    printf '%s\n' "${THEJOB_GLBPARMS[$key]}" >> "${tmpfile}" || {
      rm -f "${tmpfile}";
      return 1;
    }
  done
  mv "${tmpfile}" "${file}" || {
      rm -f "${tmpfile}";
      return 1;
    }
  return 0;
}

LoadGlobalParam() {
  local file="$1"
  local key
  local value
  THEJOB_GLBPARMS=()
  THEJOB_GLBPARMS_KEYS=()
  [[ -r "$file" ]] || return
  while IFS= read -r line || [[ -n "$line" ]]; do
    key="${line%%=*}"
    value="${line#*=}"
    declare -g "$key=$value"
    THEJOB_GLBPARMS_KEYS[$key]=$key
    THEJOB_GLBPARMS["$key"]=$line
  done < "$file"
}

CreateArtefact() {
  local path=$( realpath "$1" )
  local name="$2"
  shift 2

  local jq_expr='{"path": $path, "name": $name}'
  local jq_args=(--arg path "$path" --arg name "$name")

  if [ "$#" -gt 0 ]; then
    jq_expr+=' | .metadata = {}'
    for pair in "$@"; do
      key="${pair%%:*}"
      value="${pair#*:}"
      if [[ "$value" =~ ^[0-9]+$ ]]; then
        jq_expr+=" | .metadata[\"$key\"] = \$meta_${key}"
        jq_args+=(--argjson "meta_${key}" "$value")
      elif [[ "$value" =~ ^(true|false|null)$ ]]; then
        jq_expr+=" | .metadata[\"$key\"] = \$meta_${key}"
        jq_args+=(--argjson "meta_${key}" "$value")
      else
        jq_expr+=" | .metadata[\"$key\"] = \$meta_${key}"
        jq_args+=(--arg "meta_${key}" "$value")
      fi
    done
  fi

  jq -c -n "${jq_args[@]}" "$jq_expr" >> "${THEJOB_ARTEFACTS_FILE}"
}

CancelTask() {
  local reason="${1:-cancelled by step}"
  echo "CancelTask: ${reason}"
  echo "CancelTask: ${reason}" >&2
  local response
  response=$(curl -s -X DELETE --data-urlencode "source=step ${THEJOB_STEP_ID}: ${reason}" \
      "http://localhost:${THEJOB_SERVER_PORT}/api/task/${THEJOB_TASK_ID}") || {
    echo "CancelTask: unable to reach scheduler" >&2
    return 1
  }
  echo "${response}" | grep -q '"success": *true' || {
    echo "CancelTask: scheduler refused: ${response}" >&2
    return 1
  }
  return 0
}

EndDirectChild() {
  local pid=$1;
  local parent=${2:-$$};
  if [ -z "${pid}" ]; then
    echo "EndDirectChild require a pid as parameter"
    echo "EndDirectChild require a pid as parameter" >&2
    return 1;
  fi
  if ! kill -0 ${pid} 2>/dev/null; then
    echo "EndDirectChild: ${pid} is not running"
    echo "EndDirectChild: ${pid} is not running" >&2
    return 1;
  fi
  local ppid=$( ps -o ppid= -p ${pid} 2>/dev/null | tr -d ' ' )
  if [ "${ppid}" != "${parent}" ]; then
    echo "EndDirectChild: running ${pid} is not a direct child of ${parent}"
    echo "EndDirectChild: running ${pid} is not a direct child of ${parent}" >&2
    return 1;
  fi
  local sleepTime=0.5
  local maxAttempt=8
  for sig in TERM KILL; do
    kill -${sig} ${pid} 2>/dev/null
    local attempt=0
    while (( $attempt < $maxAttempt )); do
      sleep ${sleepTime}
      if ! kill -0 ${pid} 2>/dev/null; then
        wait ${pid} 2>/dev/null
        echo "$?"
        echo "Killed ${pid}" >&2
        return 0;
      fi
      attempt=$(( $attempt + 1))
    done
  done
  echo "EndDirectChild: Failed to kill process ${pid} after all attempts"
  echo "EndDirectChild: Failed to kill process ${pid} after all attempts" >&2
  return 1;
}

# StartCommandsTrace: every command of the step in logs/commands.<step>.txt, next to its stdout and stderr (archived
# with them; the COMMANDS tab of its logs): first the variables of the step's shell (its environment and the settings
# of its job), then each command run by this shell, its subshells and its monitor (bash xtrace, on a file descriptor
# of its own: what a command prints or a command substitution captures is unchanged), with its time, its function
# and line, one + per nested level, and the assignments that set variables. Programs started by those commands do
# not trace their own commands (a nix-shell would add ~22,000 lines of its own setup per call): their command lines,
# with the commands given to them, are in the trace. The values of variables named like a secret are hidden.
StartCommandsTrace() {
  [ -n "${THEJOB_TRACE_FD}" ] && return 0
  [[ "${THEJOB_STDOUT_PATH}" == */stdout.* ]] || return 0
  local file="${THEJOB_STDOUT_PATH%/*}/commands.${THEJOB_STDOUT_PATH##*/stdout.}"
  exec {THEJOB_TRACE_FD}>> "${file}" || { THEJOB_TRACE_FD=''; return 0; }
  {
    echo "# $( date '+%F %T %z' ) the variables of the step (its environment and the settings of its job)"
    ( set -o posix; set ) | sed -E 's/^([A-Za-z0-9_]*(TOKEN|SECRET|PASSW|CREDENTIAL|PRIVATE|API_?KEY)[A-Za-z0-9_]*)=.*/\1=<hidden>/I'
    echo "# commands: + <time> <function>:<line> <command>, one + per nested level"
  } >&${THEJOB_TRACE_FD}
  THEJOB_TRACE_PS4='+ ${EPOCHREALTIME} ${FUNCNAME[0]:-main}:${LINENO} '
  BASH_XTRACEFD=${THEJOB_TRACE_FD}
  PS4="${THEJOB_TRACE_PS4}"
  set -x
}

# the start of the command of a bash started by the step (its monitor): the same trace (StartCommandsTrace)
TraceInChildBash() {
  [ -n "${THEJOB_TRACE_FD}" ] && printf 'BASH_XTRACEFD=%s; PS4=%q; set -x; ' "${THEJOB_TRACE_FD}" "${THEJOB_TRACE_PS4}"
}

StartMonitor() {
  if [ -z "${THEJOB_MONITOR_PARAMETERS_PATH}" ]; then
    echo "No monitor entry point for this step" >&2
    return 0
  fi
  if [ ! -z "${THEJOB_MONITOR_PID}" ]; then
    echo "Monitor already running, pid: ${THEJOB_MONITOR_PID}" >&2
    return 0
  fi
  THEJOB_MONITOR_LAST_CALL=( "$@" )
  local monitor_entry monitor_interval_s monitor_timeout_s monitor_delay_s monitor_output
  read -r monitor_entry monitor_interval_s monitor_timeout_s monitor_delay_s monitor_output <<< "${THEJOB_MONITOR_PARAMETERS_PATH}"
  {
    monitor_output_tmp="${monitor_output}.tmp.${BASHPID}"
    sleep ${monitor_delay_s}
    while true ; do
      if [ -z "${monitor_timeout_s}" ]; then
        ${monitor_entry} "${monitor_output_tmp}" $@
      else
        timeout ${monitor_timeout_s} /bin/bash -c "$( TraceInChildBash )THEJOB_SH_CONFIG_FILE=\"${THEJOB_SH_CONFIG_FILE}\"; source \"${THEJOB_UTILS_PATH}\"; source \"${THEJOB_FUNCTIONS_PATH}\"; ${monitor_entry} \"${monitor_output_tmp}\" \$@" -- $@;
        case $? in
          124)
            echo "monitor has timeouted" >> "${monitor_output_tmp}"
            ;;
          125)
            echo "timeout internal fail" >> "${monitor_output_tmp}"
            ;;
          *)
            ;;
        esac
      fi
      mv "${monitor_output_tmp}" "${monitor_output}"
      sleep ${monitor_interval_s}
    done
  }&
  THEJOB_MONITOR_PID=$!
}

StopMonitor() {
  if [ ! -z "${THEJOB_MONITOR_PID}" ]; then
    EndDirectChild ${THEJOB_MONITOR_PID}
  fi
  if [ -z "${THEJOB_MONITOR_PARAMETERS_PATH}" ]; then
    return 0
  fi
  if [ ${#THEJOB_MONITOR_LAST_CALL[@]} -eq 0 ]; then
    THEJOB_MONITOR_LAST_CALL=()
  fi
  local monitor_entry monitor_interval_s monitor_timeout_s monitor_delay_s monitor_output
  read -r monitor_entry monitor_interval_s monitor_timeout_s monitor_delay_s monitor_output <<< "${THEJOB_MONITOR_PARAMETERS_PATH}"
  monitor_output_tmp="${monitor_output}.tmp.${THEJOB_MONITOR_PID}"
  if [ -z "${monitor_timeout_s}" ]; then
    ${monitor_entry} "${monitor_output_tmp}" "${THEJOB_MONITOR_LAST_CALL[@]}"
  else
    timeout ${monitor_timeout_s} /bin/bash -c "$( TraceInChildBash )THEJOB_SH_CONFIG_FILE=\"${THEJOB_SH_CONFIG_FILE}\"; source \"${THEJOB_UTILS_PATH}\"; source \"${THEJOB_FUNCTIONS_PATH}\"; ${monitor_entry} \"${monitor_output_tmp}\" \$@" -- "${THEJOB_MONITOR_LAST_CALL[@]}";
    case $? in
      124)
        echo "monitor has timeouted" >> "${monitor_output_tmp}"
        ;;
      125)
        echo "timeout internal fail" >> "${monitor_output_tmp}"
        ;;
      *)
        ;;
    esac
  fi
  mv "${monitor_output_tmp}" "${monitor_output}"
}

Flag() {
  if [ -z "${1+x}" ]; then
    echo "Flag require a string as parameter"
    echo "Flag require a string as parameter" >&2
    return 1;
  fi
  local msg="$1";
  local filetmpname="${THEJOB_FLAG_FILE}.${THEJOB_STEP_NUMID}.${THEJOB_STEP_RANK_ID}.${THEJOB_STEP_ATTEMPT_ID}"
  echo "${msg}" > "${filetmpname}"
  mv "${filetmpname}" "${THEJOB_FLAG_FILE}"
}

SetupEnv() {
  THEJOB_SH_CONFIG_DATA=$( cat "${THEJOB_SH_CONFIG_FILE}" )
  eval ${THEJOB_SH_CONFIG_DATA}

  if [ -r "${THEJOB_ENV_PATH}" ]; then
    LoadGlobalParam "${THEJOB_ENV_PATH}"
  fi

  if [ -r "${THEJOB_PARAMETERS_PATH}" ]; then
    THEJOB_RUNPARMS=$( cat "${THEJOB_PARAMETERS_PATH}" )
    # the step's arguments: <name>='<value>' each, written by the executor (utils/shell.hxx); quoted, so a value is kept as is
    eval "${THEJOB_RUNPARMS}"
  fi

  if [ ! -z "${THEJOB_MONITOR_PARAMETERS_PATH}" ]; then
    THEJOB_MONITOR_ENTRY="${THEJOB_MONITOR_PARAMETERS_PATH%% *}"
  fi
}

AbortFail() {
  echo "$@"
  "$@" || ( echo "Fail: $*"; false )
}


SetupEnv
