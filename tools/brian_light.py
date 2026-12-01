#!/usr/bin/env python3
"""The light install of Brian Lara: which of the game's files it skips, and what the engine opens
instead of each one.

The full game is 1,722 files and 3.4 GB over the wire, and most of that is variety rather than
content: every ground is shipped three times over for three crowd sizes and thirteen times over for
thirteen times of day, and six commentators are shipped when a match only ever uses two of them.
The light install keeps ONE of each and tells the engine to open it whenever the game asks for one
of the others.

Why substitute instead of simply leaving files out: the game cannot cope with absence. Asked for a
ground or a commentary bank that is not on disk, it prints "<name> is missing!  This MUST be fixed!"
and then waits for it for ever -- the loading screen never ends. (Measured, both cases, on the
headless build.) Standing in a file it does have keeps the match running.

So the two halves below must always agree: every path `skips()` leaves out has to be caught by a
rule in `rules()`. `check()` proves that against a real file list, and the manifest tool calls it.

What a player loses, in order of how much they would notice:

  - Five of the six commentators. Every match is called by Jonathan Agnew, whichever pair the game
    picks. Agnew's bank has the largest index of the six (3,334 entries against 3,185, 2,649, 2,649
    and 2,498), so every sample any of the others could be asked for is inside it; one that Agnew
    never recorded is simply not spoken, which is a quiet line, not a hang.
  - One time of day. Every match looks like the game's first lighting set, so an afternoon match is
    lit like a morning one.
  - One crowd size. The stands are always as full as the game's "medium" setting.

What a player does NOT lose: any ground (all twenty-two are there), any team (all sixteen), any
player's face, any menu, any mode.

Nothing extra is published for this. The light install downloads a SUBSET of exactly the files the
full install and the browser player download, from the same URLs.
"""

# The one crowd bag and the one lighting pair every ground keeps. The engine loads a ground as
# Stadium<size>.bag plus a TD<time>CC<cloud>.bag pair, and a match was observed loading exactly
# StadiumMedium.bag + TD00CC00.bag + TD00CC05.bag -- so both of that pair stay.
KEEP_CROWD = 'StadiumMedium.bag'
DROP_CROWD = ('StadiumEmpty.bag', 'StadiumFull.bag')
KEEP_LIGHT = ('TD00CC00.bag', 'TD00CC05.bag')
DROP_LIGHT = ('TD01CC00.bag', 'TD02CC00.bag', 'TD03CC00.bag', 'TD04CC00.bag', 'TD05CC00.bag',
              'TD06CC00.bag', 'TD01CC05.bag', 'TD02CC05.bag', 'TD03CC05.bag', 'TD04CC05.bag',
              'TD05CC05.bag')

# The commentator kept, and the five whose names are pointed at him. Agnew is the one with the
# largest index, so no substitution can ask his bank for a sample number it does not hold.
KEEP_VOICE = 'Agnew'
DROP_VOICES = ('Gower', 'Grieg', 'Bishop', 'Lawry', 'Gower_P')


def skips(path):
    """Whether the light install leaves this file (a manifest path, forward slashes) out."""
    parts = path.split('/')
    name = parts[-1]
    if parts[:2] == ['Data', 'Stadiums'] and len(parts) == 5:
        return name in DROP_CROWD or name in DROP_LIGHT
    if parts[:2] == ['Data', 'Audio'] and len(parts) == 3:
        stem, dot, ext = name.rpartition('.')
        return bool(dot) and stem in DROP_VOICES and ext.lower() in ('bin', 'inf')
    return False


def rules():
    """The substitutions.txt lines, as (missing, open-instead) pairs in the engine's own spelling.

    A pair whose first item starts with `*` matches the END of a path, and the `*` in the second
    item stands for everything before the match, so one pair covers all twenty-two grounds. The
    commentary pairs rewrite a PREFIX, which is what keeps a bank and its index together: one rule
    redirects both `.bin` and `.inf`, and an index is only ever valid for its own bank.
    """
    out = [('*\\' + name, '*\\' + KEEP_CROWD) for name in DROP_CROWD]
    for name in DROP_LIGHT:
        out.append(('*\\' + name, '*\\' + KEEP_LIGHT[1 if name.endswith('CC05.bag') else 0]))
    out += [('Data\\Audio\\%s.' % voice, 'Data\\Audio\\%s.' % KEEP_VOICE) for voice in DROP_VOICES]
    return out


def text():
    """substitutions.txt, as the engine reads it from the root of the game folder."""
    lines = ['# Brian Lara, light install: what to open in place of a file that was not downloaded.',
             '# The app writes this from the light manifest; tools/brian_light.py is where it comes',
             '# from. A full install has no such file, and then nothing is substituted.', '']
    lines += ['%s\t%s' % pair for pair in rules()]
    return '\n'.join(lines) + '\n'


def stand_in(path):
    """The path the engine would open instead of `path`, or None if no rule matches it."""
    guest = path.replace('/', '\\')
    for missing, instead in rules():
        if missing.startswith('*'):
            if guest.endswith(missing[1:]):
                return guest[:len(guest) - len(missing) + 1] + instead[1:]
        elif guest.startswith(missing):
            return instead + guest[len(missing):]
    return None


def check(paths):
    """Proves the two halves agree: every skipped path is caught by a rule, and every rule lands on
    a path that IS kept. Returns the kept paths. Raises if a player could meet a missing file."""
    paths = list(paths)
    kept = [p for p in paths if not skips(p)]
    keepset = set(kept)
    for path in paths:
        if not skips(path):
            continue
        stand = stand_in(path)
        if stand is None:
            raise SystemExit('light install drops %s with nothing to open in its place' % path)
        if stand.replace('\\', '/') not in keepset:
            raise SystemExit('light install sends %s to %s, which it does not keep either'
                             % (path, stand))
    return kept


if __name__ == '__main__':
    import json
    import sys
    from pathlib import Path
    published = json.loads(Path(sys.argv[1]).read_text())
    files = {f['path']: f['size'] for f in published['files']}
    kept = check(files)
    full, light = sum(files.values()), sum(files[p] for p in kept)
    sys.stdout.write(text())
    print('\n%d of %d files, %.2f GB of %.2f GB unpacked'
          % (len(kept), len(files), light / 1e9, full / 1e9))
