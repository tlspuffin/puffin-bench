#!/usr/bin/env python3
"""check_verdicts.py: every page and tool tells the same about the Vuln runs, checked on every finished task.

For each final objectives report with verdicts (report_verdicts.js, the pages' code bugs.js):
  outcomes   the outcome of each run in the report is its state in the summary Results shows (the publisher's copy)
  counted    🎯 counts the runs that found the expected bug, no other; untimed: those of them that did not succeed
  scripts    the job scripts (ObjectiveCounts, nb_objective_targeted) and the report agree on the expected bug
  history    the 🎯 of the scheduler's history page (task_links.json) is the conclusion of the report
  runs       the Runs page measures a time to find for the runs 🎯 counts that succeeded, no other (runs-cache)

A run where the job scripts did not see the expected bug and the report finds it, by the fuzzer's own record, is not a
difference when the report counts it untimed: the pages say so in words (bugs.js RunFailures: "its job scripts did not
see the expected bug", or its timeout), its time to find left out. Those runs are counted apart ("explained"), never in
the exit status: else every pass fails on the same old runs and a new difference is one more line among them.

Prints one line per difference, then a summary; exit status 1 when there is a difference. Run by objectives_report.sh
--all after the reports (its log: pb-objectives-cron.log), and by hand: PB_DATA=/srv/puffin-bench/data python3 -I 
check_verdicts.py [--explained] (--explained: the explained runs too, one line each)
"""
import glob
import json
import os
import sys
import zipfile

PB_DATA = os.environ.get('PB_DATA', '/srv/puffin-bench/data')
REPORTS = f'{PB_DATA}/html/objectives'
STORAGE = f'{PB_DATA}/publisher'
LINKS = f'{PB_DATA}/html/board/custom/tlspuffin/task_links.json'
CACHE = f'{PB_DATA}/runs-cache'


def load(path):
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def summary_of(task):
    """the summary of a task as Results shows it: artefacts/summary.json of the publisher's archive"""
    for z in glob.glob(f'{STORAGE}/*/*/*/*/{task}.zip'):
        try:
            with zipfile.ZipFile(z) as f:
                return json.loads(f.read('artefacts/summary.json').decode('utf-8', 'replace'))
        except (OSError, KeyError, ValueError, zipfile.BadZipFile):
            return None
    return None


def main():
    links = load(LINKS) or {}
    issues, explained, checked = [], [], 0
    for path in sorted(glob.glob(f'{REPORTS}/[0-9]*.json')):
        task = os.path.basename(path)[:-5]
        report = load(path)
        if not report or report.get('live') or report.get('pending_final') or not report.get('verdicts'):
            continue
        verdicts = report['verdicts']
        libs = {lib.get('library'): lib for lib in report.get('libraries') or []}
        summary = summary_of(task)
        checked += 1
        # outcomes: the report's against the summary of Results
        if summary is not None:
            for name, lib in (summary.get('libraries') or {}).items():
                states = {str(d.get('id')): d.get('state') for d in lib.get('data') or [] if d.get('id') is not None}
                if 'error' not in lib and (libs.get(name) or {}).get('outcomes', states) != states:
                    issues.append(f'{task} {name} outcomes: report {libs[name].get("outcomes")} vs summary {states}')
        for name, v in (verdicts.get('libraries') or {}).items():
            outcomes = (libs.get(name) or {}).get('outcomes')
            # counted: found; untimed: found and did not succeed
            if sorted(v.get('counted', [])) != sorted(v.get('found', [])):
                issues.append(f'{task} {name} counted {v.get("counted")} but found are {v.get("found")}')
            untimed = sorted(u['attempt'] for u in v.get('untimed') or [])
            if outcomes is not None:
                expect = sorted(a for a in v.get('found', []) if outcomes.get(str(a)) != 'success')
                if untimed != expect:
                    issues.append(f'{task} {name} untimed {untimed} but found and did not succeed are {expect}')
            # scripts: the job scripts and the report on the expected bug; a run they did not see it in, which the
            # report finds and counts untimed, is explained (see above)
            for d in v.get('script_disagrees') or []:
                line = (f'{task} {name} run {d["attempt"]}: job scripts {"found" if d["script"] else "did not find"} '
                        f'the expected bug, the report {"found" if d["report"] else "did not find"} it')
                (explained if not d['script'] and d['report'] and d['attempt'] in untimed else issues).append(line)
            # runs: the Runs page measures the runs 🎯 counts that succeeded
            cache = load(f'{CACHE}/{task}.json')
            runs = (((cache or {}).get('metrics') or {}).get(name) or {}).get('runs')
            if runs is not None:
                measured = sorted(r['attempt'] for r in runs if r.get('measured') is not None)
                timed = sorted(set(v.get('counted', [])) - set(untimed))
                if measured != timed:
                    issues.append(f'{task} {name} Runs page measures runs {measured}, 🎯 counts {timed} with a time')
        # history: the 🎯 of the history page
        c = verdicts.get('conclusion')
        pill = next((l for l in links.get(task, []) if str(l.get('label', '')).startswith('🎯')), None)
        if c and (pill is None or pill.get('level') != f'expected-{c["level"]}'
                  or not str(pill.get('label', '')).startswith(f'🎯 {c["hit"]}/{c["configurations"]} · {c["counted"]}/{c["runs"]} runs')):
            issues.append(f'{task} history 🎯 {pill and pill.get("label")} ({pill and pill.get("level")}) vs report {c}')
    for line in issues:
        print(line)
    if '--explained' in sys.argv[1:]:
        for line in explained:
            print(f'explained: {line}')
    print(f'check_verdicts: {checked} reports, {len(issues)} difference(s)'
          + (f', {len(explained)} run(s) explained (the job scripts did not see the expected bug, the report finds it and'
             ' counts the run untimed)' if explained else ''))
    return 1 if issues else 0


if __name__ == '__main__':
    sys.exit(main())
