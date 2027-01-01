// A dropped folder is read to the end, however many files it has.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { loadModule } from './load-module.mjs';

const { collectEntry } = await loadModule('collect-entry.ts');

const fileEntry = (name) => ({
  isFile: true,
  isDirectory: false,
  name,
  file: (resolve) => resolve(new File(['x'], name)),
});

// Like Chromium: at most 100 entries for each call, then an empty list.
const dirEntry = (name, children) => ({
  isFile: false,
  isDirectory: true,
  name,
  createReader: () => {
    let next = 0;
    return {
      readEntries: (resolve) => {
        resolve(children.slice(next, next + 100));
        next += 100;
      },
    };
  },
});

test('collectEntry reads a folder with 250 files', async () => {
  const names = Array.from({ length: 250 }, (_, i) => `seg-${i}.bin`);
  const sub = dirEntry('sub', [fileEntry('inner.bin')]);
  const out = [];
  await collectEntry(dirEntry('tape', [...names.map(fileEntry), sub]), '', out);
  assert.deepEqual(
    out.map((f) => f.webkitRelativePath),
    [...names.map((n) => `tape/${n}`), 'tape/sub/inner.bin'],
  );
});

test('collectEntry reads a folder with exactly 100 files and an empty one', async () => {
  const out = [];
  await collectEntry(dirEntry('tape', Array.from({ length: 100 }, (_, i) => fileEntry(`${i}`))), '', out);
  assert.equal(out.length, 100);
  await collectEntry(dirEntry('empty', []), '', out);
  assert.equal(out.length, 100);
});
