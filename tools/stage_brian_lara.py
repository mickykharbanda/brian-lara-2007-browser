#!/usr/bin/env python3
"""Stage the prepared Brian Lara browser player and its game files for Pages."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil

PART_SIZE = 20 * 1024 * 1024
ROOT_FILES = ('ICC2007-analysis.exe', 'ICC2007-vmstate.bin', 'radial.cdb')
# No netplay.js: Brian Lara is solo only. Online 1v1 is Cricket 07's (functions/cricket07/play/netplay).
WEB_FILES = ('index.html', 'loader.js', 'audio-worklet.js', 'LICENSE',
             # index.html loads these itself; without them the page 404s and falls back to a system font.
             'inter-latin.woff2', 'inter-latin-ext.woff2', 'inter-LICENSE.txt',
             'micky.jpg')   # the loading screen's avatar

def stage(work, site):
    player = site / 'brian-lara/play'
    player.mkdir(parents=True, exist_ok=True)
    for name in WEB_FILES:
        shutil.copy2(work / 'runtime/web' / name, player / name)
    html = player / 'index.html'
    text = html.read_text().replace('Brian Lara 2007 startup test', 'Brian Lara International Cricket 2007')
    assert 'go-online' not in text and 'netplay' not in text, 'the Brian Lara player must not offer online play'
    html.write_text(text)
    (player / 'build').mkdir(exist_ok=True)
    for name in ('recomp.js', 'recomp.wasm'):
        shutil.copy2(work / 'runtime/build_web/www' / name, player / 'build' / name)
    loader = player / 'loader.js'
    script = loader.read_text()
    script = script.replace("const OPFS_DIR = 'rcgame';", "const OPFS_DIR = 'brian-lara-2007';")
    first = script.index("      const source = await fetch('./fixture/' + path);")
    last = script.index('      done += file.size;', first)
    script = script[:first] + '''      if (await alreadyInstalled(dir, file)) { done += file.size; $('progress').value = done / total; continue; }
      const destination = await fileHandle(dir, file.path, true);
      const writer = await destination.createWritable();
      try {
        const parts = file.parts || [{ url: './fixture/' + path, size: file.size }];
        let written = 0;
        for (const part of parts) {
          const response = await fetch(part.url);
          if (!response.ok || !response.body) throw new Error('Could not load ' + file.path);
          const body = part.gzip ? response.body.pipeThrough(new DecompressionStream('gzip')) : response.body;
          const reader = body.getReader();
          let size = 0;
          try {
            while (true) {
              const { done: finished, value } = await reader.read();
              if (finished) break;
              size += value.byteLength;
              if (size > part.size) throw new Error('Unexpected size for ' + file.path);
              await writer.write(value);
            }
          } finally {
            await reader.cancel();
          }
          if (size !== part.size) throw new Error('Incomplete download for ' + file.path);
          written += size;
        }
        if (written !== file.size) throw new Error('Incomplete file ' + file.path);
        await writer.close();
      } catch (error) {
        await writer.abort();
        throw error;
      }
''' + script[last:]
    loader.write_text(script.replace('Loading local test files', 'Downloading game files').replace('The local test files could not be listed.', 'The game download is unavailable.'))
    fixture = work / 'boot-fixture'
    files = [fixture / name for name in ROOT_FILES]
    files += sorted(f for f in (fixture / 'Data').rglob('*') if f.is_file() and not f.is_symlink()
                    and not any(p.startswith('.') for p in f.relative_to(fixture).parts))
    records = []
    for source in files:
        relative = source.relative_to(fixture)
        size = source.stat().st_size
        record = {'path':relative.as_posix(), 'size':size, 'modified':source.stat().st_mtime_ns}
        if size <= PART_SIZE:
            destination = player / 'fixture' / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            if not destination.exists():
                try:
                    os.link(source, destination)
                except OSError:
                    shutil.copy2(source, destination)
        else:
            record['parts'] = []
            (player / 'parts').mkdir(exist_ok=True)
            with source.open('rb') as data:
                while chunk := data.read(PART_SIZE):
                    digest = hashlib.sha256(chunk).hexdigest()
                    encoded = gzip.compress(chunk, compresslevel=3, mtime=0)
                    use_gzip = len(encoded) < len(chunk)
                    name = digest + ('.gzdata' if use_gzip else '.bin')
                    destination = player / 'parts' / name
                    if not destination.exists():
                        destination.write_bytes(encoded if use_gzip else chunk)
                    record['parts'].append({'url':'./parts/' + name, 'size':len(chunk), 'gzip':use_gzip})
        records.append(record)
    version = hashlib.sha256(json.dumps(records).encode()).hexdigest()
    (player / 'fixture-manifest.json').write_text(json.dumps({'version':version,'files':records}))
    headers = site / '_headers'
    rule = ('\n/brian-lara/play/*\n  Cross-Origin-Opener-Policy: same-origin\n'
            '  Cross-Origin-Embedder-Policy: require-corp\n  Cross-Origin-Resource-Policy: same-origin\n')
    if '/brian-lara/play/*' not in headers.read_text():
        with headers.open('a') as out:
            out.write(rule)
    print(f'{len(records)} game files, {sum(r["size"] for r in records):,} bytes')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('work', type=Path, help='Path containing runtime/ and boot-fixture/')
    parser.add_argument('site', type=Path)
    args = parser.parse_args()
    stage(args.work, args.site)
