const assert = require('assert');
const fs = require('fs');
const Module = require('module');
const os = require('os');
const path = require('path');

const SRC_INDEX = path.join(__dirname, '..', 'index.js');
const SRC_LIB = path.join(__dirname, '..', 'lib');
const KEY = `${process.platform}-${process.arch}`;
const ENTRIES = ['index.js', path.join('lib', 'dex.js')];

function makeSandbox() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-loader-'));
  fs.copyFileSync(SRC_INDEX, path.join(dir, 'index.js'));
  fs.mkdirSync(path.join(dir, 'lib'), { recursive: true });
  fs.copyFileSync(path.join(SRC_LIB, 'native.js'), path.join(dir, 'lib', 'native.js'));
  fs.copyFileSync(path.join(SRC_LIB, 'dex.js'), path.join(dir, 'lib', 'dex.js'));
  fs.writeFileSync(path.join(dir, 'lib', 'composite.js'), 'module.exports = { composite: true };\n');
  return dir;
}

function loadFrom(dir, entry) {
  const resolved = path.join(dir, entry);
  delete require.cache[require.resolve(resolved)];
  return require(resolved);
}

function withFakeNodeExt(fn) {
  const orig = Module._extensions['.node'];
  Module._extensions['.node'] = function fakeNode(mod, filename) {
    const content = fs.readFileSync(filename, 'utf8');
    if (content.startsWith('FAKE:')) {
      mod.exports = { source: content.slice(5).trim() };
      return;
    }
    return orig.call(this, mod, filename);
  };
  try {
    fn();
  } finally {
    Module._extensions['.node'] = orig;
  }
}

// Case 1: neither prebuilt nor local build exists.
for (const entry of ENTRIES) {
  const dir = makeSandbox();
  try {
    const prebuilt = path.join(dir, 'prebuilds', KEY, 'lrvx_node.node');
    const local = path.join(dir, 'build', 'Release', 'lrvx_node.node');
    let caught;
    try {
      loadFrom(dir, entry);
    } catch (err) {
      caught = err;
    }
    assert.ok(caught instanceof Error, `${entry}: expected an Error when no native build exists`);
    assert.ok(caught.message.includes(KEY), `${entry}: expected platform ${KEY} in message: ${caught.message}`);
    assert.match(caught.message, /no .*build/i);
    assert.ok(caught.message.includes(prebuilt), `${entry}: expected prebuilt path in message`);
    assert.ok(caught.message.includes(local), `${entry}: expected local build path in message`);
    assert.ok(caught.cause instanceof Error, `${entry}: expected first error attached as cause`);
    assert.ok(caught.cause.message.includes(prebuilt), `${entry}: expected cause to be the prebuilt error`);
    console.log(`ok: ${entry}: missing prebuilt and local build`);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

// Case 2: damaged prebuilt file and no local build.
for (const entry of ENTRIES) {
  const dir = makeSandbox();
  try {
    const prebuilt = path.join(dir, 'prebuilds', KEY, 'lrvx_node.node');
    const local = path.join(dir, 'build', 'Release', 'lrvx_node.node');
    fs.mkdirSync(path.dirname(prebuilt), { recursive: true });
    fs.writeFileSync(prebuilt, 'not a native addon\n');
    let caught;
    try {
      loadFrom(dir, entry);
    } catch (err) {
      caught = err;
    }
    assert.ok(caught instanceof Error, `${entry}: expected an Error when prebuilt is damaged`);
    assert.ok(caught.message.includes(prebuilt), `${entry}: expected prebuilt path in message`);
    assert.ok(caught.message.includes(local), `${entry}: expected local build path in message`);
    assert.ok(caught.cause instanceof Error, `${entry}: expected damaged prebuilt error as cause`);
    assert.ok(caught.message.includes(caught.cause.message), `${entry}: expected prebuilt failure reason in message`);
    assert.ok(!/no .*build found/i.test(caught.message), `${entry}: should not say missing when prebuilt exists`);
    console.log(`ok: ${entry}: damaged prebuilt preserves original reason and cause`);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

// Case 3: prebuilt still wins when present and valid.
for (const entry of ENTRIES) {
  const dir = makeSandbox();
  try {
    const prebuilt = path.join(dir, 'prebuilds', KEY, 'lrvx_node.node');
    const local = path.join(dir, 'build', 'Release', 'lrvx_node.node');
    fs.mkdirSync(path.dirname(prebuilt), { recursive: true });
    fs.mkdirSync(path.dirname(local), { recursive: true });
    fs.writeFileSync(prebuilt, 'FAKE:prebuilt\n');
    fs.writeFileSync(local, 'FAKE:local\n');
    withFakeNodeExt(() => {
      const loaded = loadFrom(dir, entry);
      if (entry === 'index.js') {
        assert.strictEqual(loaded.source, 'prebuilt');
      } else {
        assert.strictEqual(typeof loaded.Token, 'function');
        assert.strictEqual(typeof loaded.UniswapV2, 'function');
      }
    });
    console.log(`ok: ${entry}: prebuilt wins over local build`);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

// Case 4: falls back to local build when prebuilt fails.
for (const entry of ENTRIES) {
  const dir = makeSandbox();
  try {
    const prebuilt = path.join(dir, 'prebuilds', KEY, 'lrvx_node.node');
    const local = path.join(dir, 'build', 'Release', 'lrvx_node.node');
    fs.mkdirSync(path.dirname(prebuilt), { recursive: true });
    fs.mkdirSync(path.dirname(local), { recursive: true });
    fs.writeFileSync(prebuilt, 'not a native addon\n');
    fs.writeFileSync(local, 'FAKE:local\n');
    withFakeNodeExt(() => {
      const loaded = loadFrom(dir, entry);
      if (entry === 'index.js') {
        assert.strictEqual(loaded.source, 'local');
      } else {
        assert.strictEqual(typeof loaded.Token, 'function');
        assert.strictEqual(typeof loaded.UniswapV2, 'function');
      }
    });
    console.log(`ok: ${entry}: falls back to local build when prebuilt fails`);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

console.log('node native loader test ok');
