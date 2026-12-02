# Scheduler — Task and Step Lifecycle

## Overview

A **Task** is the top-level unit of work submitted by a client. It owns a directed acyclic graph (DAG)
of **Steps**, each of which maps to a single bash function executed by an executor (see
[executor.md](executor.md)). `Schedule::ScheduleLoop()` walks the DAG, dispatches steps whose
dependencies are satisfied, and archives the result once the last step of a task finishes.

Source of truth for this document: `src/scheduler/schedule/task.hxx/.cxx`,
`src/scheduler/schedule/step.hxx/.cxx`,
`src/scheduler/schedule/tasksmanager.hxx/.cxx`, `src/scheduler/schedule/schedule.cxx`.

---

## Task

### Identity and Paths

A Task is identified by a `uint64_t id_`. `TasksManager::CreateTask()` sets it to the current
submission timestamp in milliseconds, bumped forward if a previous task already claimed that
millisecond (`next_task_id_`, protected by `TasksManager::lock_`). Filesystem paths derived from
the ID:

```
run_root_path_  = <runPath>/<id>
logs_path_      = <run_root_path_>/logs
outputs_path_   = <run_root_path_>/output
artefacts_path_ = <run_root_path_>/artefacts
env_path_       = <run_root_path_>/.taskenv

files_path_     = <userPath>/<id>              (uploaded input files)
functions_path_ = <userPath>/<id>/<id>.sh       (uploaded step-function script)
tools_path_     = <toolsPath>                   (shared, not per-task)
monitors_path_  = <monitorsRootPath>            (shared, not per-task)
```

`run_root_path_`, `logs_path_`, `outputs_path_` and `artefacts_path_` are created lazily by
`Task::PrepareToRun()` → `CreateRunFolders()`, the first time a root step of the task actually
executes — not at task-creation time.

### Notable Fields

| Field | Type | Description |
|-------|------|-------------|
| `id_` | uint64_t | Millisecond timestamp at submission (monotonic, deduplicated) |
| `name_` | string | Human-readable label, template-expanded from `args_` + `task_id` |
| `user_`, `job_type_` | string | Ownership and categorisation |
| `executor_name_` | string | Which executor handles this task (`"default"` if unset) |
| `executor_` | `Executor*` | Resolved pointer to the executor instance |
| `executor_data_` | `ExecutorTaskData*` | Per-task executor state (e.g. cgroup path, `LocalTaskData`) |
| `root_steps_` | `list<Step*>` | Entry points (no dependencies) |
| `args_` | `unordered_map` | Global key/value parameters, merged with the JSON `args` block |
| `argsToUpdate_` | `unordered_map` | Pending args queued by `PATCH /api/task/<id>/args`, merged into `args_` by `Task::ApplyPendingArgs()` (guarded by `argsMutex_`) — see "Task Args" below |
| `default_smt_mode_` | `SMT::Mode` | The task's `smt_mode` (flow JSON or `update_task`), `UnSet` when absent |
| `state_` | `Task::State` | `Pending`, `Running`, `Done`, `Cancelled` |
| `publish_` | `Publish` | Result publication config (server, storage path, goal) |
| `publish_link_` | string | View URL built from `publish_.ViewLink()` after archival |
| `flag_` | string | JSON string set by `Flag()` in step scripts; read from `THEJOB_FLAG_FILE` by `Local::TaskFinalize()` |
| `request_cancel_`, `cancel_source_` | bool, string | Set by `Task::Cancel()`, polled by the schedule loop |
| `md5_` | `map<string,string>` | MD5 checksums of the uploaded functions script and input files |
| `priority_` | int64_t | Determines position in `Schedule::steps_` (higher runs first) |
| `metadata_index_lock_` | `std::mutex` | Serialises appends to `artefacts/metadata.json` across concurrent steps of the same task (taken in `Local::SaveArtefacts()`) |

### Lifecycle

```
TasksManager::CreateTask()
  - allocate id_, write uploaded functions/files to <userPath>/<id>/, compute MD5s
  - new Task(...) -> CreateStepsFromJson() builds the full Step DAG (all retry
    attempts pre-created, see "Retries" below)
  |
  v
Schedule::AddTask()
  - inserts task->root_steps_ into Schedule::steps_ (position ordered by priority_)
  - starts the ScheduleLoop thread if it was not already running
  |
  v
Schedule::ScheduleLoop()  [background thread]
  - Executor::FindRunnableSteps() selects ready steps that fit current resources
  - step->Execute() -> task_->Execute(step, uniqueStep = (step->next_ == step))
      - if uniqueStep: Task::ApplyPendingArgs() (apply any args queued via
        PATCH /api/task/<id>/args before this attempt starts, see "Task Args" below)
      - first time this task runs (state_ == Task::State::Pending): Task::PrepareToRun()
          -> Local::TaskPrepareToRun() (create per-task cgroup dir)
          -> Task::CreateRunFolders()  (run_root_path_, logs_path_, outputs_path_, artefacts_path_)
          -> Task::SaveGlobalParameters(args_, env_path_)  (seed THEJOB_ENV_PATH)
          -> state_ = Task::State::Running
      - executor_->Execute(*step)
  - each step goes through its own state machine (see below)
  |
  v
Step::TaskLastStep() true for the step that completes the task
  -> Task::FinalizeAndArchive(savePath)
       - a task that never left Pending ends only when cancelled before its first step ran: it is
         archived like any cancelled task, with empty artefacts/ and logs/ (it has no run folders nor
         global parameters, and Local::TaskFinalize() is skipped), so that the history keeps it
       - moves artefacts/ and logs/ into <exportPath|exportCanceledPath>/<id>/
       - writes <exportPath>/<id>.json (task snapshot)
       - Local::TaskFinalize() reads the per-task flag file into Task::flag_
       - Task::DeleteRunFolders() (removes run_root_path_, functions_path_, files_path_)
       - returns an ArchiveJob describing what to zip
  -> Archiver::AddJob() (async .zip creation + optional publish, see below)
  -> TasksManager::TaskEnded() (task and all its Step objects are deleted)
```

Cancellation (`Task::Cancel(source)`) sets `state_ = Cancelled` and `request_cancel_ = true`
immediately — it does not itself touch any Step. It is called under `Schedule::lockThread_`
(from `Schedule::CancelTask()` or from `Schedule::LimitRessourcesUsages()` on resource pressure).
The schedule loop, on its next iteration (also under `lockThread_`), scans `steps_` and kills or
cancels every step of a task with `request_cancel_` set — see the Execution Flow section.

On a cancelled task, `Step::TaskLastStep()` for a step with dependents (`dependencies_` non-empty)
no longer resolves purely from its own retry/rank ring: it defers to
`Task::AllOtherStepsProcessedAfterCancel(step)`, which scans **every** step of the task (`Task::steps_`,
not just this step's ring) and only reports true once every other non-pending step has been fully
processed (`Step::WasProcessed()` — `end_processed_` set). This avoids finalizing/archiving the task
while a sibling branch of the DAG is still mid-run.

### Task Args (`PATCH /api/task/<id>/args`)

`Task::UpdateArgs(newArgs)` (called from `TasksManager::TaskUpdateArgs()`, itself from
`Schedule::TaskUpdateArgs()` behind the `PATCH /api/task/<id>/args` route — see
[api.md](api.md)) merges `newArgs` into `Task::argsToUpdate_` under `Task::argsMutex_`; it does
**not** touch `Task::args_` synchronously. `Task::ApplyPendingArgs()` — called from
`Task::Execute()` right before, and from `Step::EndOfRun()` right after, the task's next unique
step — drains `argsToUpdate_` into `args_`:
- Task still `Pending`: merged directly into `args_` in memory (picked up by `PrepareToRun()`'s
  `SaveGlobalParameters()` call later).
- Task `Running`: `Executor::SyncTaskEnvironment()`, reload `args_` from `THEJOB_ENV_PATH`
  (`Task::LoadGlobalParameters()`), merge, `Task::SaveGlobalParameters()` back to
  `THEJOB_ENV_PATH`, `Executor::UpdateTaskEnvironment()` (both hooks are no-ops for `Local`; see
  [executor.md](executor.md)).

### Task JSON persistence

`Task::ToJSON()` serialises the full task (paths, args, publish config, MD5s, state, flag, and —
unless called with a non-null `step` pointer — the entire `steps` map keyed by step UUID) into
`tasksmanager.json` on every scheduling iteration via `Schedule::SaveStatus()`. A second
constructor, `Task(rapidjson::Value const& config, ...)`, rebuilds a `Task` and its `Step` graph
from that same JSON shape; it is used only by `TasksManager::LoadStatus()`, which is **currently
disabled** — see "State Persistence and Reload" below.

---

## Step

### Identity

Each Step carries two identifiers:
- `uint64_t uuid_` — globally unique, assigned from a static `std::atomic<uint64_t> next_uuid_`
  counter at construction.
- `std::string id_` — the name of the step's configuration, resolved by `Step::ResetConfig()`
  (`THEJOB_STEP_ID`; informational, not unique).

Hierarchical coordinates:

| Field | Meaning |
|-------|---------|
| `step_id_` | Index of this step's position in the flow definition |
| `run_id_` | Position within a `run` (parallel parameterisation) instance list |
| `rank_id_` | Rank within a run (distinguishes parallel instances of the same step) |
| `attempt_id_` | Retry counter (0-based) |
| `group_id_` | Non-zero if the step belongs to a parallel group (`flow` array-of-arrays entry) |

`ID()` returns `"<step_id>-<rank_id>-<attempt_id>"` and identifies one execution attempt.
`GID()` returns `"<group_id-1>-<rank_id>-<attempt_id>"` and identifies a group's shared
run-directory / artefacts-file key (all steps of a group share one working directory).

### State Machine

```
                    ┌─────────┐
                    │ Pending │  ← initial state
                    └────┬────┘
                         │ MarkRunning() (via Step::Execute())
         MarkCancel()    │
       (Pending only)    │           KillAndMarkCancel()
              ┌──────────┤           (Pending or Running;
              │          │            Running -> Shutdown() first)
              ▼          ▼
        ┌───────────┐ ┌─────────┐
        │ Cancelled │◄┤ Running │
        └───────────┘ └────┬────┘
                       ┌────┼─────────────┬───────────────────┐
                  MarkDone()      KillAndMarkTimedout()   Step::Shutdown()
                  (exit code,      (executor timeout       (server shutdown,
                   any value)       check in loop)          only if state==Running)
                       │                  │                        │
                       ▼                  ▼                        ▼
                  ┌────────┐        ┌───────────┐           ┌──────────┐
                  │  Done  │        │ TimedOut  │           │ Shutdown │
                  └────────┘        └───────────┘           └──────────┘

  (fork/exec failure inside Executor::Execute -> MarkLaunchError() -> LaunchError,
   independent of the diagram above; the step never reaches Running)
```

`State` values (private enum, `step.hxx`): `Pending`, `Running`, `Done`, `TimedOut`, `Cancelled`,
`Shutdown`, `LaunchError`. `IsDone()` is `state_ >= State::Done` — the enum order makes every
terminal state true, including `Done` itself.

Transition methods (`step.hxx`, all `inline`):
- `MarkRunning()` — Pending → Running only; throws otherwise. Records `time_points_[0]`.
- `MarkDone(exit_code)` — Running → Done only; throws otherwise. Records `time_points_[1]`.
- `MarkCancel()` — Pending → Cancelled only; throws otherwise (no process exists to kill).
- `KillAndMarkCancel()` — if Running, calls `Executor::Shutdown()` first, then → Cancelled from
  either Pending or Running.
- `KillAndMarkTimedout()` — unconditionally calls `Executor::Shutdown()`, then → TimedOut.
- `MarkLaunchError()` — → LaunchError, exit code `exitCode_LaunchError_`.
- `Shutdown()` — only acts if `state_ == Running`: calls `Executor::Shutdown()`, → `Shutdown`.
- `MarkPending()` — resets to Pending and deletes `executor_data_`; used only by
  `Local::CheckReloadRunning()` when a previously-running step cannot be reattached after a
  restart (reload path, currently unused in practice — see below).

`IsReady()` returns `state_ == Pending && depend_from_.empty()` — a step becomes runnable purely
by having no more unmet upstream dependencies, independent of resources; resource fit is checked
separately by `Executor::FindRunnableSteps()`.

### Exit Code Flags (`exit_code_`, bitfield)

| Hex | Constant | Meaning |
|-----|----------|---------|
| `0x0100` | `exitCode_NotSet_` | Step never ran |
| `0x0200` | `exitCode_Timedout_` | Timed out |
| `0x0400` | `exitCode_Cancelled_` | Cancelled |
| `0x0800` | `exitCode_LaunchError_` | fork/exec failed |
| `0x1000` | `exitCode_NoExitCode_` | Process ended without a readable exit status |
| `0x2000` | `exitCode_Killed_` | Killed by SIGKILL (`IsOSKilled()` — triggers task cancel, see below) |
| `0x4000` | `exitCode_Lost_` | Process disappeared without a trace during reload check |

`MarkDone(code)` with a plain 0–255 process exit status stores that value directly (no flag bit
set for a clean or non-zero exit). `IsOSKilled()` is `state_ == Done && exit_code_ ==
exitCode_Killed_`; `ScheduleLoop()` reacts to it by calling `CancelTask(..., "Killed by SIGKILL
(maybe cgroup memory.max)")` on the whole task — a single OOM-killed step cancels its entire task.

### Group Status Flags (`group_status_`)

| Hex | Constant | Meaning |
|-----|----------|---------|
| `0x0000` | `stepsGroup_None_` | Not part of a group |
| `0x0001` | `stepsGroup_In_` | Middle step of a group |
| `0x0003` | `stepsGroup_Begin_` | First step of a group |
| `0x0005` | `stepsGroup_End_` | Last step of a group |

Steps of a group share one working directory and artefacts file, keyed by `GID()` instead of
`ID()` (see `Local::Execute()`). `Local::EndRun()` only flushes artefacts and removes the run
directory when `group_status_` is `None` or `End` (or the task is cancelled) — intermediate group
steps leave the shared directory in place for the next step in the group.

### Dependency Graph

```cpp
step.dependencies_   // list<Step*> — downstream steps waiting on this step ("down")
step.depend_from_    // list<Step*> — upstream steps this step is still waiting for ("up")
step.previous_       // Step*       — previous node in the retry/rank ring (see below)
step.next_           // Step*       — next node in the retry/rank ring
```

`previous_`/`next_` form a circular linked list over every duplicate of a logical step: retry
attempts (`attempt_id_`) and, for a `run` list, parallel rank instances (`rank_id_`) are chained
together via `next_`, and the ring closes back to the first instance via `previous_`. This is how
`Step::TaskFirstStep()` / `TaskLastStep()` walk "all copies of this logical step" to decide
whether every rank/attempt has finished.

`Schedule::ManageEndOfStep()` removes the finished step from `dependencies_child->depend_from_`
for every downstream step; once a downstream step's `depend_from_` list is empty it is spliced
back into `Schedule::steps_` right before the just-removed step's position, making it eligible for
`IsReady()` / dispatch on the next loop iteration.

### Notable Fields

| Field | Type | Description |
|-------|------|-------------|
| `task_` | `Task*` | Parent task |
| `function_` | string | Bash function name to call |
| `args_` | `unordered_map` | Step-local key/value parameters (from configuration + `run` override) |
| `nb_cores_` | uint32_t | CPU cores requested |
| `nb_retry_` | uint32_t | Number of attempts pre-generated for this logical step |
| `memory_max_` | uint64_t | cgroup `memory.max` in bytes (derived, see Step Configuration) |
| `request_smt_mode_` | `SMT::Mode` | How its CPUs are chosen, resolved once at task creation (see Step Configuration) |
| `timeout_` | uint64_t | Execution timeout in seconds (0 = unlimited) |
| `stdout_`, `stderr_` | path | `<logs_path_>/stdout.<ID>.txt` / `stderr.<ID>.txt` |
| `monitor_` | `shared_ptr<ns_Monitor::Task>` | Optional periodic monitor configuration |
| `monitor_count_` | int32_t | Present in the model for delayed end-of-step cleanup while a monitor is still active; always constructed at `0` and never incremented anywhere in the current codebase, so `ManageEndOfStep()` always takes the immediate path today (see Execution Flow) |
| `executor_data_` | `ExecutorData*` | Per-step executor state (pid, cores, pipes, cgroup path — `LocalData`) |
| `user_run_state_` | string | Structured metadata written by the step script at end of run |
| `readable_files_` | `vector<Stream>` | Named extra output streams (`streams` config), readable via `GetRunningOutput()` with a numeric `type` index |

### User Run State — file-based side channel

At step end, `Local::EndRun()` reads the file `THEJOB_USER_STATE_FILE` (path injected by
`executor.sh` into the shell environment) and stores its content verbatim via
`Step::SetUserRunState()`. It is serialised into `Step::ToJSON()` as `"user_run_state"` and
exposed through the running-steps API.

### Step Configuration

`Task::CreateStepsFromJson()` keeps pointers into the flow JSON: the named configurations
(`configurations`, by name), the group's `configuration` and the step's `configuration` (both must be
objects). `Step::ResetConfig()` resolves the configuration of each rank from a stack of JSON objects,
each field taken from the last level that sets it (`ReadConfigStack()`), `args` merged key by key
(`ExtractArgsFromConfigStack()`):

1. The defaults (`DefaultStepConfiguration()`: `nb_cores=1, nb_retry=1, timeout="0s"`, no memory limit,
   no `smt_mode`).
2. The named configuration, if the `run` entry names one that `configurations` defines (a name it does
   not define is only a label: the step's `id_` and its key in the group's `custom`).
3. The group's `configuration`.
4. The step's `configuration`.
5. The `run` entry: its `override`, or the inline object.

A field with a wrong type throws (the task is refused). `memory_max_` is derived, not set directly:
`memory_core + memory_consumption * timeout`. `id_` is the `id` field, else the configuration's name,
else `.`. `request_smt_mode_` is the `smt_mode` field, else the task's (`default_smt_mode_`); then
`Executor::CanRun()` sets it to the mode the executor will use (the executor's `smt` when unset, `any`
when it can never give the step whole physical cores). A step without `run` is resolved with levels
1, 3 and 4.

#### `nb_retry` inside a group

Outside a group, `nb_retry_` follows the merge above. **Inside** a group
(`group_status_ != stepsGroup_None_`), it comes from the group's `configuration` only
(`ExtractNbRetryFromGroupConfig()`): `custom.<configuration name>.nb_retry`, else `nb_retry`, else 1 —
any `nb_retry` of the step, of a named configuration or of a `run` entry is ignored, since the attempts
of a rank are linked between the steps of the group.

#### Retries and `run` — static structure

Both are resolved entirely inside `Task::CreateStepsFromJson()` at task-submission time, not at
execution time:
- A `run` array with N entries creates N sibling `Step` instances (distinct `rank_id_`), chained
  via `next_`/`previous_`.
- `nb_retry_ = R` creates R attempt copies per rank (distinct `attempt_id_`), also chained via
  `next_`/`previous_`, all sharing the same `depend_from_`/`dependencies_` set as the first
  attempt.

Despite the name, `nb_retry` is **not** a retry-on-failure mechanism. Each attempt copy is built
with `depend_from_(source.depend_from_)` — the exact same upstream dependency list carried by
attempt 0, not `[attempt 0]` — so all `R` attempts of a step become `IsReady()` at the same
instant, as soon as the upstream step(s) finish, regardless of any attempt's exit code.
`Executor::FindRunnableSteps()` will dispatch as many of them concurrently as resources allow;
nothing in `ManageEndOfStep()`, the executor, or anywhere else inspects a sibling attempt's
`exit_code_` before starting the next one. Symmetrically, a downstream step's `depend_from_`
(outside a group) is seeded from every rank *and* every attempt of the step(s) it depends on, so
it only becomes ready once **all** of them have finished — attempts are joined as parallel
siblings, not raced or chained on failure. In short, `nb_retry_ = R` is a static fan-out of `R`
unconditional copies of the same step, resolved once at submission time in
`Task::CreateStepsFromJson()` — there is no execution-time branch on success/failure anywhere in
the current code. Steps inside a group cannot carry their own `run` field —
`Task::CreateStepsFromJson()` throws `"step inside a group can not have a run field"` (the `run`
list is only valid at the group level or on standalone steps).

---

## Execution Flow (`Schedule::ScheduleLoop`, per iteration)

Locking is fine-grained, not one big loop-body lock — see
[threading-synchronization.md](threading-synchronization.md) for the full picture. Summarised:

```
lockThread_ held:  SearchTasksToRun()
lockThread_ free:  step->Execute() for each runnable step (fork/exec happens unlocked)
                   stepsRunning_.insert(...); monitor_.Add(toRun)
                   LimitRessourcesUsages() (reads OS load, may CancelTask() -> re-locks briefly)
lockThread_ held:  SaveStatus(true)                      (write tasksmanager.json + status.json)
                   -- sleep 500ms --
lockThread_ free:  executor->CheckFinishedSteps(stepsRunning_) for each executor (waitpid, WNOHANG)
                   timeout check: for each running step, IsTimedOut() -> KillAndMarkTimedout()
                   monitor_.GetChange()                   (drain inotify messages)
lockThread_ held:  scan steps_ for request_cancel_ -> KillAndMarkCancel()/MarkCancel()
                   ProcessDelayedCleanup(stepDelayedDelete)  (steps whose monitor_count_ dropped to 0)
                   monitor_.Remove(stepsDone_)
                   for each done step: if monitor_count_ > 0, defer; else ManageEndOfStep()
```

`ManageEndOfStep(step)`:
1. `step->EndOfRun()`: if this is the step's last/only attempt (`next_ == step`),
   `Task::ApplyPendingArgs()` first (see "Task Args" above); then `GatherFilesToLocal()` (no-op in
   the current `Local` executor — see executor.md).
2. Append the step's JSON to `task->steps_file_` and to the shared `steps_done.json` log, and its
   duration to `DurationHistory` (see "Estimated start and end times" below).
3. Remove it from `stepsRunning_` and `steps_`.
4. If the task was not cancelled: for each downstream step in `dependencies_`, remove this step
   from that downstream step's `depend_from_`; if now empty, splice the downstream step back into
   `steps_` (becomes eligible for `IsReady()`).
5. If `step->TaskLastStep()`: `Task::FinalizeAndArchive()` → `Archiver::AddJob()` (if any sources
   were produced) → `users_.Add(task, false)` → `TasksManager::TaskEnded(task)` (deletes the Task
   and every Step in its DAG).
6. `SaveStatus(false)`.

`SearchTasksToRun()` simply concatenates `Executor::FindRunnableSteps(steps_)` across all
configured executors — resource-fit filtering (cores, memory, priority-band skipping) lives
entirely in the executor, see [executor.md](executor.md).

---

## Task JSON Format (flow definition, submitted by client)

Top-level keys: `name`, `publish`, `configurations` (optional), `flow`, `priority` (optional),
`args` (optional), `executor_name` (optional), `smt_mode` (optional), `duration_context` (optional, see "Estimated start
and end times" below). A top-level `launcher` key is refused: the task's `launcher` comes from the
`runtime[RUNTIME_LAUNCHER]` field of the submission (see [board-job-launcher.md](board-job-launcher.md)).

Dependencies between steps are implicit from position in the `flow` array.

### Simple sequential flow

```json
{
  "name": "my-workflow",
  "publish": {
    "server": "results-server",
    "storage": "results/${COMMIT_ID}/",
    "goal": "experiment"
  },
  "flow": [
    { "step": "Build", "configuration": { "nb_cores": 2, "nb_retry": 1 } },
    {
      "step": "Experiment",
      "configuration": { "nb_cores": 8, "timeout": "2h", "args": { "COMMIT_ID": "abc123" } },
      "monitor": { "entry_point": "MonitorExperiment", "delay_start": "10s", "interval": "30s", "timeout": "2h" }
    },
    { "step": "Summary" }
  ]
}
```

### Parallel runs (one step, multiple parameterised instances)

```json
{
  "flow": [
    { "step": "Step1", "run": [ {"Conf_A": {}}, {"Conf_B": {}} ], "configuration": { "nb_retry": 2 } }
  ]
}
```

### Group (multiple steps in parallel, sharing a run list)

```json
{
  "flow": [
    [
      { "configuration": { "nb_retry": 1 }, "run": [ {"Cfg1": {}}, {"Cfg2": {}} ] },
      { "step": "Build" },
      { "step": "Experiment", "configuration": { "timeout": "1h" } }
    ]
  ]
}
```

Individual steps inside a group cannot carry their own `run` field — parsing throws.

---

## State Persistence and Reload

After every scheduling iteration, `Schedule::SaveStatus(exportRunningSteps)` writes:

- **`<exportPath>/tasksmanager.json`** — every live task and step, via `TasksManager::ToJSON()` /
  `Task::ToJSON()` / `Step::ToJSON()`, plus a snapshot of each executor's stats.
- **`<exportPath>/status.json`** — only `stepsRunning_`, a lightweight snapshot for dashboards
  (written whenever `exportRunningSteps` is true, which is every full iteration).

`TasksManager::LoadStatus()` — the deserialisation path that would reconstruct the in-memory Task
and Step graph from `tasksmanager.json`, including reattaching to already-running OS processes via
`Executor::CheckReloadRunning()` — still exists and compiles, but its call site in the `Schedule`
constructor (`schedule.cxx`) is **entirely commented out**: on every process start the scheduler
begins stateless (`steps_`, `stepsRunning_`, `stepsDone_` all empty), regardless of what is on
disk from a previous run. The comment in the source (`"step group not managed by Executor::Local
reload system"`) explains why: the reload path predates step groups and was never updated for
them. On an abnormal shutdown, the JSON on disk is therefore historical record only — it is not
read back on the next start.

## Estimated start and end times

`Executor::EstimatedStepsStartTime()` gives each pending step its `estimated_start_time` and each task its
`estimated_end_time` (the board shows them), by placing the steps on the executor cores in priority order.
It needs how long each step takes: `DurationHistory` (`schedule/duration_history.cxx`) learns it from
the steps that finished.

- A kind of step is its task `job_type`, its step name and a digest of its arguments (the `args` of its
  configuration, after the overrides; independent of their order): `perf|ExperimentWithCargo|9f2c4e1a…`.
  The last 60 runs of each that ended (exit status 0) or timed out are kept with their duration, their
  duration context, their number of cores and whether they timed out, in `<exportPath>/duration_history.json`
  (`"#format": 2`). A failed run is not one of them: its duration says nothing of a run of that step (a
  campaign whose build failed ended its experiments in a minute, and the next campaign of that configuration,
  running for 5 hours, was "ending in 1 min" for its whole run); nor are cancelled steps and launch errors. On a
  start without that file, or with a former format (failed runs among its samples), they are learned from
  `steps_done.json` (its states and exit codes; its entries carry the task's `duration_context`, older entries
  have none).
- The **duration context** of a task says which runs are expected to last the same. It comes from the
  job's top-level `duration_context`, resolved against the task's arguments (`"${COMMIT_ID}"`: the runs
  of the same commit; tlspuffin's jobs use it), stored as its MD5. `""` means none. Without the key, it
  is the MD5 of all the task's arguments (sorted `key=value;`): the runs with exactly the same
  arguments, e.g. a task relaunched as a template. It is saved with the task (`Task::ToJSON`), hence in
  `steps_done.json`.
- Estimated duration of a step, capped by the step timeout; at each level, the runs with the step's
  number of cores are used when there are at least 2 of them, else all the runs of that level:
  1. the median of the last 5 runs with the task's duration context (from 2 of them; not with an empty
     context): the job scripts change over time, and e.g. a commit's own runs say best how long it takes;
  2. else the median of the last 15 runs that did not time out (a timeout mostly means "the expected bug
     is not at that commit", not a typical duration);
  3. else the median of the last 15 runs;
  otherwise the timeout, or 10 minutes for a step without timeout.
- A running step ends at its start plus the estimated duration. Past its estimate, it ends at its timeout
  when this kind of step has timed out before (in its duration context, or in any context when its
  context has no run), else a minute from now.
- A task ends with the estimated end of its last steps.

An estimate stays an estimate: e.g. a campaign whose timeout is longer than that of the previous
campaigns of its commit is first estimated at their median, then, once past it, at its own timeout.

Steps that stop early, like a vulnerability search that ends when it finds its objective, are therefore
estimated from their real durations instead of their timeout.

