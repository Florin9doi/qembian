#!/usr/bin/env python3
"""ngage_migrate: bring a checkout's local EKA1 files in line with the N-Gage rename of 2026-12-03 (PR #3).

  python3 eka1/tools/ngage_migrate.py            # show what would change
  python3 eka1/tools/ngage_migrate.py --apply    # do it (once; stop every ngage session first)

Until 2026-12-03 -M ngage / --model ngage was the N-Gage QD (RH-29) with its files straight in eka1/, and the first
N-Gage (NEM-4) was -M ngagenem4. Now -M ngage is the N-Gage (NEM-4), -M ngageqd the N-Gage QD, and every phone's
firmware and extraction has its own folder. This moves (never overwrites; a move whose target exists is skipped):

  eka1/ngage_rom/                      -> eka1/rh29_rom/
  eka1/output/, eka1/extracted/        -> eka1/rh29/output/, eka1/rh29/extracted/
  eka1/analysis/ (generated files)     -> eka1/rh29/analysis/   (the tracked kernel-api-map.* stay)
  build/evidence/ngage/                -> build/evidence/rh29/
  build/ngage/phones/ngage.flash       -> ngageqd.flash  (and its session sess-phone-ngage -> sess-phone-ngageqd)
  build/ngage/phones/ngagenem4.flash   -> ngage.flash    (after the QD's file is out of the way; session likewise)

renames the models recorded in build/ngage/sess-*/model (ngage -> ngageqd, ngagenem4 -> ngage) and tags the saved
flash files whose model it knows (a phone session's model, the boot check's test phones) with eka1/tools/
ngage_flash.py, so -M ngage refuses no NEM-4 phone and boots no QD phone. A marker (build/ngage/.renamed-2026-12-03)
keeps a second run from renaming ngage again.
"""
import argparse, os, pathlib, shutil, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ngage_flash as nf  # noqa: E402

ROOT = pathlib.Path(os.environ.get('NGAGE_MIGRATE_ROOT') or pathlib.Path(__file__).resolve().parents[2])  # tests
EKA1, NG = ROOT / 'eka1', ROOT / 'build/ngage'
PHONES, MARK = NG / 'phones', NG / '.renamed-2026-12-03'
MODEL_MAP = {'ngage': 'ngageqd', 'ngagenem4': 'ngage'}
# the boot check's kept test phones (tests/ngage-boot-check.py FLASH)
KNOWN = {'test.flash': 'ngageqd', 'nem4-agent.flash': 'ngage', 'nhl10-agent.flash': 'nokia6600',
         'nhl2-agent.flash': 'nokia7650', 'nhl8-agent.flash': 'nokia3650', 'nhl8x-agent.flash': 'nokia3660'}


class Plan:
    def __init__(self, apply):
        self.apply, self.n = apply, 0

    def say(self, msg):
        self.n += 1
        print(('' if self.apply else '[dry run] ') + msg)

    def move(self, src, dst):
        if not src.exists() and not src.is_symlink():
            return False
        if dst.exists() or dst.is_symlink():
            print('skip: %s exists, %s left where it is' % (dst.relative_to(ROOT), src.relative_to(ROOT)))
            return False
        self.say('move %s -> %s' % (src.relative_to(ROOT), dst.relative_to(ROOT)))
        if self.apply:
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.move(str(src), str(dst))
        return True


def live_sessions():
    out = []
    for pid_file in NG.glob('sess-*/qemu.pid'):
        try:
            pid = int(pid_file.read_text().split()[0])
            os.kill(pid, 0)
            out.append(pid_file.parent.name)
        except (ValueError, IndexError, ProcessLookupError, PermissionError, OSError):
            pass
    return out


def tracked(path):
    r = subprocess.run(['git', 'ls-files', '--error-unmatch', str(path)], cwd=ROOT, capture_output=True)
    return r.returncode == 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--apply', action='store_true', help='make the changes (default: only list them)')
    a = ap.parse_args()
    if MARK.exists():
        print('already migrated (%s)' % MARK.relative_to(ROOT))
        return 0
    live = live_sessions()
    if live:
        sys.exit('ngage_migrate: stop these sessions first (ngage_sess.py -s NAME stop): ' + ', '.join(live))
    p = Plan(a.apply)

    # 1. firmware, extraction, generated analysis, evidence
    p.move(EKA1 / 'ngage_rom', EKA1 / 'rh29_rom')
    p.move(EKA1 / 'output', EKA1 / 'rh29/output')
    p.move(EKA1 / 'extracted', EKA1 / 'rh29/extracted')
    if (EKA1 / 'analysis').is_dir():
        for f in sorted((EKA1 / 'analysis').iterdir()):
            if not f.name.startswith('kernel-api-map.') and not tracked(f):
                p.move(f, EKA1 / 'rh29/analysis' / f.name)
    p.move(ROOT / 'build/evidence/ngage', ROOT / 'build/evidence/rh29')

    # 2. the default-named phones: the QD's first, then the NEM-4's into the freed name
    renames = {}                                                    # final phone name -> current name
    if (PHONES / 'ngage.flash').exists() and not (PHONES / 'ngageqd.flash').exists():
        renames['ngageqd'] = 'ngage'
    if (PHONES / 'ngagenem4.flash').exists() and (not (PHONES / 'ngage.flash').exists() or 'ngageqd' in renames):
        renames['ngage'] = 'ngagenem4'
    elif (PHONES / 'ngagenem4.flash').exists():
        print('skip: build/ngage/phones/ngage.flash stays (ngageqd.flash exists), ngagenem4.flash not renamed')

    # 3. what each phone is: the boot check's test phones, then each phone session's recorded model (new names)
    model_of = dict(KNOWN)
    for mf in NG.glob('sess-phone-*/model'):
        cur = mf.parent.name[len('sess-phone-'):]
        final = next((f for f, c in renames.items() if c == cur), cur)
        m = mf.read_text().strip()
        model_of.setdefault(final + '.flash', MODEL_MAP.get(m, m))
    for final, cur in renames.items():
        model_of[final + '.flash'] = {'ngageqd': 'ngageqd', 'ngage': 'ngage'}[final]

    finals = {}                                                     # final phone file name -> its file now
    for f in (PHONES.glob('*.flash') if PHONES.is_dir() else []):
        stem = f.name[:-len('.flash')]
        finals[next((k for k, v in renames.items() if v == stem), stem) + '.flash'] = f

    # 4. session models (read above, before any session directory moves), then the phone renames
    for mf in sorted(NG.glob('sess-*/model')):
        old = mf.read_text().strip()
        if old in MODEL_MAP:
            p.say('%s: model %s -> %s' % (mf.relative_to(ROOT), old, MODEL_MAP[old]))
            if a.apply:
                mf.write_text(MODEL_MAP[old])
    for final in ('ngageqd', 'ngage'):                              # this order: the QD frees 'ngage' first
        if final in renames:
            p.move(PHONES / (renames[final] + '.flash'), PHONES / (final + '.flash'))
            p.move(NG / ('sess-phone-' + renames[final]), NG / ('sess-phone-' + final))

    # 5. tag the model-less flash files whose model is known
    untagged = []
    for name, f in sorted(finals.items()):
        try:
            ver = nf.read(PHONES / name if a.apply else f)[0]
        except (ValueError, OSError):
            continue
        if ver == 2:
            continue
        if name in model_of:
            p.say('tag build/ngage/phones/%s as -M %s' % (name, model_of[name]))
            if a.apply:
                print('  ' + nf.tag(str(PHONES / name), model_of[name]))
        else:
            untagged.append(name)
    if untagged:
        print('left without a model (fine for every machine but -M ngage; ngage_flash.py tag FILE MODEL): '
              + ', '.join(untagged))

    if a.apply:
        NG.mkdir(parents=True, exist_ok=True)
        MARK.write_text('eka1/tools/ngage_migrate.py --apply done\n')
        print('done: %d changes' % p.n)
    else:
        print('%d changes; run again with --apply' % p.n)
    return 0


if __name__ == '__main__':
    sys.exit(main())
