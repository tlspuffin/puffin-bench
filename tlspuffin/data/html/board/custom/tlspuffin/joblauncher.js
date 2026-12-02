import { config } from './config.js'
import { ListInput } from './widget-listinput.js'
import { resolveCommits, parseTaskName, commitLineHTML } from '../../../common/commitinfo.js'
import { CheckScheduler } from '../../health.js'
import { CustomBenchmark } from './custombench.js'
import { LEVELS } from '../../../common/verdicts.js'
import { esc, libraryName } from '../../../common/format.js'
import { inRange, needsAsan, patchedAt } from '../../../common/catalogue.js'
import { Versions, Compose, Contents, Parse, Needs, bugName, idOf, Slug } from '../../../common/buildname.js'

// its style, once a launcher is created (the pages of the scheduler): the other pages that load the plugin (Results,
// reports) keep their own look of the commit lines
function LoadStyle() {
  if (document.querySelector('link[data-joblauncher]')) return;
  const link = document.createElement('link');
  link.rel  = 'stylesheet';
  link.href = new URL('./joblauncher.css', import.meta.url);
  link.dataset.joblauncher = '';
  document.head.appendChild(link);
}

// Registered by the board's plugins.js into its help system (see plugin.js; keys are
// prefixed with the project name to avoid collisions between plugins).
export const helpTexts = {
  'tlspuffin.name':       'Task name. Filled in from the job type and commit until you edit it.',
  'tlspuffin.user':       'Your name, recorded with the task. Remembered in this browser.',
  'tlspuffin.jobtype':    'What to run. The job type decides which fields below are shown.',
  'tlspuffin.commit':     'Commit to build: type a hash (7+ hex characters) or pick one from the list. Typing filters the list.',
  'tlspuffin.clear':      'Clear the commit',
  'tlspuffin.tabs':       'main/dev: commits on main and dev. PR: open pull requests. branches: other branch heads. All: everything, newest first.',
  'tlspuffin.package':    'Package to build and run. The choices come from the job type.',
  'tlspuffin.timeout':    'Maximum run time. The scheduler stops the run after this delay (Timed out).',
  'tlspuffin.campaignid': 'Campaign identifier, used in the task name. Letters, digits, _, @ and - only.',
  'tlspuffin.impl':       'C: vendor is a library:version pair (e.g. wolfssl:wolfssl540). Rust: vendor is a cargo feature (e.g. wolfssl540).',
  'tlspuffin.vendor':     'Library under test. The suggestions depend on the package and Impl. ＋ presets of this commit: '
                        + 'at a commit with puffin-build\'s names of builds (tlspuffin 2026-11-10 on), compose the build: its version, '
                        + 'its modifiers (ASan on by default), and its known bugs as released, all patched (fix-all) or one alone (only <bug>). '
                        + 'A name typed by hand is read as mk_vendor reads it: what it would refuse is said, and why.',
  'tlspuffin.features':   'Extra cargo features required for the build, comma-separated',
  'tlspuffin.parameters': 'Extra command-line flags passed to the fuzzer',
  'tlspuffin.attempts':   'Number of independent runs',
  'tlspuffin.cores':      'CPU cores per run',
  'tlspuffin.memory':     'Memory limit in MB. 0 = no limit.',
  'tlspuffin.unknown':    'This hash is not in the commit list (not fetched yet, or a typo). Check it before launching.',
  'tlspuffin.custom':     'Custom Vuln benchmark: tick known bugs of tlspuffin\'s catalogue (dev\'s, or the commit\'s with Load bugs from this commit). Each one becomes an experiment on a version that has it (the newest with a patch first), with every other known bug patched, the build options it needs and ASan when its oracle is an ASan report; it ends only on a find that validation recognises during the run (a warning says how a bug without patch is recognised). Choose the commit first; Saved benchmarks, at the top, offer Vuln group A and B as configured (VulnA, VulnB: built in) and the benchmarks saved with 💾 Save (for every user of the board, to Load on any commit or Remove); below them, the timeout, attempts, cores per attempt and CPU sharing a saved benchmark keeps. Name the benchmark to follow it on Results; every field of a bug: the Bugs reference page.',
};

// short type of the tasks of each job type (jobsconfig.json), for the task descriptions (see describeTask)
const JOB_TYPE_PREFIXES = { 'perf': 'Perf', 'vuln-a': 'VulnA', 'vuln-b': 'VulnB', 'vuln-custom': 'VulnC', 'campaign': 'Camp' };

// The level of a task's objectives, as its objectives report decides it with the verdicts of the pages (bugs.js:
// new, unexpected, known, unclear): the live report of a running task (objectives/live.json, every 5 minutes), the
// final report of a finished one (task_links.json, next to this file, as History). A monitor message only counts objectives:
// whether they are news is the report's. Read every minute; a card takes it at its next refresh.
const objectivesLevels = new Map();
async function LoadObjectivesLevels() {
  const read = url => fetch(new URL(url, import.meta.url), { cache: 'no-store' }).then(r => r.ok ? r.json() : null).catch(() => null);
  const [live, links] = await Promise.all([read('../../../objectives/live.json'), read('./task_links.json')]);
  objectivesLevels.clear();
  for (const [id, list] of Object.entries(links ?? {})) {
    const bug = (list ?? []).find(link => link?.source === 'objectives_report' && link.count != null);
    if (bug) objectivesLevels.set(String(id), ['new', 'unexpected'].includes(bug.level) ? bug.level : bug.level === 'warning' ? 'unclear' : 'known');
  }
  for (const task of live?.tasks ?? []) if (task.level) objectivesLevels.set(String(task.task), task.level);
}
LoadObjectivesLevels();
setInterval(LoadObjectivesLevels, 60000);

// The name of a campaign's configuration (its steps on the board, its row on Results): the slug puffin-build gives its
// build (buildname.js Slug, as mk_vendor list: wolfssl584-asan), however the vendor is written (wolfssl:584,asan,
// wolfssl:5.8.4,asan, wolfssl:584-asan, wolfssl:wolfssl584-asan), with what it writes and the name does not
// (5.4.0,only-SDOS2: wolfssl540-asan-no-postauth-only-SDOS2) and without what the name restates (5.4.0,no-asan,fix-all:
// wolfssl540-fix-all; gcov: no-sancov written): one build, one row. The bugs of its catalogue part by their aliases
// when they have one (only-HEAP, as the picker writes them). presets, modifiers, entries: the vendor's builds, its
// [modifiers] and its catalogue entries at the commit (git_restapi). Without the slug (a commit without puffin-build's
// names, a name it refuses, no catalogue): the dashed form of what is written, a version's build named without
// modifier, a version as presets.toml writes it or without its dots. A vendor without ':' (a Rust harness feature), or a
// version the presets do not have: as written after ':'.
export function CampaignConfigurationName(vendor, presets, modifiers = null, entries = null) {
  const colon = vendor.indexOf(':');
  if (colon < 0) return vendor;
  const build = vendor.slice(colon + 1);
  const slug = modifiers && entries ? Slug(build, { presets, modifiers, entries }) : null;
  if (slug) {
    return slug.replace(/-(only|fix)-(?!all$)(.+)$/,
        (_, kind, ids) => `-${kind}-${ids.split('+').map(id => bugName(id, entries[id])).join('+')}`);
  }
  const names = new Set((presets ?? []).map(p => p.name));
  if (names.has(build)) return build;
  const [first] = build.split(build.includes(',') ? ',' : '-');
  const rest = build.slice(first.length + 1).replace(/,/g, '-');
  const ofVersion = (presets ?? []).filter(p => !p.name.includes('-')
      && (p.version === first || String(p.version).replace(/\./g, '') === first));
  const base = names.has(first) ? first : ofVersion.length === 1 ? ofVersion[0].name : null;
  return base ? (rest ? `${base}-${rest}` : base) : build;
}

// A vendor as the launcher shows it (its preset line, a task's settings): wolfssl:wolfssl584-asan is "wolfSSL · 5.8.4
// · ASan", wolfssl:5.4.0,asan,only-HEAP "wolfSSL · 5.4.0 · only HEAP · ASan". The library's name, the version, the rest
// of the build's name (perf, a custom library's heap, postauth off…), its catalogue part (only <bugs>, fix <bugs>,
// fix-all: whole, its IDs have dashes), then ASan. preset: the vendor's build at the commit ({ version, asan }): its
// version as presets.toml writes it, ASan when it has it (wolfssl540-heap does, its name does not say so); without it,
// both as the vendor writes them (584,asan: 584). A bug named alone (wolfssl:HEAP, wolfssl:CVE-2022-42905: its
// reference build, only that bug left) with preset.bug, its name: "wolfSSL · 5.4.0 · only HEAP · ASan". Only the
// display: the field, the task's arguments and the label's tooltip keep the vendor as written. A vendor without ':' (a
// Rust harness feature): as written.
export function VendorLabel(vendor, preset = null) {
  const colon = vendor.indexOf(':');
  if (colon < 0) return vendor;
  const lib = vendor.slice(0, colon);
  const build = vendor.slice(colon + 1);
  if (preset?.bug) {
    return [libraryName(lib), preset.version, `only ${preset.bug}`, preset.asan ? 'ASan' : ''].filter(Boolean).join(' · ');
  }
  const catalogue = /(?:^|[-,])((?:only|fix)-.+)$/.exec(build);
  const head = catalogue ? build.slice(0, catalogue.index) : build;
  let [first, ...rest] = head.split(build.includes(',') ? ',' : '-');
  // the short form with a preset's name in the version's place (wolfssl540-heap,gcov): that preset's own name kept
  if (build.includes(',') && first.includes('-')) [first, ...rest] = [...first.split('-'), ...rest];
  const version = preset?.version || (first.startsWith(lib) && first.length > lib.length ? first.slice(lib.length) : first);
  const asan = preset ? !!preset.asan : rest.includes('asan');
  const parts = rest.filter(part => part && !['asan', 'no-asan', 'plain'].includes(part))
      .map(part => part.startsWith('no-') ? `${part.slice(3)} off` : part);
  if (catalogue) parts.push(catalogue[1] === 'fix-all' ? 'fix-all' : catalogue[1].replace(/^(only|fix)-/, '$1 '));
  return [libraryName(lib), version, ...parts, asan ? 'ASan' : ''].filter(Boolean).join(' · ');
}

export class JobLauncher {
  #config;
  #data = { dev: [], pr_open: [], pr: [], all: [] };
  #prApiInfos = null;
  #jobDefs = [];
  #activeTab  = 'dev';
  #selectedType   = null;
  #selectedCommit = null;
  #skipNextModalClose = false;
  #titleModified = false;
  #timeoutModified = false;
  #isLoading = false;

  // DOM refs
  #overlay           = null;
  #chipsWrap         = null;
  #taskNameInput     = null;
  #commitInput       = null;
  #commitInputRowEl  = null;
  #refreshBtn        = null;
  #listEl            = null;
  #tablistEl         = null;
  #campaignExtra    = null;
  #campaignIdInput  = null;
  #launchCampaignId = null;   // the default campaign ID of the launch in progress (same for every sub-job)
  #timeoutSection   = null;
  #timeoutDayInput = null;
  #timeoutInput    = null;
  #timeoutMinInput = null;
  #vendorImpl      = 'c';   // 'c' | 'rust'
  #featuresInput   = null;
  #parametersInput = null;
  #nbAttemptsInput = null;
  #nbCoreInput     = null;
  #smtSelect       = null;
  #smtNote         = null;
  #memMaxInput     = null;
  #vendorListInput = null;
  #vendorCatalog   = {};
  #vendorOptions   = [];
  // preset picker (C harness): the presets of the commit (git_restapi /api/git/presets), the library shown, the note
  #presets         = new Map();   // full or typed commit -> Promise of { commit, format, vendors } (null: error)
  #presetsData     = null;        // those of the current commit, once loaded
  #presetsFor      = null;
  #presetBtn       = null;
  #presetPanel     = null;
  #presetLib       = null;
  // the catalogue of the commit (git_restapi /api/git/catalogue), for the picker's known bugs at a commit whose
  // mk_vendor builds -only-/-fix-all (git_restapi's derived)
  #catalogues      = new Map();   // full commit -> Promise of the catalogue (null: error)
  #catalogueData   = null;        // that of the current commit, once loaded
  #vendorNote      = null;
  #asanRemoved     = false;       // the user removed the asan feature that the preset added
  #usernameInput  = null;
  #commitInfoEl   = null;
  #packageRow       = null;
  #packageListInput = null;
  #packageOptions   = [];
  #launchBtn           = null;
  #confirmUnknownEl    = null;
  #confirmUnknownCheck = null;
  #toast               = null;
  #tabBtns             = {};
  #custom              = null;   // the custom Vuln benchmark panel (custombench.js), for job types with custom_benchmark
  #smtRow              = null;   // the CPU sharing row (with the timeout section: moved into the custom panel for its job)
  #modal               = null;

  constructor() {
    LoadStyle();
    if (config?.commitsUrl == null) {
      console.error('Fatal error, missing commitsUrl in config.js')
      return;
    }
    this.#config = {
      commitsUrl:    config.commitsUrl,
      jobsConfigUrl: new URL('./jobsconfig.json', import.meta.url).href,
      launchUrl:     '/api/task/new',
    };
    this.#buildDOM();
    // Esc (top bar, board/frame.js): the commit list first, then the launcher
    window.addEventListener('pb-escape', (event) => {
      if ((event.detail?.layer !== 'modal') || event.defaultPrevented || !this.#overlay.classList.contains('open')) return;
      event.preventDefault();
      if (this.#tablistEl.classList.contains('open')) this.#closeTablist();
      else this.close();
    });
  }

  // custom: the settings of a previous task (task.launcher.custom), or the parameters of the board's
  // #launch=tlspuffin&job=<job type>&commit=<sha> (e.g. "no Perf run" of Results)
  open(custom = null)  {
    if (custom && ('job' in custom) && !('jobType' in custom)) {
      custom = { jobType: custom.job || null, commit: custom.commit || null };
    }
    this.#overlay.classList.add('open');
    this.#refreshCampaignPlaceholder();
    const commitsPromise = this.#loadCommits();
    const jobsConfigPromise = this.#jobDefs.length ? Promise.resolve() : this.#loadJobsConfig();
    if (custom) {
      Promise.all([commitsPromise, jobsConfigPromise]).then(() => this.#applyCustom(custom));
    }
  }
  close() { this.#overlay.classList.remove('open'); this.#reset(); }

  // The commits of many tasks (history) in one git_restapi request: describeTask then finds them in the cache
  async prefetchTasks(tasks) {
    const shas = (tasks ?? []).map(task => (task?.args ?? []).find(arg => arg.key === 'COMMIT_ID')?.value
        ?? /\b[0-9a-f]{40}\b/i.exec(task?.name ?? '')?.[0]).filter(Boolean);
    if (shas.length === 0) return;
    await resolveCommits(new URL(this.#config.commitsUrl).origin, 'tlspuffin', shas);
  }

  // One-line summary of a MonitorExperiment message (PR_common.sh) for the board, the task page and the history (see
  // plugins.js DescribeMonitor): corpus, objectives (link to the live objectives page), errors, logs, ASAN, stats
  // age; the details in the hovers; the message without its #MONITOR_JSON line for the full view.
  // level: 'error' (fuzzing errors), 'warning' (stale stats, log volume, ASAN not instrumented), 'success'
  // (objectives found). null when the message is not a MonitorExperiment one.
  describeMonitor(task, message) {
    const text = String(message ?? '');
    const facts = JobLauncher.#MonitorFacts(text);
    // objectives are news only when their report says so (its level: new, red with 🚨; unexpected, gold); before the
    // report, or when its bugs are known (VulnA/VulnB, custom benchmarks: what they look for), counted without colour
    const bugsLevel = objectivesLevels.get(String(task?.id ?? ''));
    // the board's highlights (plugins.js): a new bug red (error), unexpected objectives gold (notable)
    const highlight = bugsLevel === 'new' ? 'error' : bugsLevel === 'unexpected' ? 'notable' : null;
    const mark = bugsLevel === 'new' ? `${LEVELS.new.mark} ` : '';
    if (!facts) return null;
    // the objectives page: the live one while the task runs, its final report once it ended (the live page is removed
    // when the final one is written)
    const running = Object.values(task?.steps ?? {}).some(step => ['Running', 'Pending'].includes(step.state));
    const live = facts.objectives?.live || null;
    const url = live && !running ? live.replace(/\/live-(\d+)\.html$/, '/$1.html') : live;
    const esc = (value) => String(value).replace(/&/g, '&amp;').replace(/"/g, '&quot;').replace(/</g, '&lt;')
        .replace(/>/g, '&gt;');
    const chip = (label, title, cls = '', href = null) => href
        ? `<a class="tp-mon ${cls}" href="${esc(href)}" target="_blank" rel="noopener" title="${esc(title)}">${label}</a>`
        : `<span class="tp-mon ${cls}" data-click-tip="${esc(title)}">${label}</span>`;
    const minutes = (value) => { const n = Number(value); return n < 60 ? `${n} min` : `${Math.floor(n / 60)}h${String(n % 60).padStart(2, '0')}`; };
    const count = (value) => Number(value).toLocaleString('en-US');
    const chips = [];
    let level = '';
    const raise = (newLevel) => {
      const rank = { '': 0, success: 1, warning: 2, error: 3 };
      if (rank[newLevel] > rank[level]) level = newLevel;
    };
    const context = [facts.experiment && `experiment ${facts.experiment}${facts.port ? ` (port ${facts.port})` : ''}`,
        facts.build && `build: ${facts.build}`, facts.put && facts.put].filter(Boolean).join('\n');

    if (facts.corpus?.count != null) {
      // no new corpus entry for a while: the fuzzer may be stuck (or done exploring, late in a long campaign)
      const stalled = facts.corpus.age_min > JobLauncher.#corpusStalledMin;
      chips.push(chip(`corpus ${count(facts.corpus.count)}${facts.corpus.age_min != null ? ` (${minutes(facts.corpus.age_min)})` : ''}${stalled ? ' ⚠️' : ''}`,
          `${facts.corpus.count} corpus entries${facts.corpus.age_min != null ? `, the last one ${facts.corpus.age_min} min ago` : ''}` +
          (stalled ? `\n⚠️ no new corpus entry for ${facts.corpus.age_min} min (more than ${JobLauncher.#corpusStalledMin})` : '') +
          (context ? `\n${context}` : ''), stalled ? 'tp-mon-warning' : ''));
      if (stalled) raise('warning');
    }
    if (facts.objectives?.count > 0) {
      const recent = (facts.objectives.recent ?? []).map(o => `${o.age_min} min ago: ${o.name}`);
      chips.push(chip(`${mark}🐞 ${count(facts.objectives.count)} obj${facts.objectives.age_min != null ? ` (${minutes(facts.objectives.age_min)})` : ''}`,
          `${facts.objectives.count} objectives${facts.objectives.age_min != null ? `, the last one ${facts.objectives.age_min} min ago` : ''}` +
          (recent.length ? `\n${recent.join('\n')}` : '') +
          `\n${LEVELS[bugsLevel] ? `its report: ${LEVELS[bugsLevel].word} (${LEVELS[bugsLevel].tip})` : 'not judged yet: its report decides (every 5 minutes)'}` +
          (url ? `\nClick: ${running ? 'live objectives' : 'the objectives report'}, grouped by bug` : ''),
          bugsLevel === 'new' ? 'tp-mon-objective tp-mon-objective-new' : highlight ? 'tp-mon-objective' : 'tp-mon-objective-expected', url));
      if (highlight) raise('success');
    } else if (facts.objectives) {
      chips.push(chip('no obj', 'no objective yet', 'tp-mon-muted'));
    }
    if (facts.errors?.count > 0 || facts.errors?.crashes > 0) {
      chips.push(chip(`❌ ${count(facts.errors.count)} err${facts.errors.crashes > 0 ? ` / ${count(facts.errors.crashes)} crash` : ''}`,
          `${facts.errors.count} errors, ${facts.errors.crashes} crashes in error.log${facts.errors.last ? `\nlast: ${facts.errors.last}` : ''}`,
          'tp-mon-error'));
      raise('error');
    }
    if (facts.logs?.mb != null) {
      const warning = facts.logs.warning;
      chips.push(chip(`logs ${facts.logs.mb} MB${warning ? ' ⚠️' : ''}`,
          `~${facts.logs.mb} MB of logs${facts.logs.rate != null ? `, ${facts.logs.rate} MB per hour per core` : ''}${warning ? `\n⚠️ ${warning}` : ''}`,
          warning ? 'tp-mon-warning' : ''));
      if (warning) raise('warning');
    }
    if (facts.asan) {
      const ok = facts.asan.startsWith('✓');
      const bad = facts.asan.startsWith('✗');
      chips.push(chip(`ASAN${ok ? '✓' : bad ? '✗' : '?'}`, `ASAN: ${facts.asan}`, ok ? 'tp-mon-muted' : 'tp-mon-warning'));
      if (bad) raise('warning');
    }
    if (facts.lost_clients > 0) {
      chips.push(chip(`⚠️ ${facts.lost_clients} client${facts.lost_clients > 1 ? 's' : ''} lost`,
          `${facts.lost_clients} client(s) crashed and the fuzzer could not restart them ("Storing state in crashed fuzzer instance did not work", old LibAFL): the experiment ends at the next check, its cores freed`,
          'tp-mon-warning'));
      raise('warning');
    }
    if (facts.stats_age_s != null) {
      const age = Number(facts.stats_age_s);
      const stale = age > 300;
      chips.push(chip(stale ? `stats ${minutes(Math.round(age / 60))} old ⚠️` : `stats ${age}s`,
          `last stats.json update ${age} s ago${stale ? ': the fuzzer may be stuck' : ''}`, stale ? 'tp-mon-warning' : 'tp-mon-muted'));
      if (stale) raise('warning');
    }
    if (chips.length === 0) return null;
    const readable = text.split('\n').filter(line => !line.startsWith('#MONITOR_JSON')).join('\n');
    const found = facts.objectives?.count > 0;
    // The live page is deleted when the task ends; its final report (objectives_report.sh, every 10 minutes) takes
    // its place: objectives/<task>.html next to it. The card says "report pending" until that page exists.
    return {
      summary: chips.join(' · '), level, text: readable,
      // objectives found: the task gets a button to its objectives page; the attempt and the button stand out when its
      // report says they are news (gold unexpected, red new), as History and the top bar's pill do; its chip on the
      // task page counts them
      highlight: found ? highlight : null,
      badge: found ? { text: count(facts.objectives.count), title: 'objectives found by this attempt' } : null,
      taskLink: found ? {
        key: 'objectives', count: facts.objectives.count, url, highlight,
        label: `${mark}🐞 {count} objectives${!url ? '' : running ? ' · live ↗' : ' · report ↗'}`,
        title: running ? 'Objectives of the running attempts; click: live objectives of this task, replayed and grouped by bug'
            : 'Objectives of the task; click: its final report, replayed and grouped by bug',
        // a page written later, without link until it exists: the final report (objectives_report.sh, every 10 minutes
        // after the end of the task), or the live page (objectives_live.sh, every 5 minutes: the first one appears after
        // the round that follows the first objective has replayed it)
        pending: !url ? null : !running ? {
          label: `${mark}🐞 {count} objectives · report pending`,
          title: 'The final report of the objectives is written within 10 minutes of the end of the task',
          // the live page, kept until the final report is written
          fallback: live ? {
            url: live, label: `${mark}🐞 {count} objectives · live ⏳`,
            title: 'The final report is being written (within minutes of the end of the task): the live objectives page meanwhile',
          } : null,
        } : {
          label: `${mark}🐞 {count} objectives · live page soon`,
          title: 'The live objectives page is written every 5 minutes, once its round has replayed the new objectives: it appears within about 10 minutes of the first objective',
        },
      } : null,
    };
  }

  // The settings of a tlspuffin task for the task page (see plugins.js DescribeSettings): job type, commit, package,
  // timeout, configurations and attempts, campaign settings, compat rules. From the launcher settings it was started
  // with (task.launcher.custom) and its arguments; what is unknown is left out (the page also lists every argument).
  describeSettings(task) {
    const chips = (values) => values.map(value => `<span class="chip">${esc(value)}</span>`).join('');
    const custom = task?.launcher?.custom ?? {};
    const args = Object.fromEntries((task?.args ?? []).filter(arg => arg?.key).map(arg => [arg.key, arg.value]));
    const types = { 'perf': 'Perf', 'vuln-a': 'VulnA (Vuln group A)', 'vuln-b': 'VulnB (Vuln group B)', 'campaign': 'Campaign' };
    const rows = [];
    const type = custom.jobType ?? task?.job_type;
    if (type) rows.push({ label: 'job type', html: esc(types[type] ?? type) });
    const commit = args.COMMIT_ID ?? custom.commit;
    if (commit) rows.push({ label: 'commit', html: `<span class="mono">${esc(String(commit).slice(0, 12))}</span>` });
    rows.push({ label: 'package', html: esc(args.PACKAGE || custom.package || 'tlspuffin') });
    if (custom.timeout) {
      const { d = 0, h = 0, m = 0 } = custom.timeout;
      rows.push({ label: 'timeout per experiment', html: esc(`${d ? `${d} d ` : ''}${h}h${String(m).padStart(2, '0')}`) });
    }
    const experiments = Object.values(task?.steps ?? {}).filter(step => ['ExperimentWithCargo', 'Experiment', 'TwinExperiment'].includes(step.name));
    const configurations = [...new Set(experiments.map(step => step.id))].sort();
    if (configurations.length) {
      rows.push({ label: 'configurations', html: chips(configurations) });
      const attempts = Math.max(...configurations.map(c => experiments.filter(step => step.id === c).length));
      const cores = [...new Set(experiments.map(step => step.nb_cores).filter(Boolean))];
      // a twin step (Perf, PR_perf.sh TwinExperiment): two one-client runs on the 2 threads of one physical core
      const twin = experiments.some(step => step.name === 'TwinExperiment');
      rows.push(twin
          ? { label: 'runs × cores', html: esc(`${attempts * 2} × 1 per configuration (twin: 2 runs per physical core)`) }
          : { label: 'attempts × cores', html: esc(`${attempts} × ${cores.join('/') || '?'} per configuration`) });
    }
    // the vendor's label (VendorLabel, from its preset at launch), the vendor as written in its tooltip; latest-asan:
    // the preset it was resolved to at launch (the one in the run configuration)
    const ranVendor = /:latest-asan$/.test(custom.vendor ?? '') && custom.vendorResolved !== custom.vendor ? custom.vendorResolved : null;
    if (custom.vendor) rows.push({ label: 'vendor', html: `<span title="${esc(ranVendor ? `${custom.vendor} → ${ranVendor}` : custom.vendor)}">`
        + `${esc(VendorLabel(ranVendor ?? custom.vendor, custom.vendorPreset))}${ranVendor ? ' (latest release)' : ''}</span>` });
    if (custom.features) rows.push({ label: 'features', html: `<span class="mono">${esc(custom.features)}</span>` });
    if (custom.parameters) rows.push({ label: 'parameters', html: `<span class="mono">${esc(custom.parameters)}</span>` });
    if (custom.campaignId || args.CAMPAIGN_ID) rows.push({ label: 'campaign', html: esc(custom.campaignId || args.CAMPAIGN_ID) });
    if (args.COMPAT_APPLIED) rows.push({ label: 'compat rules applied', html: chips(args.COMPAT_APPLIED.split(',').filter(Boolean)) });
    if (args.LIBAFL_VERSION) rows.push({ label: 'LibAFL', html: esc(args.LIBAFL_VERSION) });
    return rows;
  }

  // minutes without a new corpus entry after which the corpus is shown as stalled
  static #corpusStalledMin = 60;

  // Facts of a MonitorExperiment message: its #MONITOR_JSON line (the last one), or else read from its text
  // (messages of runs started before that line existed)
  static #MonitorFacts(text) {
    const jsonLine = text.split('\n').filter(line => line.startsWith('#MONITOR_JSON ')).pop();
    if (jsonLine) {
      try {
        return JSON.parse(jsonLine.slice('#MONITOR_JSON '.length));
      } catch (error) {
        // read the text
      }
    }
    if (!/# Experiment:|Corpus:|Objective/.test(text)) return null;
    const lines = text.split('\n');
    const find = (re) => { for (const line of lines) { const m = re.exec(line); if (m) return m; } return null; };
    const experiment = find(/# Experiment:\s*(\S+)\s*(.*)$/);
    const corpusIndex = lines.findIndex(line => /Corpus:/.test(line));
    const corpus = find(/Corpus:\s*(\d+) file\(s\), last modified:\s*(-?\d+) minutes ago/);
    const objectives = find(/Objective:\s*(\d+) file\(s\), last modified:\s*(-?\d+) minutes ago/);
    const errors = find(/Errors while fuzzing:\s*(\d+) errors, (\d+) crashes/);
    const errorIndex = lines.findIndex(line => /Errors while fuzzing/.test(line));
    const logs = find(/Logs:\s*~(\d+) MB(?: \(([\d.]+) MB per hour per core\))?(?:\s*⚠️\s*(.*))?/);
    const stats = find(/Time since last stats.json update:\s*(\d+)s/);
    return {
      experiment: experiment?.[1] ?? '',
      port: experiment?.[2]?.trim() ?? '',
      stats_age_s: stats ? Number(stats[1]) : null,
      build: find(/^\s*Build:\s*(.*)$/)?.[1] ?? '',
      asan: find(/ASAN:\s*(.*)$/)?.[1]?.trim() ?? '',
      logs: logs ? { mb: Number(logs[1]), rate: logs[2] ? Number(logs[2]) : null, warning: logs[3] ?? '' } : null,
      // the default PUT is the only unlabelled line of the header (before the corpus line)
      put: lines.slice(1, corpusIndex < 0 ? lines.length : corpusIndex).map(line => line.trim())
          .find(line => line && !/^(# Experiment|Build:|ASAN:|Logs:|Time since|Log file|Could not)/.test(line)) ?? '',
      corpus: corpus ? { count: Number(corpus[1]), age_min: Number(corpus[2]) } : null,
      errors: errors ? { count: Number(errors[1]), crashes: Number(errors[2]), last: (lines[errorIndex + 1] ?? '').trim() }
          : { count: 0, crashes: 0, last: '' },
      objectives: objectives ? {
        count: Number(objectives[1]), age_min: Number(objectives[2]),
        live: /(https?:\/\/\S+\/objectives\/live-\d+\.html)/.exec(text)?.[1] ?? '',
        recent: lines.map(line => /^\s*(\d+) min ago: (\S+)/.exec(line)).filter(Boolean)
            .map(m => ({ age_min: Number(m[1]), name: m[2] })),
      } : (/No objective yet/.test(text) ? { count: 0 } : null),
    };
  }

  // Description of a tlspuffin task for the board, the task page and the history (see plugins.js DescribeTask):
  //   title:  "Perf@dcf9ff #453 [TLS:Mapper] reduce …" for a default name ("Performance - <commit>"), or the custom
  //           name followed by the commit line ("my test · Perf@dcf9ff #453 …"; the type is unknown then)
  //   commit: the commit line without prefix, shown instead of the COMMIT_ID argument
  //   search: the hover of the commit line (full id, PR, date, whole message), for the search of the history
  // The commit comes from the COMMIT_ID argument, or from the task name (the history only has the name).
  async describeTask(task) {
    const fromArgs = (task?.args ?? []).find(arg => arg.key === 'COMMIT_ID')?.value;
    const sha = /^[0-9a-f]{7,40}$/i.test(fromArgs ?? '') ? fromArgs : /\b[0-9a-f]{40}\b/i.exec(task?.name ?? '')?.[0];
    if (!sha) return null;
    const gitRestApi = new URL(this.#config.commitsUrl).origin;
    const desc = (await resolveCommits(gitRestApi, 'tlspuffin', [sha])).get(sha);
    if (!desc || desc.kind === 'unknown') return null;
    const { type, custom } = parseTaskName(task?.name ?? '', sha);
    // custom names: the type from the launcher settings, else the job type (board: job_type, history: type)
    const jobType = task?.launcher?.custom?.jobType ?? task?.job_type ?? task?.type;
    const prefix = type || JOB_TYPE_PREFIXES[jobType] || '';
    const title = commitLineHTML(desc, { prefix, custom });
    const holder = document.createElement('div');
    holder.innerHTML = title;
    return {
      custom,
      title,
      commit: commitLineHTML(desc, { max: 80 }),
      search: holder.querySelector('.commit-line')?.getAttribute('title') ?? '',
      // how the board shows the arguments: the commit as its commit line (not repeated when the title shows it), the
      // package alone, the compat warning on its own line
      args: {
        COMMIT_ID: { commitLine: true, inTitle: true },
        PACKAGE: { bare: true },
        COMPAT_WARNING: { level: 'warning', label: 'compat' },
      },
    };
  }

  // ── Restore from a previous task's launcher.custom ──────────────────────────

  #applyCustom(custom) {
    if (custom.jobType) {
      const input = this.#overlay.querySelector(`#jl-chip-${CSS.escape(custom.jobType)}`);
      if (input) {
        input.checked = true;
        input.dispatchEvent(new Event('change'));
      }
    }

    if (custom.commit) {
      const item = this.#data.all.find(i => i.id === custom.commit) ?? null;
      this.#selectedCommit = item;
      this.#commitInput.value = item ? item.id.slice(0, 14) : custom.commit;
      this.#updateCommitInfo(item);
    }

    if (custom.package) this.#packageListInput.value = custom.package;

    if (custom.vendorImpl) {
      this.#vendorImpl = custom.vendorImpl;
      const implInput = this.#overlay.querySelector(`#jl-impl-${CSS.escape(custom.vendorImpl)}`);
      if (implInput) implInput.checked = true;
      this.#updateVendorAppearance();
      this.#updateVendorOptions();
    }
    if (custom.vendor)     this.#vendorListInput.value  = custom.vendor;
    if (custom.features)   this.#featuresInput.value    = custom.features;
    if (custom.parameters) this.#parametersInput.value  = custom.parameters;
    if (custom.campaignId) this.#campaignIdInput.value  = custom.campaignId;

    if (custom.timeout) {
      this.#timeoutModified = true;
      this.#timeoutDayInput.value = String(custom.timeout.d ?? 0);
      this.#timeoutInput.value    = String(custom.timeout.h ?? 0);
      this.#timeoutMinInput.value = String(custom.timeout.m ?? 0);
    }
    if (custom.nbAttempts != null) this.#nbAttemptsInput.value = String(custom.nbAttempts);
    if (custom.nbCore     != null) this.#nbCoreInput.value     = String(custom.nbCore);
    if (custom.memMax     != null) this.#memMaxInput.value     = String(custom.memMax);
    if (custom.smt        != null) this.#smtSelect.value       = custom.smt;

    if (custom.name) {
      this.#taskNameInput.value = custom.name;
      this.#titleModified = true;
    }
    if (custom.customBenchmark) {
      this.#validate();   // the commit's catalogue and presets first
      this.#custom.restore(custom.customBenchmark);
    }

    this.#trackTemplateEdits();
    this.#validate();
  }

  // Launcher pre-filled from a task (relaunch as template): a field changed from the task's setting is outlined
  #templateInputs() {
    return [this.#commitInput, this.#packageListInput, this.#taskNameInput, this.#vendorListInput, this.#featuresInput,
      this.#parametersInput, this.#campaignIdInput, this.#timeoutDayInput, this.#timeoutInput, this.#timeoutMinInput,
      this.#nbAttemptsInput, this.#nbCoreInput, this.#memMaxInput, this.#smtSelect]
        // a ListInput widget: its text field
        .map(input => (input instanceof HTMLElement) ? input : input?.input)
        .filter(input => input instanceof HTMLElement);
  }

  #trackTemplateEdits() {
    for (const input of this.#templateInputs()) {
      input.dataset.template = input.value;
      input.classList.remove('jl-edited');
      if (!input.dataset.trackEdits) {
        input.dataset.trackEdits = '1';
        input.addEventListener('input', () => {
          if (input.dataset.template !== undefined) input.classList.toggle('jl-edited', input.value !== input.dataset.template);
        });
      }
    }
  }

  // ── Build DOM ─────────────────────────────────────────────────────────────

  #buildDOM() {
    this.#overlay = this.#el('div', 'jl-overlay');
    const modal = this.#el('div', 'jl-modal');
    this.#modal = modal;
    modal.addEventListener('click', e => e.stopPropagation());
    this.#overlay.addEventListener('mousedown', () => {
      if (this.#tablistEl?.classList.contains('open'))
        this.#skipNextModalClose = true;
    });
    this.#overlay.addEventListener('click', () => {
      if (this.#skipNextModalClose) { this.#skipNextModalClose = false; return; }
      this.close();
    });
    modal.appendChild(this.#buildHeader());
    modal.appendChild(this.#buildBody());
    this.#overlay.appendChild(modal);
    document.body.appendChild(this.#overlay);
  }

  #buildHeader() {
    const hdr = this.#el('div', 'jl-header');
    this.#taskNameInput = this.#el('input', 'jl-task-name');
    this.#taskNameInput.type = 'text';
    this.#taskNameInput.placeholder = 'New Task';
    this.#taskNameInput.spellcheck = false;
    this.#taskNameInput.autocomplete = 'off';
    this.#taskNameInput.addEventListener('input', () => { this.#titleModified = true; });
    this.#taskNameInput.dataset.help = 'tlspuffin.name';
    const editIcon = this.#el('span', 'jl-edit-icon');
    editIcon.textContent = '✏️';
    const closeBtn = this.#el('button', 'jl-close');
    closeBtn.textContent = '×';
    closeBtn.title = 'Close';
    closeBtn.addEventListener('click', () => this.close());
    hdr.append(editIcon, this.#taskNameInput, closeBtn);
    return hdr;
  }

  #buildBody() {
    const body = this.#el('div', 'jl-body');

    // ── Username ──
    const userSection = this.#el('div', 'jl-field-row');
    const userLabel = this.#el('span', 'jl-label');
    userLabel.textContent = 'User';
    userLabel.dataset.help = 'tlspuffin.user';
    this.#usernameInput = this.#el('input', 'jl-commit-input');
    this.#usernameInput.type = 'text';
    this.#usernameInput.placeholder = 'your name';
    this.#usernameInput.spellcheck = false;
    this.#usernameInput.autocomplete = 'off';
    this.#usernameInput.value = localStorage.getItem('jl-username') ?? '';
    this.#usernameInput.addEventListener('input', () => {
      this.#rejectInput(this.#usernameInput);
      localStorage.setItem('jl-username', this.#usernameInput.value.trim());
      this.#refreshCampaignPlaceholder();
      this.#validate();
    });
    userSection.append(userLabel, this.#usernameInput);
    body.appendChild(userSection);

    // ── Job type chips ──
    const chipSection = this.#el('div');
    const chipLabel = this.#el('span', 'jl-label');
    chipLabel.textContent = 'Job type';
    chipLabel.dataset.help = 'tlspuffin.jobtype';
    chipSection.append(chipLabel, this.#buildChips());
    body.appendChild(chipSection);

    // ── Commit ──
    const commitSection = this.#el('div');
    const commitLabel = this.#el('span', 'jl-label');
    commitLabel.textContent = 'Commit';
    commitLabel.dataset.help = 'tlspuffin.commit';
    this.#commitInput = this.#el('input', 'jl-commit-input');
    this.#commitInput.type = 'text';
    this.#commitInput.placeholder = 'Type a hash or pick from the list…';
    this.#commitInput.autocomplete = 'off';
    this.#commitInput.spellcheck = false;
    this.#commitInput.addEventListener('input', () => {
      this.#selectedCommit = null;
      this.#updateCommitInfo(null);
      const q = this.#commitInput.value.trim();
      this.#applyFilter(q);
      this.#scrollToMatch(q);
      this.#autoUpdateTitle();
      this.#validate();
    });
    this.#commitInput.addEventListener('focus', () => this.#openTablist());
    this.#commitInput.addEventListener('blur',  () => this.#closeTablist());

    const clearBtn = this.#el('button', 'jl-icon-btn');
    clearBtn.type  = 'button';
    clearBtn.dataset.help = 'tlspuffin.clear';
    clearBtn.textContent = '🧹';
    clearBtn.addEventListener('mousedown', e => e.preventDefault());
    clearBtn.addEventListener('click', () => this.#clearCommit());

    this.#refreshBtn = this.#el('button', 'jl-icon-btn', 'jl-refresh-btn');
    this.#refreshBtn.type  = 'button';
    this.#refreshBtn.title = 'Refresh commit list';
    this.#refreshBtn.textContent = '↻';
    this.#refreshBtn.addEventListener('mousedown', e => e.preventDefault());
    this.#refreshBtn.addEventListener('click', () => this.#refreshCommits());

    const inputWrap = this.#el('div', 'jl-commit-input-wrap');
    inputWrap.append(this.#commitInput, this.#refreshBtn);

    this.#commitInputRowEl = this.#el('div', 'jl-commit-input-row');
    this.#commitInputRowEl.append(clearBtn, inputWrap);

    this.#commitInfoEl = this.#el('div', 'jl-commit-info');
    const commitWrapper = this.#el('div', 'jl-commit-wrapper');
    commitWrapper.append(this.#commitInputRowEl, this.#buildTablist());
    commitSection.append(commitLabel, commitWrapper, this.#commitInfoEl);
    body.appendChild(commitSection);

    // ── Package (only for job types that declare a "package" list) ──
    this.#packageRow = this.#el('div', 'jl-field-row', 'jl-package-row');
    const packageLabel = this.#el('span', 'jl-label');
    packageLabel.textContent = 'Package';
    packageLabel.dataset.help = 'tlspuffin.package';
    this.#packageListInput = new ListInput(
      () => this.#packageOptions,
      () => { this.#updateVendorOptions(); this.#validate(); },
      'jl',
    );
    this.#packageListInput.placeholder = 'e.g. tlspuffin';
    this.#packageRow.append(packageLabel, this.#packageListInput.node);
    body.appendChild(this.#packageRow);

    // ── Timeout (campaign jobs, plus any job type that declares "timeout": true) ──
    this.#timeoutSection = this.#el('div', 'jl-field-row', 'jl-timeout-section');
    const timeoutLabel = this.#el('span', 'jl-label');
    timeoutLabel.textContent = 'Timeout';
    timeoutLabel.dataset.help = 'tlspuffin.timeout';
    this.#timeoutSection.append(timeoutLabel, this.#buildTimeout());
    body.appendChild(this.#timeoutSection);

    // ── CPU sharing (every job type): how the scheduler chooses the CPUs of each run (the task's smt_mode, sent as update_task) ──
    const smtRow = this.#smtRow = this.#el('div', 'jl-field-row');
    const smtLabel = this.#el('span', 'jl-label');
    smtLabel.textContent = 'CPU sharing';
    this.#smtSelect = this.#el('select', 'jl-select');
    for (const [value, text] of [
      ['', 'default: whole physical cores, shared within the run'],
      ['pairs', 'whole physical cores, asked explicitly (kept if the default changes)'],
      ['one', 'one client per physical core (twice the CPUs)'],
      ['any', 'logical CPUs, as before (to reproduce older runs)'],
    ]) {
      const option = document.createElement('option');
      option.value = value;
      option.textContent = text;
      this.#smtSelect.appendChild(option);
    }
    this.#smtSelect.title = 'The machine has 2 hardware threads per physical core: a fuzzer client runs slower when the other '
        + 'thread of its core is busy. Default: each run gets whole physical cores, its clients share them only with each '
        + 'other (the same for every run: comparable). One client per core: each client alone on its core (faster per '
        + 'client, closest to a machine running nothing else), the other threads reserved and idle. Logical CPUs: as '
        + 'before 2026-10-09, two runs may share a physical core. Runs of different modes are not comparable for speed.';
    // a job whose runs need their own CPU sharing declares it (jobsconfig.json "cpu_sharing"): the choice does not apply
    this.#smtNote = this.#el('div', 'jl-smt-note');
    const smtField = this.#el('div', 'jl-smt-field');
    smtField.append(this.#smtSelect, this.#smtNote);
    smtRow.append(smtLabel, smtField);
    body.appendChild(smtRow);

    // ── Campaign-only fields ──
    this.#campaignExtra = this.#el('div', 'jl-campaign-extra');
    this.#campaignExtra.append(this.#buildCampaignFields());
    body.appendChild(this.#campaignExtra);

    // ── Custom Vuln benchmark (job types with "custom_benchmark": true) ──
    this.#custom = new CustomBenchmark({
      gitOrigin: new URL(this.#config.commitsUrl).origin, onChange: () => { this.#autoUpdateTitle(); this.#validate(); },
      // the fields of the launcher a custom benchmark keeps with its own: its timeout and CPU sharing
      settings: {
        get: () => ({
          timeout: { d: parseInt(this.#timeoutDayInput.value, 10) || 0, h: parseInt(this.#timeoutInput.value, 10) || 0,
                     m: parseInt(this.#timeoutMinInput.value, 10) || 0 },
          smt: this.#smtSelect.value,
        }),
        // a timeout given is kept like one typed (a change of job type does not reset it); none (a benchmark saved
        // before the launcher kept it): the one set here when it was set (typed, or the task's for "New task…"),
        // else the job's default, and a note saying which
        set: ({ timeout, smt } = {}) => {
          let note = '';
          const shown = () => `${this.#timeoutDayInput.value !== '0' ? `${this.#timeoutDayInput.value} d ` : ''}${this.#timeoutInput.value} h ${String(this.#timeoutMinInput.value).padStart(2, '0')}`;
          if (timeout) {
            this.#timeoutDayInput.value = String(timeout.d ?? 0);
            this.#timeoutInput.value = String(timeout.h ?? 0);
            this.#timeoutMinInput.value = String(timeout.m ?? 0);
            this.#timeoutModified = true;
          } else if (this.#timeoutModified) {
            note = `saved without a timeout: the one set here is kept (${shown()}); Save again to keep it with the benchmark`;
          } else {
            this.#applyTimeoutDefault(this.#jobDefs.find(j => j.value === this.#selectedType));
            note = `saved without a timeout: the job's default (${shown()}) is set; Save again to keep one with the benchmark`;
          }
          if (typeof smt === 'string' && [...this.#smtSelect.options].some(o => o.value === smt)) this.#smtSelect.value = smt;
          this.#validate();
          return note;
        },
      },
    });
    // its help on its own marker: on the whole panel it answered every hover inside, placed against the panel
    this.#custom.helpAnchor.dataset.help = 'tlspuffin.custom';
    body.appendChild(this.#custom.node);

    // ── Separator + Launch ──
    body.appendChild(this.#el('hr', 'jl-sep'));

    this.#confirmUnknownEl = this.#el('div', 'jl-confirm-unknown');
    this.#confirmUnknownEl.dataset.help = 'tlspuffin.unknown';
    this.#confirmUnknownCheck = this.#el('input');
    this.#confirmUnknownCheck.type = 'checkbox';
    this.#confirmUnknownCheck.id = 'jl-confirm-unknown-check';
    this.#confirmUnknownCheck.addEventListener('change', () => this.#validate());
    const confirmLabel = this.#el('label');
    confirmLabel.htmlFor = 'jl-confirm-unknown-check';
    confirmLabel.textContent = 'Unknown commit — launch anyway';
    this.#confirmUnknownEl.append(this.#confirmUnknownCheck, confirmLabel);
    body.appendChild(this.#confirmUnknownEl);

    this.#launchBtn = this.#el('button', 'jl-launch-btn');
    this.#launchBtn.textContent = 'Launch Task';
    this.#launchBtn.disabled = true;
    this.#launchBtn.addEventListener('click', () => this.#onLaunch());
    body.appendChild(this.#launchBtn);

    this.#toast = this.#el('div', 'jl-toast');
    this.#toast.title = 'Click to close';
    this.#toast.addEventListener('click', () => { this.#toast.className = 'jl-toast'; });
    body.appendChild(this.#toast);

    return body;
  }

  #buildChips() {
    this.#chipsWrap = this.#el('div', 'jl-chips');
    return this.#chipsWrap;
  }

  #populateChips() {
    this.#chipsWrap.innerHTML = '';
    for (const job of this.#jobDefs) {
      const input = this.#el('input', 'jl-chip-input');
      input.type  = 'radio';
      input.name  = 'jl-job-type';
      input.id    = `jl-chip-${job.value}`;
      input.value = job.value;
      input.addEventListener('change', () => {
        this.#selectedType = job.value;
        this.#campaignExtra.classList.toggle('visible', !!job.campaign);
        this.#custom.show(!!job.custom_benchmark);
        this.#placeSettings(!!job.custom_benchmark);
        this.#modal.classList.toggle('jl-wide', !!job.custom_benchmark);
        this.#timeoutSection.classList.toggle('visible', !!job.campaign || !!job.timeout);
        const timeoutJob = job.timeout ? job
          : this.#jobDefs.find(j => job.composite?.includes(j.value) && j.timeout);
        this.#applyTimeoutDefault(timeoutJob ?? job);
        this.#updatePackageOptions(job);
        this.#updateSmtNote(job);
        this.#autoUpdateTitle();
        this.#validate();
      });
      const lbl = this.#el('label');
      lbl.htmlFor = `jl-chip-${job.value}`;
      lbl.style.setProperty('--jl-chip-color', job.color ?? '#888');
      const dot = this.#el('span', 'jl-dot');
      lbl.append(dot, ' ' + job.label);
      this.#chipsWrap.append(input, lbl);
    }
  }

  // the Timeout and CPU sharing rows: for a custom benchmark, in its panel below its saved benchmarks (what a saved
  // benchmark keeps, shown once a commit is chosen); for the other jobs, in their own place, before the campaign fields
  #placeSettings(custom) {
    if (custom) {
      this.#custom.timeoutSlot.append(this.#timeoutSection);
      this.#custom.sharingSlot.append(this.#smtRow);
    } else if (this.#timeoutSection.parentElement !== this.#campaignExtra.parentElement) {
      this.#campaignExtra.before(this.#timeoutSection, this.#smtRow);
    }
  }

  // CPU sharing of the jobs that fix their own (Perf: twin): the choice disabled, or for the other jobs of a composite
  #updateSmtNote(job) {
    const jobs = job?.composite?.length ? job.composite.map(v => this.#jobDefs.find(j => j.value === v)).filter(Boolean) : [job];
    const fixed = jobs.filter(j => j?.cpu_sharing);
    // (hidden: the note says what the runs get; disabled: not recorded with the task)
    this.#smtSelect.disabled = this.#smtSelect.hidden = fixed.length > 0 && fixed.length === jobs.length;
    this.#smtNote.textContent = fixed.map(j => `${j.label}: ${j.cpu_sharing}, fixed by the job`
        + (fixed.length < jobs.length ? ' (the choice applies to the others)' : '')).join(' · ');
  }

  #updatePackageOptions(job) {
    this.#packageOptions = Array.isArray(job?.package) ? job.package : [];
    this.#packageRow.classList.toggle('visible', this.#packageOptions.length > 0);
    this.#packageListInput.value = this.#packageOptions[0] ?? '';
    this.#updateVendorOptions();
  }

  #updateVendorOptions() {
    const pkg = this.#packageListInput.value.trim();
    const catalog = this.#vendorCatalog[pkg]?.[this.#vendorImpl] ?? [];
    // <vendor>:latest-asan of each library of the package, first
    const protocol = JobLauncher.#PROTOCOLS[pkg];
    const libs = this.#vendorImpl !== 'c' ? []
        : this.#presetsData?.vendors ? Object.keys(this.#presetsData.vendors).filter(v => !protocol || protocol.test(v))
        : [...new Set(catalog.map(v => v.split(':')[0]))];
    this.#vendorOptions = [...libs.map(v => `${v}:${JobLauncher.#LATEST}`), ...catalog];
  }

  // the vendor of the run: <vendor>:latest-asan resolved at the commit, otherwise the field as typed
  #resolvedVendor() {
    const value = this.#vendorListInput.value.trim();
    const preset = this.#currentPreset();
    return preset?.latest ? `${preset.vendor}:${preset.name}` : value;
  }

  async #loadJobsConfig() {
    try {
      const res = await fetch(this.#config.jobsConfigUrl);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      const json = await res.json();
      this.#jobDefs = json.jobs ?? [];
      this.#vendorCatalog = (json.vendors && typeof json.vendors === 'object') ? json.vendors : {};
      this.#populateChips();
      // the jobs a custom benchmark job offers as built-in benchmarks (Vuln group A and B), named as their tasks
      const builtins = this.#jobDefs.find(j => j.custom_benchmark)?.builtin_benchmarks ?? [];
      this.#custom.setBuiltins(builtins.map(v => this.#jobDefs.find(j => j.value === v)).filter(Boolean), JOB_TYPE_PREFIXES);
    } catch (err) {
      console.warn('[JobLauncher] failed to load jobs config:', err);
    }
  }

  #buildTablist() {
    this.#tablistEl = this.#el('div', 'jl-dropdown');
    this.#listEl = this.#el('div', 'jl-list');
    this.#tablistEl.appendChild(this.#listEl);

    // prevent blur on commit input when interacting with the tablist
    this.#tablistEl.addEventListener('mousedown', e => e.preventDefault());
    this.#tablistEl.addEventListener('wheel', e => {
      e.preventDefault();
      this.#listEl.scrollTop += e.deltaY;
    }, { passive: false });

    const footer = this.#el('div', 'jl-tabs-footer');
    footer.dataset.help = 'tlspuffin.tabs';
    const tabs = [
      { key: 'dev',     label: 'main/dev' },
      { key: 'pr_open', label: 'PR' },
      { key: 'pr',      label: 'branches' },
      { key: 'all',     label: 'All' },
    ];
    for (const t of tabs) {
      const btn = this.#el('button', 'jl-tab-btn');
      btn.textContent = t.label;
      btn.type = 'button';
      if (t.key === this.#activeTab) btn.classList.add('active');
      btn.addEventListener('click', () => {
        this.#activeTab = t.key;
        Object.values(this.#tabBtns).forEach(b => b.classList.remove('active'));
        btn.classList.add('active');
        this.#renderList();
        this.#applyFilter(this.#commitInput.value.trim());
        this.#updateRefreshBtnStyle();
      });
      this.#tabBtns[t.key] = btn;
      footer.appendChild(btn);
    }
    this.#tablistEl.appendChild(footer);
    return this.#tablistEl;
  }

  #openTablist() {
    const rect = this.#commitInputRowEl.getBoundingClientRect();
    this.#tablistEl.style.top   = (rect.bottom + 4) + 'px';
    this.#tablistEl.style.left  = rect.left + 'px';
    this.#tablistEl.style.width = rect.width + 'px';
    this.#tablistEl.classList.add('open');
    this.#refreshBtn.classList.add('visible');
    this.#updateRefreshBtnStyle();
  }
  #closeTablist() {
    if (this.#isLoading) return;
    this.#tablistEl.classList.remove('open');
    this.#refreshBtn.classList.remove('visible');
  }

  #buildTimeout() {
    const row = this.#el('div', 'jl-timeout-row');

    this.#timeoutDayInput = this.#el('input', 'jl-timeout-input');
    this.#timeoutDayInput.type = 'number';
    this.#timeoutDayInput.min = '0';
    this.#timeoutDayInput.step = '1';
    this.#timeoutDayInput.value = '0';
    const unitD = this.#el('span', 'jl-timeout-unit');
    unitD.textContent = 'd';

    this.#timeoutInput = this.#el('input', 'jl-timeout-input');
    this.#timeoutInput.type = 'number';
    this.#timeoutInput.min = '0';
    this.#timeoutInput.max = '23';
    this.#timeoutInput.step = '1';
    this.#timeoutInput.value = '3';
    const unitH = this.#el('span', 'jl-timeout-unit');
    unitH.textContent = 'h';

    this.#timeoutMinInput = this.#el('input', 'jl-timeout-input');
    this.#timeoutMinInput.type = 'number';
    this.#timeoutMinInput.min = '0';
    this.#timeoutMinInput.max = '59';
    this.#timeoutMinInput.step = '1';
    this.#timeoutMinInput.value = '0';
    const unitM = this.#el('span', 'jl-timeout-unit');
    unitM.textContent = 'min';

    for (const inp of [this.#timeoutDayInput, this.#timeoutInput, this.#timeoutMinInput]) {
      inp.addEventListener('input', () => { this.#timeoutModified = true; });
    }

    row.append(this.#timeoutDayInput, unitD, this.#timeoutInput, unitH, this.#timeoutMinInput, unitM);
    return row;
  }

  #applyTimeoutDefault(job) {
    if (this.#timeoutModified) return;
    const def = job?.timeout_default ?? {};
    this.#timeoutDayInput.value = String(def.d ?? 0);
    this.#timeoutInput.value    = String(def.h ?? 3);
    this.#timeoutMinInput.value = String(def.m ?? 0);
  }

  #buildCampaignFields() {
    const wrap = this.#el('div', 'jl-campaign-fields');

    const campaignIdRow = this.#el('div', 'jl-field-row');
    const campaignIdLabel = this.#el('span', 'jl-label');
    campaignIdLabel.textContent = 'Campaign ID';
    campaignIdLabel.dataset.help = 'tlspuffin.campaignid';
    this.#campaignIdInput = this.#el('input', 'jl-commit-input');
    this.#campaignIdInput.type = 'text';
    // optional: empty = camp-<user>-<date>-<time> (the folder of the campaign's results, one per launch)
    this.#campaignIdInput.placeholder = this.#defaultCampaignId();
    this.#campaignIdInput.spellcheck = false;
    this.#campaignIdInput.autocomplete = 'off';
    this.#campaignIdInput.addEventListener('input', () => {
      this.#rejectInput(this.#campaignIdInput, /[^a-zA-Z0-9_@-]/g);
      this.#autoUpdateTitle();
      this.#validate();
    });
    campaignIdRow.append(campaignIdLabel, this.#campaignIdInput);

    const implRow = this.#el('div', 'jl-field-row');
    const implLabel = this.#el('span', 'jl-label');
    implLabel.textContent = 'Impl';
    implLabel.dataset.help = 'tlspuffin.impl';
    const implChips = this.#el('div', 'jl-chips');
    for (const impl of [{ value: 'c', label: 'C' }, { value: 'rust', label: 'Rust' }]) {
      const input = this.#el('input', 'jl-chip-input');
      input.type  = 'radio';
      input.name  = 'jl-vendor-impl';
      input.id    = `jl-impl-${impl.value}`;
      input.value   = impl.value;
      input.checked = impl.value === this.#vendorImpl;
      input.addEventListener('change', () => {
        this.#vendorImpl = impl.value;
        // Rust harness: the asan feature selects the ASAN build of the in-tree library; on by default
        if (impl.value === 'rust' && !this.#featuresInput.value.trim()) this.#featuresInput.value = 'asan';
        this.#updateVendorAppearance();
        this.#updateVendorOptions();
        this.#validate();
      });
      const lbl = this.#el('label');
      lbl.htmlFor = `jl-impl-${impl.value}`;
      const dot = this.#el('span', 'jl-dot');
      lbl.append(dot, ' ' + impl.label);
      implChips.append(input, lbl);
    }
    implRow.append(implLabel, implChips);

    const vendorRow = this.#el('div', 'jl-field-row');
    const vendorLabel = this.#el('span', 'jl-label');
    vendorLabel.textContent = 'Vendor';
    vendorLabel.dataset.help = 'tlspuffin.vendor';
    this.#vendorListInput = new ListInput(
      () => this.#vendorOptions,
      () => { this.#validate(); this.#onVendorChange(false); },
      'jl',
    );
    this.#vendorListInput.placeholder = 'e.g. wolfssl:wolfssl540';
    this.#vendorListInput.input.addEventListener('input', () => this.#onVendorChange(false));
    this.#presetBtn = this.#el('button', 'jl-preset-btn');
    this.#presetBtn.type = 'button';
    this.#presetBtn.title = 'Pick a vendor preset among those of the chosen commit (puffin-build/vendors/*/presets.toml)';
    this.#presetBtn.addEventListener('click', () => this.#togglePresetPanel());
    const vendorLine = this.#el('div', 'jl-vendor-line');
    vendorLine.append(this.#vendorListInput.node, this.#presetBtn);
    this.#presetPanel = this.#el('div', 'jl-presets');
    this.#showPresetPanel(true);   // the presets of the commit shown from the start (the picker of builds)
    this.#vendorNote = this.#el('div', 'jl-vendor-note');
    const vendorField = this.#el('div', 'jl-vendor-field');
    vendorField.append(vendorLine, this.#presetPanel, this.#vendorNote);
    vendorRow.append(vendorLabel, vendorField);

    const featRow = this.#el('div', 'jl-field-row');
    const featLabel = this.#el('span', 'jl-label');
    featLabel.textContent = 'Features';
    featLabel.dataset.help = 'tlspuffin.features';
    this.#featuresInput = this.#el('input', 'jl-commit-input');
    this.#featuresInput.type = 'text';
    this.#featuresInput.placeholder = 'e.g. introspection';
    this.#featuresInput.spellcheck = false;
    this.#featuresInput.autocomplete = 'off';
    this.#featuresInput.addEventListener('input', () => {
      const preset = this.#currentPreset();
      if (preset?.asan && !this.#features().includes('asan')) this.#asanRemoved = true;
      this.#updateVendorNote();
    });
    featRow.append(featLabel, this.#featuresInput);

    const paramsRow = this.#el('div', 'jl-field-row');
    const paramsLabel = this.#el('span', 'jl-label');
    paramsLabel.textContent = 'Parameters';
    paramsLabel.dataset.help = 'tlspuffin.parameters';
    this.#parametersInput = this.#el('input', 'jl-commit-input');
    this.#parametersInput.type = 'text';
    this.#parametersInput.placeholder = 'e.g. --put-use-clear';
    this.#parametersInput.spellcheck = false;
    this.#parametersInput.autocomplete = 'off';
    paramsRow.append(paramsLabel, this.#parametersInput);

    const resourcesRow = this.#el('div', 'jl-field-row');
    const resourcesLabel = this.#el('span', 'jl-label');
    resourcesLabel.textContent = 'Resources';

    const attemptsSubLabel = this.#el('span', 'jl-mem-sublabel');
    attemptsSubLabel.textContent = 'Attempts';
    attemptsSubLabel.dataset.help = 'tlspuffin.attempts';
    this.#nbAttemptsInput = this.#el('input', 'jl-timeout-input');
    this.#nbAttemptsInput.type = 'number';
    this.#nbAttemptsInput.min = '1';
    this.#nbAttemptsInput.step = '1';
    this.#nbAttemptsInput.value = '1';

    const coreSubLabel = this.#el('span', 'jl-mem-sublabel');
    coreSubLabel.textContent = 'Cores';
    coreSubLabel.dataset.help = 'tlspuffin.cores';
    this.#nbCoreInput = this.#el('input', 'jl-timeout-input');
    this.#nbCoreInput.type = 'number';
    this.#nbCoreInput.min = '1';
    this.#nbCoreInput.step = '1';
    this.#nbCoreInput.value = '1';

    const memSubLabel = this.#el('span', 'jl-mem-sublabel');
    memSubLabel.textContent = 'Memory';
    memSubLabel.dataset.help = 'tlspuffin.memory';
    this.#memMaxInput = this.#el('input', 'jl-timeout-input');
    this.#memMaxInput.type = 'number';
    this.#memMaxInput.min = '0';
    this.#memMaxInput.step = '256';
    this.#memMaxInput.value = '0';
    const memMaxUnit = this.#el('span', 'jl-timeout-unit');
    memMaxUnit.textContent = 'MB';

    const resourcesInputs = this.#el('div', 'jl-mem-inputs');
    resourcesInputs.append(
      attemptsSubLabel, this.#nbAttemptsInput,
      coreSubLabel, this.#nbCoreInput,
      memSubLabel, this.#memMaxInput, memMaxUnit,
    );
    resourcesRow.append(resourcesLabel, resourcesInputs);

    wrap.append(campaignIdRow, implRow, vendorRow, featRow, paramsRow, resourcesRow);
    return wrap;
  }

  #updateVendorAppearance() {
    const isRust = this.#vendorImpl === 'rust';
    this.#vendorListInput.placeholder = isRust ? 'e.g. wolfssl540' : 'e.g. wolfssl:wolfssl540';
    this.#featuresInput.placeholder = isRust ? 'e.g. asan,introspection' : 'e.g. introspection';
  }

  // ── Load commits ──────────────────────────────────────────────────────────

  async #loadCommits(refreshParam = null) {
    try {
      const url = refreshParam
        ? `${this.#config.commitsUrl}?refresh=${refreshParam}`
        : this.#config.commitsUrl;
      const res = await fetch(url);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      const json = await res.json();

      const commits = json.commits  ?? [];
      const pr      = json.branches ?? [];
      const prOpen  = (json.PR ?? []).filter(p => p.state === 'open');
      this.#prApiInfos = json.PR_API_Infos ?? null;

      this.#data.dev     = commits.filter(c => c.branch === 'dev' || c.branch === 'main');
      this.#data.pr_open = prOpen;
      this.#data.pr      = pr;
      this.#data.all = [
        ...commits,
        ...prOpen.map(p => ({ id: p.id, date: p.date, comment: p.comment, _branch: p.branch })),
        ...pr.map(p    => ({ id: p.id, date: p.date, comment: p.comment, _branch: p.branch })),
      ].sort((a, b) => (b.date > a.date ? 1 : -1));

      this.#renderList();
    } catch (err) {
      console.warn('[JobLauncher] failed to load commits:', err);
      this.#listEl.innerHTML = '';
      const msg = this.#el('div', 'jl-list-empty');
      msg.textContent = 'Failed to load commits.';
      this.#listEl.appendChild(msg);
    }
  }

  // ── Render list ───────────────────────────────────────────────────────────

  #renderList() {
    this.#listEl.innerHTML = '';
    const items = this.#currentItems();

    if (items.length === 0) {
      const msg = this.#el('div', 'jl-list-empty');
      msg.textContent = 'No commits available.';
      this.#listEl.appendChild(msg);
      return;
    }

    for (const item of items) {
      const isPR = this.#activeTab === 'pr' || this.#activeTab === 'pr_open' || item._branch !== undefined;
      const row  = this.#el('div', 'jl-item');
      if (this.#selectedCommit?.id === item.id) row.classList.add('selected');

      // first cell: optional badge + hash stacked
      const hashWrap = this.#el('div', 'jl-item-hash-wrap');
      if (item.branch) {
        const badge = this.#el('span', 'jl-item-badge',
          item.branch === 'main' ? 'jl-branch-main' : 'jl-branch-dev');
        badge.textContent = item.branch;
        hashWrap.appendChild(badge);
      } else if (isPR) {
        const badge = this.#el('span', 'jl-item-badge', 'jl-branch-pr');
        badge.textContent = item.branch ?? item._branch ?? 'pr';
        hashWrap.appendChild(badge);
      }
      const hash = this.#el('span', 'jl-item-hash');
      hash.textContent = item.id.slice(0, 14);
      hashWrap.appendChild(hash);

      const date = this.#el('span', 'jl-item-date');
      date.textContent = item.date;

      const comment = this.#el('span', 'jl-item-comment');
      comment.textContent = item.comment;

      row.append(hashWrap, date, comment);

      row.addEventListener('click', () => {
        this.#selectedCommit = item;
        this.#commitInput.value = item.id.slice(0, 14);
        this.#updateCommitInfo(item);
        this.#listEl.querySelectorAll('.jl-item').forEach(r => r.classList.remove('selected'));
        row.classList.add('selected');
        this.#closeTablist();
        this.#autoUpdateTitle();
        this.#validate();
      });

      this.#listEl.appendChild(row);
    }

    const q = this.#commitInput?.value.trim();
    if (q) this.#scrollToMatch(q);
  }

  #currentItems() {
    switch (this.#activeTab) {
      case 'dev':     return this.#data.dev;
      case 'pr_open': return this.#data.pr_open;
      case 'pr':      return this.#data.pr;
      case 'all':     return this.#data.all;
      default:        return [];
    }
  }

  // ── Commit field actions ──────────────────────────────────────────────────

  #clearCommit() {
    this.#commitInput.value = '';
    this.#selectedCommit    = null;
    this.#updateCommitInfo(null);
    this.#autoUpdateTitle();
    this.#validate();
  }

  async #refreshCommits() {
    const param = this.#activeTab === 'pr_open' ? 'all' : 'local';
    this.#isLoading = true;
    this.#refreshBtn.classList.add('loading');
    this.#tablistEl.classList.add('loading');
    this.#listEl.innerHTML = '';
    this.#listEl.appendChild(this.#el('div', 'jl-list-spinner'));
    try {
      await this.#loadCommits(param);
    } finally {
      this.#isLoading = false;
      this.#refreshBtn.classList.remove('loading');
      this.#tablistEl.classList.remove('loading');
    }
  }

  #updateRefreshBtnStyle() {
    if (!this.#refreshBtn) return;
    const isPR = this.#activeTab === 'pr_open';
    this.#refreshBtn.classList.toggle('jl-refresh-pr', isPR);
    if (isPR && this.#prApiInfos) {
      //const reset = new Date(this.#prApiInfos.apiResetTS * 1000).toLocaleString();
      const resetDate = new Date(this.#prApiInfos.apiResetTS * 1000).toLocaleString(navigator.languages, { 
          month: '2-digit', day: '2-digit',
          hour: '2-digit', minute: '2-digit', hour12: false});
      this.#refreshBtn.title =
        `Refresh PRs (GitHub API)\nCredits remaining: ${this.#prApiInfos.apiRemaining}\nReset: ${resetDate}`;
    } else {
      this.#refreshBtn.title = 'Refresh commit list';
    }
  }

  // ── Scroll to match ───────────────────────────────────────────────────────

  #scrollToMatch(text) {
    if (!text) return;
    const items = this.#currentItems();
    const rows  = this.#listEl.querySelectorAll('.jl-item');
    for (let i = 0; i < items.length; i++) {
      if (items[i].id.startsWith(text)) {
        const row = rows[i];
        if (row) {
          const offset = row.offsetTop
            - this.#listEl.clientHeight / 2
            + row.clientHeight / 2;
          this.#listEl.scrollTop = Math.max(0, offset);
        }
        break;
      }
    }
  }

  // ── Commit info ───────────────────────────────────────────────────────────

  #updateCommitInfo(item) {
    this.#commitInfoEl.innerHTML = '';
    if (!item) { this.#commitInfoEl.classList.remove('visible'); return; }

    const branchName = item.branch ?? item._branch ?? null;
    if (branchName) {
      const cls = branchName === 'main' ? 'jl-branch-main'
                : branchName === 'dev'  ? 'jl-branch-dev'
                : 'jl-branch-pr';
      const badge = this.#el('span', 'jl-item-badge', cls);
      badge.textContent = branchName;
      this.#commitInfoEl.appendChild(badge);
    }

    const msg = this.#el('span', 'jl-commit-info-msg');
    msg.textContent = item.comment;
    const date = this.#el('span', 'jl-commit-info-date');
    date.textContent = item.date;
    this.#commitInfoEl.append(msg, date);
    this.#commitInfoEl.classList.add('visible');
  }

  // ── Filter list ───────────────────────────────────────────────────────────

  #applyFilter(text) {
    const q = text.toLowerCase();
    const rows  = this.#listEl.querySelectorAll('.jl-item');
    const items = this.#currentItems();
    rows.forEach((row, i) => {
      const item = items[i];
      const match = !q
        || item.id.toLowerCase().includes(q)
        || item.comment.toLowerCase().includes(q)
        || (item.branch ?? item._branch ?? '').toLowerCase().includes(q);
      row.style.display = match ? '' : 'none';
    });
  }

  // ── Vendor presets ────────────────────────────────────────────────────────
  // The picker: library (of the protocol of the package: TLS or SSH) → version → variant (plain, asan, perf, CVE
  // presets…), from puffin-build/vendors/*/presets.toml at the chosen commit. A vendor typed by hand that is not a
  // preset there is flagged. ASAN: an ASAN preset gets the asan feature on a commit without tlspuffin 854dbaa11
  // (2024-10-03), which links the ASAN runtime only with it; not on a commit with it: the runtime comes with the
  // preset, and tlspuffin 838bd9588 has no cargo features any more (the job scripts drop an asan feature such a commit
  // does not have). The asan feature with a non-ASAN preset is flagged (before 854dbaa11 it links the ASAN runtime
  // against a library built without ASAN).

  static #ASAN_LINK_DATE = '2024-10-03';
  // protocol of a vendor from its name (libssh, wolfssh…: SSH; OPC UA vendors of other branches apart; the others:
  // TLS), so that a new vendor shows up
  static #OPCUA = /^(open62541|s2opc)/i;
  static #PROTOCOLS = { tlspuffin: { label: 'TLS', test: (v) => !/ssh/i.test(v) && !JobLauncher.#OPCUA.test(v) },
                        sshpuffin: { label: 'SSH', test: (v) => /ssh/i.test(v) } };

  #features() {
    return this.#featuresInput.value.split(/[\s,]+/).filter(Boolean);
  }

  #commitSha() {
    return this.#selectedCommit?.id ?? (/^[0-9a-f]{7,40}$/i.test(this.#commitInput.value.trim()) ? this.#commitInput.value.trim() : null);
  }

  // the preset of the vendor field, when the presets of the commit are known: { vendor, preset } or null
  // <vendor>:latest-asan: the ASAN preset of the vendor's newest release at the commit (latest: true)
  #currentPreset() {
    const [vendor, name] = this.#vendorListInput.value.trim().split(':');
    const presets = this.#presetsData?.vendors?.[vendor];
    if (name === JobLauncher.#LATEST) {
      const latest = presets ? JobLauncher.#latestAsan(presets, this.#presetsData?.latest?.[vendor]) : null;
      return latest ? { vendor, ...latest, latest: true } : null;
    }
    const preset = presets?.find(p => p.name === name);
    return preset ? { vendor, ...preset } : null;
  }

  static #LATEST = 'latest-asan';

  #refreshPresets() {
    const sha = this.#commitSha();
    if (this.#vendorImpl !== 'c' || !sha) {
      this.#presetsData = null;
      this.#presetsFor = null;
      this.#renderPresetPanel();
      this.#updateVendorNote();
      return;
    }
    if (this.#presetsFor === sha) return;
    this.#presetsFor = sha;
    this.#presetsData = null;
    this.#catalogueData = null;
    const origin = new URL(this.#config.commitsUrl).origin;
    if (!this.#presets.has(sha)) {
      this.#presets.set(sha, fetch(`${origin}/api/git/presets/tlspuffin/${sha}`).then(r => r.ok ? r.json() : null).catch(() => null));
    }
    this.#renderPresetPanel();
    this.#presets.get(sha).then(data => {
      if (this.#presetsFor !== sha) return;
      if (!data) this.#presets.delete(sha);  // retried next time
      this.#presetsData = data ?? { error: true };
      this.#updateVendorOptions();
      this.#renderPresetPanel();
      this.#updateVendorNote();
      // the known bugs of the picker: the commit's catalogue, where its mk_vendor builds -only-/-fix-all
      if (!data?.derived) return;
      if (!this.#catalogues.has(sha)) {
        this.#catalogues.set(sha, fetch(`${origin}/api/git/catalogue/tlspuffin/${sha}`).then(r => r.ok ? r.json() : null).catch(() => null));
      }
      this.#catalogues.get(sha).then(catalogue => {
        if (this.#presetsFor !== sha) return;
        if (!catalogue) this.#catalogues.delete(sha);  // retried next time
        this.#catalogueData = catalogue ?? { error: true };
        this.#renderPresetPanel();
        this.#updateVendorNote();
      });
    });
  }

  // the presets panel shown or folded, its button saying which
  #showPresetPanel(open) {
    this.#presetPanel.classList.toggle('open', open);
    this.#presetBtn.classList.toggle('on', open);
    this.#presetBtn.textContent = open ? '－ presets of this commit' : '＋ presets of this commit';
  }

  #togglePresetPanel() {
    const open = !this.#presetPanel.classList.contains('open');
    this.#showPresetPanel(open);
    if (open) {
      this.#presetLib = null;
      this.#refreshPresets();
      this.#renderPresetPanel();
    }
  }

  // name → { base: 'wolfssl540', variant: 'sdos2' | 'plain' }
  static #splitPreset(name) {
    const i = name.indexOf('-');
    return i < 0 ? { base: name, variant: 'plain' } : { base: name.slice(0, i), variant: name.slice(i + 1) };
  }

  // build modifiers of a version (plain, or made of asan, perf, gcov: asan-perf…); any other suffix is a custom
  // library (its own modifications, e.g. a CVE preset)
  static #isModifier(variant) {
    return variant === 'plain' || variant.split('-').every(part => ['asan', 'perf', 'gcov'].includes(part));
  }

  static #compareVersions(a, b) {
    const rank = (v) => /^(master|main)$/.test(v) ? 1 : 0;
    if (rank(a) !== rank(b)) return rank(b) - rank(a);
    return b.localeCompare(a, 'en', { numeric: true });
  }

  // latest-asan of a library: the ASAN preset of its newest release at the commit: the one its presets.toml declares
  // (tlspuffin [library] latest: git_restapi's latest), else the highest version (master/main left out: moving
  // branches; versions whose names do not sort, BoringSSL's 1.1.1g+git.… before 0.20260508.0, need the declared one),
  // or null
  static #latestAsan(presets, latest = null) {
    const asan = presets.filter(p => JobLauncher.#splitPreset(p.name).variant === 'asan' && !/^(master|main)$/.test(p.version));
    const declared = latest ? asan.find(p => p.version === latest) : null;
    return declared ?? asan.sort((a, b) => JobLauncher.#compareVersions(a.version, b.version))[0] ?? null;
  }

  #renderPresetPanel() {
    const panel = this.#presetPanel;
    if (!panel) return;
    this.#presetBtn.hidden = this.#vendorImpl !== 'c';
    if (!panel.classList.contains('open')) return;
    panel.innerHTML = '';
    const status = (text) => { const el = this.#el('div', 'jl-presets-status'); el.textContent = text; panel.appendChild(el); };
    if (!this.#commitSha()) return status('Choose a commit first.');
    const data = this.#presetsData;
    if (!data) return status('Loading the presets of this commit…');
    if (data.error) return status('The presets could not be read (git_restapi). Type the vendor.');
    if (data.format === 'none') return status('No presets file at this commit (puffin-build/vendors/*/presets.toml, tlspuffin since autumn 2024): type the vendor.');

    const pkg = this.#packageListInput.value.trim() || 'tlspuffin';
    const protocol = JobLauncher.#PROTOCOLS[pkg];
    const vendors = Object.keys(data.vendors).filter(v => !protocol || protocol.test(v));
    const current = this.#currentPreset();
    const [typedVendor] = this.#vendorListInput.value.trim().split(':');
    const lib = this.#presetLib ?? (vendors.includes(typedVendor) ? typedVendor : vendors[0]);
    const currentSplit = current ? JobLauncher.#splitPreset(current.name) : null;

    const row = (label, chips) => {
      const line = this.#el('div', 'jl-presets-row');
      const title = this.#el('span', 'jl-presets-label');
      title.textContent = label;
      const list = this.#el('div', 'jl-presets-chips');
      list.append(...chips);
      line.append(title, list);
      panel.appendChild(line);
    };
    const chip = (text, on, title, onClick, extra = '') => {
      const button = this.#el('button', 'jl-preset-chip', ...(on ? ['on'] : []), ...extra.split(' ').filter(Boolean));
      button.type = 'button';
      button.textContent = text;
      button.title = title;
      button.addEventListener('click', onClick);
      return button;
    };

    row(protocol ? protocol.label : 'Library', vendors.map(v => chip(
        libraryName(v), v === lib,
        `${data.vendors[v].length} presets at this commit: ${data.vendors[v].map(p => p.name).join(', ')}`,
        () => { this.#presetLib = v; this.#renderPresetPanel(); })));

    // a commit whose puffin-build has the names of builds: the picker of builds
    if (data.names && Versions(data.vendors[lib] ?? []).length) return this.#renderComposer(panel, data, lib, row, chip);

    // a preset is a build modifier of a version (plain, asan, perf, asan-perf) or a custom library: a version with
    // its own modifications (CVE presets such as buf, heap, sdos2), listed apart
    const presets = data.vendors[lib] ?? [];
    const bases = new Map();
    const custom = [];
    for (const preset of presets) {
      const { base, variant } = JobLauncher.#splitPreset(preset.name);
      if (!JobLauncher.#isModifier(variant)) {
        custom.push({ base, variant, preset });
        continue;
      }
      if (!bases.has(base)) bases.set(base, { version: preset.version || base, variants: [] });
      bases.get(base).variants.push({ variant, preset });
    }
    const ordered = [...bases.entries()].sort((a, b) => JobLauncher.#compareVersions(a[1].version, b[1].version));
    const isCustom = !!current && current.vendor === lib && !JobLauncher.#isModifier(currentSplit.variant);
    const shownBase = (current && current.vendor === lib && !isCustom) ? currentSplit.base : null;
    const pick = (preset) => {
      this.#vendorListInput.value = `${lib}:${preset.name}`;
      this.#onVendorChange(true);
      this.#validate();
      this.#renderPresetPanel();
    };
    const describe = (preset) => `${preset.name}${preset.asan ? ' · ASAN' : ''}`
        + (preset.fix.length ? ' · patches ' + preset.fix.join(', ') : ' · no patch')
        + (preset.postauth === false ? ' · postauth off' : '');
    const latest = JobLauncher.#latestAsan(presets, data.latest?.[lib]);
    const latestOn = !!current?.latest && current.vendor === lib;
    const latestChip = latest ? [chip(`latest-asan · ${latest.version}`, latestOn,
        `${lib}:latest-asan, the newest release of ${libraryName(lib)} at the commit, with ASAN `
        + `(here ${latest.name}); resolved at launch, so a relaunch on another commit takes its latest. `
        + 'The default for fuzzing the latest version.',
        () => pick({ ...latest, name: JobLauncher.#LATEST }), 'latest')] : [];
    row('Version', [...latestChip, ...ordered.map(([base, info]) => chip(info.version, base === shownBase && !latestOn, base, () => {
      const plain = info.variants.find(v => v.variant === 'plain') ?? info.variants[0];
      pick(plain.preset);
    }))]);
    if (shownBase && bases.has(shownBase) && !latestOn) {
      const order = (v) => v === 'plain' ? 0 : v.split('-').length;
      const variants = [...bases.get(shownBase).variants].sort((a, b) => order(a.variant) - order(b.variant) || a.variant.localeCompare(b.variant));
      row('Modifier', variants.map(({ variant, preset }) => chip(variant, preset.name === current.name, describe(preset),
          () => pick(preset), preset.asan ? 'asan' : '')));
    }
    if (custom.length) {
      custom.sort((a, b) => JobLauncher.#compareVersions(a.preset.version, b.preset.version) || a.variant.localeCompare(b.variant));
      row('Custom', custom.map(({ variant, preset }) => chip(`${variant} ${preset.version}`, isCustom && preset.name === current.name,
          describe(preset), () => pick(preset), preset.asan ? 'cve asan' : 'cve')));
    }
    if (current) {
      const info = this.#el('div', 'jl-presets-info');
      // its label (VendorLabel), the vendor as written in its tooltip
      const vendor = `${current.vendor}:${current.name}`;
      info.innerHTML = `<b title="${esc(current.latest ? `${current.vendor}:${JobLauncher.#LATEST} → ${vendor}` : vendor)}">`
        + `${esc(VendorLabel(vendor, current))}</b>${current.latest ? ' (latest release)' : ''}${current.asan ? '' : ' · no ASan'}`
        + (current.fix.length ? ` · patches ${current.fix.join(', ')}` : ' · no patch')
        + (current.postauth === false ? ' · postauth off' : '');
      panel.appendChild(info);
    }
  }

  // ── The picker of builds ──────────────────────────────────────────────────────────────────────────────────────
  // At a commit whose puffin-build has the names of builds (git_restapi's names: tlspuffin 54b07f490 on), a build is
  // composed from its version, its modifiers (presets.toml's [modifiers]; ASan on by default) and a catalogue part (as
  // released, fix-all, only <bug>, by its alias when it has one: where mk_vendor builds them, git_restapi's derived),
  // and the field gets its name in puffin-build's short form (wolfssl:5.4.0,asan,only-HEAP: buildname.js, checked
  // against mk_vendor). The aliases of presets.toml are listed apart, each with what it is. A name typed in the field is
  // read back (Parse), so the picker shows it.

  static #ASAN_DEFAULT = true;   // the picker's ASan when nothing says otherwise: campaigns fuzz with ASan

  // what the picker shows of the vendor field for a library: { latest, alias, version, options, part, defaults }
  // (version null: nothing chosen for it yet)
  #composerState(lib, data) {
    const presets = data.vendors?.[lib] ?? [];
    const modifiers = data.modifiers?.[lib] ?? {};
    const defaults = Object.fromEntries(Object.entries(modifiers).map(([m, d]) => [m, !!d.default]));
    const fresh = { ...defaults, ...('asan' in modifiers ? { asan: JobLauncher.#ASAN_DEFAULT } : {}) };
    const state = { latest: false, alias: null, version: null, options: fresh, part: null, defaults };
    const value = this.#vendorListInput.value.trim();
    const colon = value.indexOf(':');
    if (colon < 0 || value.slice(0, colon) !== lib) return state;
    const name = value.slice(colon + 1);
    if (name === JobLauncher.#LATEST) {
      const latest = JobLauncher.#latestAsan(presets, data.latest?.[lib]);
      return { ...state, latest: true, version: latest?.version ?? null, options: { ...defaults, asan: true } };
    }
    const entries = this.#catalogueData?.vendors?.[lib]?.entries ?? null;
    const parsed = Parse(name, { presets, modifiers, entries });
    const preset = parsed.preset ? presets.find(p => p.name === parsed.preset) : null;
    // a preset's own options (presets.toml: asan, sancov, postauth), those of the modifiers this vendor has
    const ofPreset = preset ? Object.fromEntries(['asan', 'sancov', 'postauth'].filter(m => m in modifiers && m in preset)
        .map(m => [m, !!preset[m]])) : {};
    // an alias, with modifiers or not (wolfssl540-heap,gcov): the alias and its own options, those written over them
    // gcov implies no-sancov (a gcov build measures coverage, it is not fuzzed): sancov shown off, as built
    const built = options => (options.gcov && 'sancov' in options ? { ...options, sancov: false } : options);
    if (preset?.kind === 'alias' && !parsed.part) {
      const aliasOptions = { ...defaults, ...ofPreset };
      return { ...state, alias: preset.name, aliasOptions, version: preset.version, options: built({ ...aliasOptions, ...parsed.options }) };
    }
    // only-<bug> brings what the bug needs (its options, ASan), unless the name says otherwise, as Parse reads it
    // (implies): not after a preset followed by modifiers in the form of slugs (wolfssl540-only-HEAP); after a preset
    // and a comma, it does (wolfssl540,only-HEAP is built with ASan)
    const bugs = parsed.part?.bugs ?? [];
    const implied = parsed.implies ? Object.assign({}, ...bugs.map(id => Needs(entries?.[id]))) : {};
    const part = !parsed.part ? null : parsed.part.kind === 'fix-all' ? { kind: 'fix-all' }
        : { kind: parsed.part.kind, bug: bugs.map(id => bugName(id, entries?.[id])).join('+') || name.split(/[-,]only-|[-,]fix-/).pop() };
    return { ...state, version: parsed.version, part, alone: parsed.alone,
             options: built({ ...defaults, ...ofPreset, ...implied, ...parsed.options }) };
  }

  // the field from what the picker chose: <vendor>:latest-asan for the latest release as it is (resolved at launch),
  // else the composed name, the version written out
  #setComposed(lib, data, next) {
    const asLatest = next.latest && !next.part
        && Object.entries(next.options).every(([m, on]) => on === (m === 'asan' ? true : !!next.defaults[m]));
    let value;
    if (next.alias) value = `${lib}:${Compose({ version: next.alias, modifiers: next.options, defaults: next.aliasOptions ?? next.options })}`;
    else if (asLatest) value = `${lib}:${JobLauncher.#LATEST}`;
    else if (next.version) value = `${lib}:${Compose({ version: next.version, modifiers: next.options, defaults: next.defaults, part: next.part })}`;
    else return;
    this.#vendorListInput.value = value;
    this.#onVendorChange(true);
    this.#validate();
    this.#renderPresetPanel();
  }

  // bugs by their names, each "(no patch here)" when it has none at that version
  static #bugNames(ids, entries, version) {
    return ids.map(id => bugName(id, entries[id]) + (patchedAt(entries[id], version) ? '' : ' (no patch here)')).join(', ');
  }

  #renderComposer(panel, data, lib, row, chip) {
    const presets = data.vendors?.[lib] ?? [];
    const modifiers = data.modifiers?.[lib] ?? {};
    const entries = data.derived ? (this.#catalogueData?.vendors?.[lib]?.entries ?? null) : null;
    const state = this.#composerState(lib, data);
    const set = change => this.#setComposed(lib, data, { ...state, alias: null, ...change });
    const latest = JobLauncher.#latestAsan(presets, data.latest?.[lib]);
    // a catalogue part kept on another version only where its bug is
    const keepPart = version => state.part?.kind === 'only' && entries
        && !String(state.part.bug).split('+').every(b => { const id = idOf(b, entries); return id && inRange(entries[id].affected ?? '', version); })
        ? null : state.part;

    row('Version', [
      ...(latest ? [chip(`latest-asan · ${latest.version}`, state.latest,
        `${lib}:latest-asan, the newest release of ${libraryName(lib)} at the commit, with ASan (here ${latest.name}); `
        + 'resolved at launch, so a relaunch on another commit takes its latest. The default for fuzzing the latest '
        + 'version. Another modifier or a known bug choice writes the version out.',
        () => set({ latest: true, version: latest.version, options: { ...state.defaults, asan: true }, part: null }), 'latest')] : []),
      ...Versions(presets).map(v => chip(v.version, !state.latest && state.version === v.version, `${v.version} (${v.name})`,
        () => set({ latest: false, version: v.version, part: keepPart(v.version) })))]);
    if (!state.version) return this.#renderComposerInfo(panel, lib, data, state, entries);

    // the modifiers, each a toggle; one a catalogue part needs, turned the other way, drops that part
    if (Object.keys(modifiers).length) {
      const partNeeds = state.part?.kind === 'only' && entries
          ? Object.assign({}, ...String(state.part.bug).split('+').map(b => entries[idOf(b, entries)]?.requires ?? {})) : {};
      row('Build', Object.entries(modifiers).map(([m, d]) => chip(m === 'asan' ? 'ASan' : m, !!state.options[m],
          `${m}: ${d.doc || '(no doc)'}; ${d.default ? 'on' : 'off'} by default${m === 'asan' ? ', on in this picker' : ''}`
          + (m === 'sancov' && state.options.gcov ? ' (off here: gcov implies no-sancov, a gcov build is not fuzzed; turn gcov off first)'
             : ` (${state.options[m] ? 'on' : 'off'} here: click to turn it ${state.options[m] ? 'off' : 'on'})`),
          () => {
            const options = { ...state.options, [m]: !state.options[m] };
            // on an alias: the alias with that modifier (wolfssl540-heap,gcov); else the composed build
            if (state.alias) this.#setComposed(lib, data, { ...state, options });
            else set({ options, part: m in partNeeds && partNeeds[m] !== options[m] ? null : state.part });
          }, m === 'asan' && state.options[m] ? 'asan' : '')));
    }

    // the known bugs of the version (the commit's catalogue), where mk_vendor builds -only-/-fix-all
    if (data.derived && !entries) {
      const wait = this.#el('div', 'jl-presets-status');
      wait.textContent = this.#catalogueData === null ? 'Loading the catalogue of this commit (its known bugs)…'
          : this.#catalogueData.error ? 'The catalogue could not be read (git_restapi): no known bug to choose.'
          : `No catalogue for ${libraryName(lib)} at this commit: no known bug to choose.`;
      panel.appendChild(wait);
    }
    if (entries) {
      const version = state.version;
      const ids = Object.entries(entries).filter(([, e]) => e.affected && inRange(e.affected, version)).map(([id]) => id);
      const asIs = Contents({ version, options: state.options, fix: [] }, entries);
      const allFixed = Contents({ version, options: state.options, fix: [], part: { kind: 'fix-all' } }, entries);
      const onlyOn = id => !state.alias && state.part?.kind === 'only' && idOf(state.part.bug, entries) === id;
      row('Bugs', [
        chip('as released', !state.alias && !state.part,
          `every known bug of ${version} in it${asIs.present.length ? ': ' + JobLauncher.#bugNames(asIs.present, entries, version) : ' (none in the catalogue)'}`,
          () => set({ part: null })),
        chip('fix-all', !state.alias && state.part?.kind === 'fix-all',
          `every known bug that has a patch at ${version} patched${allFixed.patched.length ? ': ' + JobLauncher.#bugNames(allFixed.patched, entries, version) : ' (none has one)'}`
          + `; left: ${allFixed.left.length ? JobLauncher.#bugNames(allFixed.left, entries, version) : 'none'}`,
          () => set({ part: { kind: 'fix-all' } })),
        ...ids.map(id => {
          const e = entries[id], needs = Needs(e), name = bugName(id, e);
          const requires = Object.entries(e.requires ?? {}).map(([o, v]) => `${o} ${v ? 'on' : 'off'}`).join(', ');
          return chip(`only ${name}`, onlyOn(id),
            `${id}${e.alias ? ` (${e.alias})` : ''}${e.summary ? ': ' + e.summary : ''}. Every other known bug with a patch at ${version} patched`
            + (patchedAt(e, version) ? '' : '; it has no patch of its own here')
            + (requires ? `; needs ${requires} (set)` : '') + (needsAsan(e) ? '; only an ASan report shows it (ASan set)' : ''),
            () => set({ part: { kind: 'only', bug: name }, options: { ...state.options, ...needs } }), needsAsan(e) ? 'cve asan' : 'cve');
        })]);
    }

    // the aliases of presets.toml: named builds, each with what it is
    const aliases = presets.filter(p => p.kind === 'alias')
        .sort((a, b) => JobLauncher.#compareVersions(a.version, b.version) || a.name.localeCompare(b.name));
    if (aliases.length) {
      row('Named', aliases.map(p => chip(`${JobLauncher.#splitPreset(p.name).variant} ${p.version}`, state.alias === p.name,
          this.#aliasTitle(p, modifiers, entries), () => {
            const aliasOptions = Object.fromEntries(Object.keys(modifiers).map(m => [m, m in p ? !!p[m] : !!modifiers[m].default]));
            set({ alias: p.name, aliasOptions, options: aliasOptions, part: null });
          }, p.asan ? 'cve asan' : 'cve')));
    }
    this.#renderComposerInfo(panel, lib, data, state, entries);
  }

  // what an alias of presets.toml is: its definition, the build it equals when it is fix-all or only its own bug
  // (wolfssl540-heap: 5.4.0 · ASan · only HEAP), else the bugs it leaves and patches (wolfssl540-sdos2 leaves HEAP too)
  #aliasTitle(alias, modifiers, entries) {
    const title = [`${alias.name} = ${alias.spec ?? '?'}`];
    if (!entries) return title[0];
    const options = Object.fromEntries(Object.keys(modifiers).map(m => [m, m in alias ? !!alias[m] : !!modifiers[m].default]));
    const held = Contents({ version: alias.version, options, fix: alias.fix ?? [] }, entries);
    const own = JobLauncher.#splitPreset(alias.name).variant.toLowerCase();
    const same = (a, b) => a.length === b.length && a.every(x => b.includes(x));
    const equal = [{ kind: 'fix-all' }, ...held.present.filter(id => bugName(id, entries[id]).toLowerCase() === own).map(id => ({ kind: 'only', bug: bugName(id, entries[id]) }))]
        .find(part => same(Contents({ version: alias.version, options, fix: [], part }, entries).patched, alias.fix ?? []));
    if (equal) title.push(`the build ${alias.version}${options.asan ? ' · ASan' : ''} · ${equal.kind === 'fix-all' ? 'fix-all' : 'only ' + equal.bug}`);
    title.push(`left: ${held.left.length ? JobLauncher.#bugNames(held.left, entries, alias.version) : 'none'}`
        + ` · patched: ${(alias.fix ?? []).map(id => bugName(id, entries[id])).join(', ') || 'none'}`);
    return title.join('; ');
  }

  // the line under the picker: the build's label, the vendor as written in its tooltip, what it holds
  #renderComposerInfo(panel, lib, data, state, entries) {
    const value = this.#vendorListInput.value.trim();
    if (!value.startsWith(`${lib}:`) || !state.version) return;
    const presets = data.vendors?.[lib] ?? [];
    const latest = state.latest ? JobLauncher.#latestAsan(presets, data.latest?.[lib]) : null;
    const alias = state.alias ? presets.find(p => p.name === state.alias) : null;
    const shown = latest ? `${lib}:${latest.name}` : value;
    const info = this.#el('div', 'jl-presets-info');
    let held = '';
    if (entries) {
      const contents = Contents({ version: state.version, options: state.options, fix: alias?.fix ?? [], part: alias ? null : state.part }, entries);
      held = ` · bugs in it: ${contents.left.length ? JobLauncher.#bugNames(contents.left, entries, state.version) : 'none known'}`
          + (contents.patched.length || alias?.fix?.length
            ? ` · patched: ${(alias ? alias.fix : contents.patched).map(id => bugName(id, entries[id])).join(', ')}` : '');
    }
    info.innerHTML = `<b title="${esc(latest ? `${lib}:${JobLauncher.#LATEST} → ${shown}` : value)}">`
      + `${esc(VendorLabel(shown, { version: state.version, asan: !!state.options.asan,
                                     bug: state.alone ? state.part?.bug : null }))}</b>`
      + `${latest ? ' (latest release)' : ''}`
      + `${state.options.asan ? '' : ' · no ASan'}${esc(held)}`;
    panel.appendChild(info);
  }

  // whether an ASAN preset needs the asan feature at the commit: true without tlspuffin 854dbaa11 (git_restapi's
  // asan_link, else the commit's date), false with it, null when neither tells
  #asanFeatureNeeded() {
    const data = this.#presetsData;
    const date = this.#selectedCommit?.date ?? null;
    return typeof data?.asan_link === 'boolean' ? !data.asan_link : date ? date < JobLauncher.#ASAN_LINK_DATE : null;
  }

  // byPicker: chosen in the picker (adds the asan feature for an ASAN preset where the commit needs it); typed: only
  // the note
  #onVendorChange(byPicker) {
    const preset = this.#currentPreset();
    const asanName = /-asan(-|$)/.test(this.#vendorListInput.value.trim());
    if (byPicker) this.#asanRemoved = false;
    if (byPicker && (preset?.asan ?? asanName) && this.#asanFeatureNeeded() !== false && !this.#features().includes('asan')) {
      this.#featuresInput.value = [...this.#features(), 'asan'].join(',');
    }
    if (!byPicker) this.#presetLib = null;  // the picker follows a vendor typed by hand
    this.#renderPresetPanel();
    this.#updateVendorNote();
  }

  // the check of a vendor at a commit with the names of builds (Parse): { problems: what mk_vendor would refuse, none
  // when it reads well; unchecked: what could not be checked, the commit's catalogue not loaded }
  #nameCheck(value, data) {
    const colon = value.indexOf(':');
    const lib = colon < 0 ? value : value.slice(0, colon), name = colon < 0 ? '' : value.slice(colon + 1);
    if (!data.vendors?.[lib]) {
      const libraries = Object.keys(data.vendors ?? {}).join(', ');
      return { problems: [`${lib}: not a library at this commit (${libraries})`], unchecked: [] };
    }
    if (name === JobLauncher.#LATEST) return { problems: [], unchecked: [] };
    const { problems, unchecked } = Parse(name, { presets: data.vendors[lib], modifiers: data.modifiers?.[lib] ?? {},
                                                  entries: this.#catalogueData?.vendors?.[lib]?.entries ?? null });
    return { problems, unchecked };
  }

  #updateVendorNote() {
    const note = this.#vendorNote;
    if (!note) return;
    const notes = [];
    const value = this.#vendorListInput.value.trim();
    const data = this.#presetsData;
    const sha = this.#commitSha();
    // a name the commit's mk_vendor would refuse: where it has the names of builds, any name of them is good, and what
    // is wrong is said (Parse); before, a vendor is one of the presets
    const lib = value.split(':')[0];
    const composed = this.#vendorImpl === 'c' && data?.names && data.vendors?.[lib] ? this.#composerState(lib, data) : null;
    if (this.#vendorImpl === 'c' && value && data?.format === 'presets.toml' && !this.#currentPreset()) {
      const check = data.names ? this.#nameCheck(value, data) : null;
      if (check === null) {
        notes.push(`⚠ <b>${esc(value)}</b> is not a preset at ${sha.slice(0, 7)}: the build will fail. See ＋ presets of this commit.`);
      } else if (check.problems.length) {
        notes.push(`⚠ <b>${esc(value)}</b>: ${check.problems.map(esc).join('; ')}. `
                 + 'mk_vendor would refuse it: the build would fail. See ＋ presets of this commit.');
      } else if (check.unchecked.length) {
        notes.push(`⚠ <b>${esc(value)}</b>: ${check.unchecked.map(esc).join('; ')}.`);
      }
    }
    // the commit lacks tlspuffin 854dbaa11 (git_restapi: asan_link), else its date when unknown
    const before = this.#asanFeatureNeeded();
    const when = before === null ? 'on a commit without tlspuffin 854dbaa11 (2024-10-03)'
               : before ? 'at this commit (without tlspuffin 854dbaa11, 2024-10-03)' : null;
    const preset = this.#currentPreset();
    // the presets of the commit known: only an existing preset counts (an unknown one is flagged above)
    const known = data?.format !== 'presets.toml';
    const asanPreset = this.#vendorImpl === 'c' && (preset ? preset.asan
        : composed?.version ? !!composed.options.asan : (known && /-asan(-|$)/.test(value)));
    const asanFeature = this.#features().includes('asan');
    if (asanPreset && !asanFeature) {
      notes.push(when ? `⚠ ASAN preset without the <b>asan</b> feature: ${when} the ASAN runtime is then not linked.`
                      : '<span class="jl-note-ok">ASAN preset without the <b>asan</b> feature: fine at this commit (the runtime is linked from the preset).</span>');
    }
    if (this.#vendorImpl === 'c' && value && asanFeature && !asanPreset && (preset || known || composed?.version)) {
      notes.push(when ? `⚠ <b>asan</b> feature with a preset built without ASAN: ${when} the ASAN runtime is linked against a library that is not instrumented.`
                      : '<span class="jl-note-ok"><b>asan</b> feature with a preset built without ASAN: no effect at this commit.</span>');
    }
    note.innerHTML = notes.map(n => `<div>${n}</div>`).join('');
  }

  // ── Auto title ────────────────────────────────────────────────────────────

  #resolveLabel(template, commit) {
    return template
      .replace(/\$?\{COMMIT:(\d+)\}/g, (_, n) => commit.slice(0, +n))
      .replace(/\$\{CAMPAIGN-ID\}/g, () => this.#campaignId());
  }

  // Campaign ID when none is typed: camp-<user>-<YYYYMMDD-HHMM>; the results of a campaign are stored under
  // <package>/Campaign/<user>/<campaign ID>/, so one per launch (a typed ID can group several launches)
  #defaultCampaignId(date = new Date()) {
    const pad = (n) => String(n).padStart(2, '0');
    const user = (this.#usernameInput?.value.trim() || 'user').replace(/[^a-zA-Z0-9_@-]/g, '');
    return `camp-${user}-${date.getFullYear()}${pad(date.getMonth() + 1)}${pad(date.getDate())}`
         + `-${pad(date.getHours())}${pad(date.getMinutes())}`;
  }
  #campaignId() {
    return this.#campaignIdInput.value.trim() || this.#launchCampaignId || this.#defaultCampaignId();
  }
  #refreshCampaignPlaceholder() {
    if (!this.#campaignIdInput) return;
    this.#campaignIdInput.placeholder = this.#defaultCampaignId();
    this.#campaignIdInput.title = 'Optional. Empty: ' + this.#defaultCampaignId() + ' (the time of the launch)';
    this.#autoUpdateTitle();
  }

  #autoUpdateTitle() {
    if (this.#titleModified) return;
    const commit = this.#commitInput.value.trim().slice(0, 14);
    const label  = this.#selectedCommit?.state !== undefined
      ? (this.#selectedCommit.branch ?? commit)
      : commit;
    if (this.#selectedType) {
      const jobDef = this.#jobDefs.find(j => j.value === this.#selectedType);
      if (jobDef) {
        // a custom Vuln benchmark: "Vuln <its name, C while it has the default one> - <branch or commit>"
        if (jobDef.custom_benchmark) {
          const bench = this.#custom.name && this.#custom.name !== 'custom' ? this.#custom.name : 'C';
          this.#taskNameInput.value = [`Vuln ${bench}`, label].filter(Boolean).join(' - ');
          return;
        }
        if (typeof jobDef.job_label === 'string') {
          this.#taskNameInput.value = this.#resolveLabel(jobDef.job_label, commit);
          return;
        }
        this.#taskNameInput.value = jobDef.composite?.length
          ? [jobDef.label, label].filter(Boolean).join(' ')
          : [jobDef.label, label].filter(Boolean).join(' - ');
        return;
      }
    }
    this.#taskNameInput.value = label;
  }

  // ── Validation ────────────────────────────────────────────────────────────

  #validate() {
    const raw      = this.#commitInput.value.trim();
    const isHex    = /^[0-9a-f]{7,}$/i.test(raw);
    const isKnown  = this.#selectedCommit !== null;
    const isUnknown = isHex && !isKnown;

    this.#confirmUnknownEl.classList.toggle('visible', isUnknown);
    if (!isUnknown) this.#confirmUnknownCheck.checked = false;

    const userOk    = this.#usernameInput.value.trim().length > 0;
    const typeOk    = this.#selectedType !== null;
    const commitOk  = isKnown || isHex;
    const confirmOk = !isUnknown || this.#confirmUnknownCheck.checked;
    const jobDef        = this.#jobDefs.find(j => j.value === this.#selectedType);
    const vendorOk      = !jobDef?.campaign || this.#vendorListInput.value.trim().length > 0;
    const packageOk     = !jobDef?.package?.length || this.#packageListInput.value.trim().length > 0;
    if (jobDef?.custom_benchmark) this.#custom.setCommit(commitOk ? this.#commitSha() : null);
    const customOk      = !jobDef?.custom_benchmark || this.#custom.valid;
    this.#launchBtn.disabled = !(userOk && typeOk && commitOk && confirmOk && vendorOk && packageOk && customOk);
    if (jobDef?.campaign) this.#refreshPresets();
  }

  // ── Launch ────────────────────────────────────────────────────────────────

  async #onLaunch() {
    const commit  = this.#selectedCommit?.id ?? this.#commitInput.value.trim();
    const jobType = this.#selectedType;
    if (!commit || !jobType) return;

    const jobDef = this.#jobDefs.find(j => j.value === jobType);
    if (!jobDef) return;

    this.#showToast('', '');
    this.#launchBtn.disabled = true;
    this.#launchBtn.textContent = 'Launching…';

    this.#launchCampaignId = this.#defaultCampaignId();
    try {
      const baseName = this.#taskNameInput.value.trim() || 'New Task';
      const custom = this.#captureCustom(commit, baseName);
      if (jobDef.composite?.length) {
        const subJobs = jobDef.composite.map(v => this.#jobDefs.find(j => j.value === v)).filter(Boolean);
        const results = await Promise.all(
          subJobs.map((sub, i) => {
            const subName = Array.isArray(jobDef.job_label) && jobDef.job_label[i]
              ? this.#resolveLabel(jobDef.job_label[i], commit)
              : `${baseName} - ${sub.label}`;
            return this.#launchSingleJob(commit, sub, subName, custom);
          })
        );
        const allOk = results.every(r => r.ok);
        const lines = results.map((r, i) =>
          `${subJobs[i].label}: ${r.ok ? 'OK' + (r.task_id ? ` (${r.task_id})` : '') : 'FAILED - ' + r.error}`
        );
        this.#showToast(allOk ? 'success' : 'error', lines.join('\n'));
      } else {
        const result = await this.#launchSingleJob(commit, jobDef, baseName, custom);
        if (result.ok) {
          this.#showToast('success',
            `Task queued.\nCommit  : ${commit}\nType    : ${jobType}` +
            (result.task_id ? `\nTask ID : ${result.task_id}` : '')
          );
        } else {
          this.#showToast('error', `Launch failed: ${result.error}`);
        }
      }
    } catch (err) {
      this.#showToast('error', `Request failed:\n${err.message}`);
    } finally {
      this.#launchBtn.disabled = false;
      this.#launchBtn.textContent = 'Launch Task';
      this.#launchBtn.title = '';
      this.#launchCampaignId = null;
      this.#validate();
    }
  }

  // Captures the current form state so the task can be reopened identically
  // via the board's "New task..." restart button (task.launcher.custom).
  #captureCustom(commit, name) {
    const preset = this.#currentPreset();
    // a build composed by the picker: its version and ASan as the picker reads its name
    const lib = this.#vendorListInput.value.trim().split(':')[0];
    const composed = !preset && this.#presetsData?.names && this.#presetsData.vendors?.[lib]
        ? this.#composerState(lib, this.#presetsData) : null;
    return {
      jobType:    this.#selectedType,
      commit,
      name,
      package:    this.#packageListInput.value.trim(),
      vendorImpl: this.#vendorImpl,
      vendor:     this.#vendorListInput.value.trim(),
      vendorResolved: this.#resolvedVendor(),  // <vendor>:latest-asan: the preset it ran with
      // for its label (VendorLabel): a bug named alone with its bug (wolfssl:HEAP: "wolfSSL · 5.4.0 · only HEAP · ASan")
      vendorPreset: preset ? { version: preset.version, asan: !!preset.asan }
          : composed?.version ? { version: composed.version, asan: !!composed.options.asan,
                                  ...(composed.alone && composed.part?.bug ? { bug: composed.part.bug } : {}) } : null,
      features:   this.#featuresInput.value.trim(),
      parameters: this.#parametersInput.value.trim(),
      campaignId: this.#campaignIdInput.value.trim(),
      timeout: {
        d: parseInt(this.#timeoutDayInput.value, 10) || 0,
        h: parseInt(this.#timeoutInput.value,    10) || 0,
        m: parseInt(this.#timeoutMinInput.value, 10) || 0,
      },
      nbAttempts: parseInt(this.#nbAttemptsInput.value, 10) || 1,
      nbCore:     parseInt(this.#nbCoreInput.value,     10) || 1,
      memMax:     parseInt(this.#memMaxInput.value,     10) || 0,
      smt:        this.#smtSelect.disabled ? '' : this.#smtSelect.value,
      ...(this.#jobDefs.find(j => j.value === this.#selectedType)?.custom_benchmark ? { customBenchmark: this.#custom.definition() } : {}),
    };
  }

  async #launchSingleJob(commit, jobDef, name, custom) {
    try {
      const isCampaign = !!jobDef.campaign;
      const hasTimeout = isCampaign || !!jobDef.timeout;
      const timeoutD   = hasTimeout ? (parseInt(this.#timeoutDayInput.value,  10) || 0) : 0;
      const timeoutH   = hasTimeout ? (parseInt(this.#timeoutInput.value,    10) || 0) : 0;
      const timeoutM   = hasTimeout ? (parseInt(this.#timeoutMinInput.value,  10) || 0) : 0;
      const timeoutStr = hasTimeout ? `${timeoutD * 1440 + timeoutH * 60 + timeoutM}m` : null;
      const vendor     = isCampaign ? (this.#resolvedVendor() || null) : null;
      if (isCampaign && /:latest-asan$/.test(this.#vendorListInput.value.trim()) && !this.#currentPreset()) {
        return { ok: false, error: `${this.#vendorListInput.value.trim()}: no ASAN release of this library in the presets of the commit` };
      }
      const features   = isCampaign ? (this.#featuresInput.value.trim()   || null) : null;
      const parameters = isCampaign ? (this.#parametersInput.value.trim() || null) : null;

      this.#launchStage('Fetching the job files…');
      const configRes = await fetch(jobDef.config);
      if (!configRes.ok) throw new Error(`Failed to fetch ${jobDef.config}: HTTP ${configRes.status}`);
      const configText = await configRes.text();

      const otherPaths = [jobDef.script, ...(jobDef.files ?? [])];
      const blobs = await Promise.all(otherPaths.map(async path => {
        const res = await fetch(path);
        if (!res.ok) throw new Error(`Failed to fetch ${path}: HTTP ${res.status}`);
        return res.blob();
      }));

      // the job file as it is (a JSON template whose ${RUNTIME_*} the scheduler resolves)
      const configBlob = new Blob([configText], { type: 'application/json' });

      const fd = new FormData();
      fd.append('name',     name);
      fd.append('user',     this.#usernameInput.value.trim());
      fd.append('job_type', jobDef.job_type ?? jobDef.value);
      fd.append('config',   configBlob, jobDef.config.split('/').pop());
      fd.append('script',   blobs[0], jobDef.script.split('/').pop());
      for (let i = 0; i < (jobDef.files ?? []).length; i++)
        fd.append('files[]', blobs[1 + i], jobDef.files[i].split('/').pop());

      // the record of this launcher in the task (task.launcher): the scheduler's pages route the task to this plugin
      // and relaunch it with these settings (custom)
      fd.append('runtime[RUNTIME_LAUNCHER]', JSON.stringify({ project: 'tlspuffin', custom }));
      fd.append('args[COMMIT_ID]', commit);
      fd.append('args[PACKAGE]', this.#packageListInput.value.trim() || 'tlspuffin');
      // CPU sharing: the machine's default unless asked; not for a job that fixes its own (jobsconfig.json cpu_sharing)
      if (custom.smt && !jobDef.cpu_sharing) fd.append('update_task', JSON.stringify({ smt_mode: custom.smt }));
      if (isCampaign) {
        fd.append('args[CAMPAIGN_ID]', this.#campaignId());
        fd.append('args[SAVE_CORPUS]', 1);
        fd.append('args[DISABLE_KILL_ON_HANG]', 1);
      }
      const nbAttempts = isCampaign ? (parseInt(this.#nbAttemptsInput.value, 10) || null) : null;
      const nbCore     = isCampaign ? (parseInt(this.#nbCoreInput.value,     10) || null) : null;
      const memMax     = isCampaign ? (parseInt(this.#memMaxInput.value,     10) || null) : null;
      if (timeoutStr != null) fd.append('runtime[RUNTIME_TIMEOUT]',           timeoutStr);
      if (nbAttempts != null) fd.append('runtime[RUNTIME_NB_RUN]',            String(nbAttempts));
      if (nbCore     != null) fd.append('runtime[RUNTIME_NB_CORES]',          String(nbCore));
      if (memMax     > 0)     fd.append('runtime[RUNTIME_MEMORY_CORE]',        String(memMax));
      if (memMax     > 0)     fd.append('runtime[RUNTIME_MEMORY_CONSUMPTION]', String(memMax));
      if (jobDef.custom_benchmark) {
        // one configuration per ticked bug (custombench.js), the attempts and cores of the panel
        fd.append('runtime[RUNTIME_RUN_CONFIG]', JSON.stringify(this.#custom.runConfig()));
        fd.append('runtime[RUNTIME_NB_RUN]',     String(this.#custom.attempts));
        fd.append('runtime[RUNTIME_NB_CORES]',   String(this.#custom.cores));
      }
      if (isCampaign) {
        // named after its build, however the vendor is written (CampaignConfigurationName)
        const lib = vendor?.split(':')[0];
        const configName = vendor ? CampaignConfigurationName(vendor, this.#presetsData?.vendors?.[lib],
            this.#presetsData?.modifiers?.[lib] ?? null, this.#catalogueData?.vendors?.[lib]?.entries ?? null) : 'campaign';
        const conf = { args: {} };
        if (this.#vendorImpl === 'c'    && vendor)   conf.args.vendor             = vendor;
        if (this.#vendorImpl === 'rust' && vendor)   conf.args.features           = vendor;
        else                                         conf.args.features           = '';
        if (features)                                conf.args.required_features  = features;
        if (parameters)                              conf.args.extra_flags        = parameters;
        conf.args.experiment = vendor || features;
        if (nbCore > 0)     conf.nb_cores         = nbCore;
        fd.append('runtime[RUNTIME_RUN_CONFIG]', JSON.stringify({ [configName]: conf }));
      }

      // A submission waits for the schedule lock, so ask the scheduler how it is before
      // sending one: a stopping or saturated scheduler is then named plainly instead of
      // surfacing later as an opaque "no answer from the scheduler (NetworkError)".
      this.#launchStage('Checking the scheduler…');
      const health = await CheckScheduler();
      if (health.warning) {
        if (health.health.state === 'down') {
          return { ok: false, error: health.warning };
        }
        this.#showToast('warn', health.warning);
      }

      this.#launchStage('Submitting to the scheduler…');
      const slow = setTimeout(() => this.#launchStage('Waiting for the scheduler (busy, e.g. ending a task)…'), 10000);
      const response = await fetch(this.#config.launchUrl, { method: 'POST', body: fd }).finally(() => clearTimeout(slow));
      if (response.ok) {
        const data = await response.json().catch(() => ({}));
        // the scheduler answers 200 with success false when the task is refused
        if (data.success === false) return { ok: false, error: data.error ?? 'refused by the scheduler' };
        return { ok: true, task_id: data.task_id };
      }
      const text = await response.text().catch(() => response.statusText);
      return { ok: false, error: `${response.status}: ${text}` };
    } catch (err) {
      // the request got no answer (connection closed or timed out): the scheduler may have queued it anyway
      if (err instanceof TypeError)
        return { ok: false, error: `no answer from the scheduler (${err.message}).\n` +
            'The task may have been queued anyway: check the board before launching it again.' };
      return { ok: false, error: err.message };
    }
  }

  // what the launch is waiting for, on the button (a launch waits for the scheduler while it ends a task)
  #launchStage(text) {
    this.#launchBtn.textContent = text;
    this.#launchBtn.title = text;
  }

  // ── Toast ─────────────────────────────────────────────────────────────────

  #showToast(type, msg) {
    this.#toast.className = 'jl-toast';
    this.#toast.textContent = msg;
    if (type) {
      this.#toast.classList.add(type);
      if (type === 'success') {
        setTimeout(() => { this.#toast.className = 'jl-toast'; }, 12000);
      }
    }
  }

  // ── Reset ─────────────────────────────────────────────────────────────────

  #reset() {
    for (const input of this.#templateInputs()) { delete input.dataset.template; input.classList.remove('jl-edited'); }
    this.#selectedType   = null;
    this.#selectedCommit = null;
    this.#titleModified  = false;
    this.#timeoutModified = false;
    this.#updateCommitInfo(null);
    this.#taskNameInput.value = '';
    this.#overlay.querySelectorAll('input[name="jl-job-type"]').forEach(i => i.checked = false);
    this.#commitInput.value = '';
    this.#packageListInput.value = '';
    this.#packageOptions = [];
    this.#packageRow.classList.remove('visible');
    this.#campaignExtra.classList.remove('visible');
    this.#custom.show(false);
    this.#placeSettings(false);
    this.#custom.reset();
    this.#custom.setCommit(null);
    this.#modal.classList.remove('jl-wide');
    this.#timeoutSection.classList.remove('visible');
    this.#updateSmtNote(null);
    this.#smtSelect.value = '';
    this.#timeoutDayInput.value  = '0';
    this.#timeoutInput.value     = '3';
    this.#timeoutMinInput.value  = '0';
    this.#vendorImpl = 'c';
    this.#overlay.querySelectorAll('input[name="jl-vendor-impl"]').forEach(i => i.checked = i.value === 'c');
    this.#updateVendorAppearance();
    this.#campaignIdInput.value  = '';
    this.#vendorListInput.value  = '';
    this.#vendorOptions = [];
    this.#featuresInput.value    = '';
    this.#parametersInput.value  = '';
    this.#asanRemoved = false;
    // the presets as at the start: shown, no library forced, drawn again for the next commit (from the cache)
    if (this.#presetPanel) {
      this.#presetLib = null;
      this.#presetsFor = null;
      this.#presetsData = null;
      this.#catalogueData = null;
      this.#presetPanel.innerHTML = '';
      this.#showPresetPanel(true);
    }
    if (this.#vendorNote) this.#vendorNote.innerHTML = '';
    this.#nbAttemptsInput.value  = '1';
    this.#nbCoreInput.value      = '1';
    this.#memMaxInput.value      = '0';
    this.#confirmUnknownCheck.checked = false;
    this.#confirmUnknownEl.classList.remove('visible');
    this.#launchBtn.disabled = true;
    this.#launchBtn.textContent = 'Launch Task';
    this.#showToast('', '');
    this.#activeTab = 'dev';
    Object.entries(this.#tabBtns).forEach(([k, b]) => b.classList.toggle('active', k === 'dev'));
    this.#updateRefreshBtnStyle();
    this.#renderList();
  }

  // ── Utils ─────────────────────────────────────────────────────────────────

  #rejectInput(el, allowed = /[^a-zA-Z0-9_-]/g) {
    const raw       = el.value;
    const start     = el.selectionStart;
    const sanitized = raw.replace(allowed, '');
    if (sanitized === raw) return;
    el.value = sanitized;
    const newCursor = raw.slice(0, start).replace(allowed, '').length;
    el.setSelectionRange(newCursor, newCursor);
    el.classList.remove('jl-input-reject');
    void el.offsetWidth; // force reflow to restart animation
    el.classList.add('jl-input-reject');
    el.addEventListener('animationend', () => el.classList.remove('jl-input-reject'), { once: true });
  }

  #el(tag, ...classes) {
    const el = document.createElement(tag);
    if (classes.length) el.classList.add(...classes);
    return el;
  }
}
