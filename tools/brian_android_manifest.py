#!/usr/bin/env python3
"""Build the Android download manifests for Brian Lara from the already-published browser fixture.

Nothing new is uploaded: the app fetches exactly the files the browser player fetches. Whole files
come from play/fixture/<path>; the 17 large ones come from play/parts/<sha>.gzdata, whose name IS
the sha-256 of the chunk once decompressed, so each part can be verified after it is unpacked.

  tools/brian_android_manifest.py <work dir> <staged site dir> <out.json>

Two manifests are written, side by side:

  <out.json>              every file -- the full game
  <out>-light.json        the light install: the same files, minus the ones tools/brian_light.py
                          says a player can do without, plus a `substitutions` block telling the
                          app what to open in place of each one left out. Read brian_light.py for
                          what is dropped and what it costs; it is a SUBSET of the same published
                          files, so the light install hosts nothing of its own.

Write them to android/web/brian-lara/, NOT into app/src/main/assets: tools/prepare.py copies that
folder into the assets on every build, so anything placed in the assets directly is deleted the
next time the APK is built.
"""
import hashlib
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import brian_light

BASE = 'https://games.mickykharbanda.com/brian-lara/play/'

def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()

def main():
    work, site, out = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    fixture = work / 'boot-fixture'
    published = json.loads((site / 'brian-lara/play/fixture-manifest.json').read_text())

    # Fails loudly if the light plan would leave the game reaching for a file nobody downloaded.
    light_paths = set(brian_light.check(entry['path'] for entry in published['files']))

    files, light = [], []
    for entry in published['files']:
        rel = entry['path']
        source = fixture / rel
        if not source.is_file():
            sys.exit(f'{rel} is in the published manifest but not in {fixture}')
        # The native build looks for PROFILE_EXE (ICC2007.exe); the fixture calls it
        # ICC2007-analysis.exe. Same file, stored under the name the engine opens.
        stored = 'ICC2007.exe' if rel == 'ICC2007-analysis.exe' else rel
        record = {'path': stored, 'size': entry['size'], 'sha256': sha256(source)}
        if 'parts' in entry:
            record['parts'] = [{
                'url': BASE + p['url'].removeprefix('./'),
                'size': p['size'],
                'gzip': bool(p.get('gzip')),
                # stage_brian_lara.py names each part after the sha-256 of the chunk BEFORE
                # compression, so the name is the hash to check once it is unpacked.
                'sha256': Path(p['url']).stem,
            } for p in entry['parts']]
        else:
            quoted = '/'.join(part.replace('#', '%23').replace('?', '%3F') for part in rel.split('/'))
            record['parts'] = [{'url': BASE + 'fixture/' + quoted, 'size': entry['size'],
                                'gzip': False, 'sha256': record['sha256']}]
        files.append(record)
        if rel in light_paths:
            light.append(record)

    def write(path, records, extra=None):
        total = sum(r['size'] for r in records)
        body = {'version': published['version'], 'bytes': total, **(extra or {}),
                'files': records}
        path.write_text(json.dumps(body, separators=(',', ':')))
        print(f'{len(records)} files, {total:,} bytes -> {path}')

    write(out, files)
    # The rules travel inside the manifest rather than as a hosted file: the app writes
    # substitutions.txt into the game folder itself, so the light install still downloads nothing
    # the full install and the browser player do not already download.
    write(out.with_name(out.stem + '-light' + out.suffix), light,
          {'substitutions': brian_light.text()})

main()
