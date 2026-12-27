#!/usr/bin/env python3
"""Free the disk space that compiled leftovers take under scratch/. Sources, notes and logs stay.

  prune_compiled.py <dir>...            report only
  prune_compiled.py --delete <dir>...   delete
  --idle <hours>                        only a <dir> in which nothing changed for that long

Removed below each <dir>: compiled files (Mach-O / ELF / PE programs and objects, archives, LLVM
bitcode, recognised by content), `.ll` dumps, `.dSYM` bundles, `.cflat` compiler caches and renamed
copies of one, and the JSON the compiler writes (`*.cflat-dep.json`, `*.time-trace.json`). Other `.json` stays.
Every <dir> must be a real directory inside this checkout's scratch/. Skipped, with a note: a
folder holding a git checkout or a `.keep-built` file (a built tool still in use), and a <dir> that a running process names. Links are never followed.
"""
import os, shutil, subprocess, sys, time

MAGIC = (b'\xcf\xfa\xed\xfe', b'\xce\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\x7fELF', b'!<ar', b'BC\xc0\xde',
         b'\xde\xc0\x17\x0b')

TEXT = ('.cb', '.c', '.h', '.hpp', '.cpp', '.md', '.txt', '.py', '.sh', '.json', '.log', '.diff', '.patch')
GENERATED = ('.cflat-dep.json', '.time-trace.json', '.ll')

def compiled(path, name):
    if name.endswith(GENERATED):
        return True
    if name.endswith(TEXT):
        return False
    try:
        with open(path, 'rb') as f:
            head = f.read(4)
    except OSError:
        return False
    return head in MAGIC or (head[:2] == b'MZ' and name.lower().endswith(('.exe', '.dll', '.obj')))

def cache_copy(path):
    """A compiler cache under another name: parser tables beside one of the cache's own folders."""
    return os.path.isfile(os.path.join(path, 'parser_tables.bin')) and any(
        os.path.isdir(os.path.join(path, sub)) for sub in ('runtime', 'cheaders', 'macsdk'))

def visit(path, found, newest):
    """Collects (path, bytes, is_dir) of every compiled item; returns the newest change below path."""
    with os.scandir(path) as it:
        entries = list(it)
    if any(e.name in ('.git', '.keep-built') for e in entries):
        print(f'SKIP {path}: a git checkout or marked .keep-built')
        return newest
    for e in entries:
        if e.is_symlink():
            continue
        st = e.stat(follow_symlinks=False)
        newest = max(newest, st.st_mtime)
        if e.is_dir():
            if e.name == '.cflat' or e.name.endswith('.dSYM') or cache_copy(e.path):
                total = 0
                for root, _, files in os.walk(e.path):
                    total += sum(os.lstat(os.path.join(root, f)).st_blocks * 512 for f in files)
                found.append((e.path, total, True))
            else:
                newest = visit(e.path, found, newest)
        elif e.is_file() and compiled(e.path, e.name):
            found.append((e.path, st.st_blocks * 512, False))
    return newest

def main():
    args = sys.argv[1:]
    delete = '--delete' in args
    idle = 0.0
    if '--idle' in args:
        at = args.index('--idle')
        idle = float(args[at + 1])
        del args[at:at + 2]
    dirs = [a for a in args if a != '--delete']
    if not dirs or any(a.startswith('-') for a in dirs):
        sys.exit(__doc__)
    here = os.path.dirname(os.path.realpath(__file__))
    scratch = os.path.join(os.path.realpath(os.path.join(here, '..', '..', '..')), 'scratch')
    me = {str(os.getpid()), str(os.getppid())}
    running = [l for l in subprocess.run(['ps', '-axo', 'pid=,command='], capture_output=True, text=True).stdout
               .splitlines() if l.split(None, 1)[0] not in me and 'prune_compiled' not in l]
    failed = False
    for d in dirs:
        real = os.path.realpath(d)
        if os.path.islink(d.rstrip('/')) or not os.path.isdir(real) or not real.startswith(scratch + os.sep):
            print(f'REFUSED {d}: not a real folder inside {scratch}'); failed = True; continue
        if any(real + '/' in l or l.endswith(real) for l in running):
            print(f'SKIP {d}: a running process uses it'); continue
        found = []
        hours = (time.time() - visit(real, found, os.stat(real).st_mtime)) / 3600
        if not found:
            continue
        if hours < idle:
            print(f'SKIP {d}: changed {hours:.1f} h ago'); continue
        if delete:
            for path, _, is_dir in found:
                shutil.rmtree(path) if is_dir else os.unlink(path)
        print(f"{'freed' if delete else 'would free'} {sum(f[1] for f in found) / 1e9:7.2f} GB  {len(found):6} items  {d}")
    sys.exit(1 if failed else 0)

main()
