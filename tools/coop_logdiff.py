"""Compare the proxy logs of the host and the client (coop_logs\\proxy_<pid>.log).

usage: python coop_logdiff.py [host.log client.log]
       (no arguments: the two newest proxy_*.log files in <game>\\coop_logs)

Prints, for each log: role, crash reports, net drops, speech requests, failed file opens.
Then compares the mission scripts: each copy runs the level scripts on its own, so the step
sequences should match. Lists scripts that ran on only one side and the first step where a
script's sequence differs, with the time each copy reached the steps around it.
"""
import glob
import os
import re
import sys
from collections import OrderedDict

STEP = re.compile(r'^(\d\d:\d\d:\d\d\.\d\d\d) script \[(.*?)\] step (\S+) \(record type (0x[0-9A-Fa-f]+)\)(.*)$')


def load(path):
    info = {'path': path, 'role': '?', 'scripts': OrderedDict(), 'crash': [], 'net': [], 'speech': [],
            'fail': [], 'notable': []}
    with open(path, encoding='latin-1') as f:
        lines = f.read().splitlines()
    in_crash = False
    for ln in lines:
        if 'command line:' in ln:
            info['role'] = 'host' if '-host' in ln else 'client' if '-client' in ln else 'other'
        m = STEP.match(ln)
        if m:
            t, script, cls, typ, rest = m.groups()
            sig = cls + ' ' + typ + re.sub(r'\|.*$', '', rest)
            info['scripts'].setdefault(script, []).append((t, sig.strip(), rest.strip()))
            continue
        if 'CRASH REPORT' in ln:
            in_crash = True
        if in_crash:
            info['crash'].append(ln)
            if ln.endswith('=' * 40):
                in_crash = ln.count('CRASH') > 0
            continue
        if ' net: ' in ln and ('drop' in ln or 'close' in ln or 'host left' in ln):
            info['net'].append(ln)
        elif 'speech/sound request' in ln:
            info['speech'].append(ln)
        elif 'open FAILED' in ln:
            info['fail'].append(ln)
        elif any(k in ln for k in ('ignored', 'NULL', 'not loaded', 'ExitProcess', 'NOT installed')):
            info['notable'].append(ln)
    return info


def show(info, limit=15):
    print('=' * 100)
    print('%s  (%s)' % (info['path'], info['role']))
    total = sum(len(v) for v in info['scripts'].values())
    print('  scripts: %d, steps: %d' % (len(info['scripts']), total))
    for key, title in (('crash', 'crash reports'), ('net', 'net drops/closes'), ('notable', 'guards / notable'),
                       ('speech', 'speech requests'), ('fail', 'failed opens')):
        items = info[key]
        if not items:
            continue
        print('  %s: %d' % (title, len(items)))
        for ln in items[:limit if key != 'crash' else 80]:
            print('    ' + ln)
        if len(items) > limit and key != 'crash':
            print('    ...')


def compare(a, b):
    print('=' * 100)
    print('script comparison: A=%s  B=%s' % (a['role'], b['role']))
    only_a = [s for s in a['scripts'] if s not in b['scripts']]
    only_b = [s for s in b['scripts'] if s not in a['scripts']]
    if only_a:
        print('  scripts that ran only on A (%s): %s' % (a['role'], ', '.join(only_a[:40])))
    if only_b:
        print('  scripts that ran only on B (%s): %s' % (b['role'], ', '.join(only_b[:40])))
    same = 0
    for s, sa in a['scripts'].items():
        sb = b['scripts'].get(s)
        if sb is None:
            continue
        n = min(len(sa), len(sb))
        k = next((i for i in range(n) if sa[i][1] != sb[i][1]), None)
        if k is None and len(sa) == len(sb):
            same += 1
            continue
        if k is None:
            longer, who = (sa, 'A') if len(sa) > len(sb) else (sb, 'B')
            print('  [%s] %s got further (%d vs %d steps); next on %s: %s %s' %
                  (s, who, len(longer), n, who, longer[n][0], longer[n][1][:120]))
        else:
            print('  [%s] differs at step %d:' % (s, k))
            print('      A %s %s' % (sa[k][0], sa[k][1][:140]))
            print('      B %s %s' % (sb[k][0], sb[k][1][:140]))
    print('  scripts with identical step sequences: %d' % same)


def main():
    if len(sys.argv) == 3:
        paths = sys.argv[1:]
    else:
        here = os.path.dirname(os.path.abspath(__file__))
        logs = os.path.join(here, '..', '..', 'coop_logs')
        paths = sorted(glob.glob(os.path.join(logs, 'proxy_*.log')), key=os.path.getmtime)[-2:]
        if len(paths) < 2:
            sys.exit('need two proxy logs')
    infos = [load(p) for p in paths]
    infos.sort(key=lambda i: 0 if i['role'] == 'host' else 1)
    for i in infos:
        show(i)
    compare(infos[0], infos[1])


if __name__ == '__main__':
    main()
