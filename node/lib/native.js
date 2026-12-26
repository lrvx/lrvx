'use strict';

const fs = require('fs');
const path = require('path');

const root = path.join(__dirname, '..');
const key = `${process.platform}-${process.arch}`;
const prebuilt = path.join(root, 'prebuilds', key, 'lrvx_node.node');
const local = path.join(root, 'build', 'Release', 'lrvx_node.node');

function loadNative() {
  const candidates = [prebuilt, local];
  const failures = [];
  let firstError;

  for (const candidate of candidates) {
    try {
      return require(candidate);
    } catch (err) {
      if (!firstError) firstError = err;
      const reason = err && err.message ? err.message : String(err);
      failures.push(`${candidate}: ${reason}`);
    }
  }

  const missingPrebuilt = !fs.existsSync(prebuilt);
  const headline = missingPrebuilt
    ? `No lrvx native build found for platform ${key}.`
    : `Failed to load lrvx native build for platform ${key}.`;
  throw new Error(
    `${headline}\nTried:\n${failures.map((f) => `  - ${f}`).join('\n')}`,
    { cause: firstError },
  );
}

module.exports = loadNative();
