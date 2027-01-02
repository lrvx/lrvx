// A run folder with a missing segment is an error that names the file.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { loadModule } from './load-module.mjs';

const { parseLrvxrunDirectory } = await loadModule('parsers/lrvxrun.ts');

test('a segment that is missing is an error that names it', async () => {
  const header = new DataView(new ArrayBuffer(64));
  header.setUint32(0, 0x4e555246, true); // "FRUN"
  const manifest = new File(
    [JSON.stringify({ segments: [
      { name: 'signals-000.bin', record_kind: 'signals' },
      { name: 'fills-000.bin', record_kind: 'fills' },
    ] })],
    'manifest.json',
  );
  const files = [manifest, new File([header.buffer], 'signals-000.bin')];
  await assert.rejects(parseLrvxrunDirectory(files), /segment fills-000\.bin .*missing/);
  files.push(new File([header.buffer], 'fills-000.bin'));
  assert.deepEqual((await parseLrvxrunDirectory(files)).fills, []);
});
