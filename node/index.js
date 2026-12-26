const fs = require('fs');
const path = require('path');

const key = `${process.platform}-${process.arch}`;
const prebuilt = path.join(__dirname, 'prebuilds', key, 'lrvx_node.node');
const local = path.join(__dirname, 'build', 'Release', 'lrvx_node.node');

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
  const error = new Error(
    `${headline}\nTried:\n${failures.map((f) => `  - ${f}`).join('\n')}`,
    { cause: firstError },
  );
  throw error;
}

const native = loadNative();

const composite = require('./lib/composite');
const dex = require('./lib/dex');

module.exports = Object.assign({}, native, { composite, dex });
