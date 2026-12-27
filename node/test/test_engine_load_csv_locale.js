'use strict';
/**
 * node/test/test_engine_load_csv_locale.js -- Engine.loadCsv keeps the
 * fraction of a number under a comma locale (#871).
 *
 * parseCsv (node/src/engine.h) has its own number reader. It used std::stod,
 * which follows the C locale, so in a process whose locale writes a comma as
 * the decimal separator 101.75 was read as 101, with no error. JavaScript has
 * no setlocale: a native library loaded into the process calls it, as GTK
 * does. The test builds such a library with the C compiler and loads it. It
 * skips itself on Windows, without a C compiler, and on a machine that has no
 * such locale.
 *
 * Run from repo root:
 *   cd node && node test/test_engine_load_csv_locale.js
 */

const { spawnSync } = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');
const lrvx = require(path.join(__dirname, '..'));

let passed = 0;
let failed = 0;
function check(cond, msg) {
  if (cond) { passed++; console.log(`  ok  ${msg}`); }
  else { failed++; console.error(`  FAIL  ${msg}`); }
}

// Runs setlocale when it is loaded and leaves the name of the locale in the
// environment, or nothing when the machine has none with a decimal comma.
const SOURCE = `
#include <locale.h>
#include <stdlib.h>

__attribute__((constructor)) static void use_comma_locale(void)
{
  static const char* const names[] = {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8",
                                      "fr_FR.utf8",  "ru_RU.UTF-8", "ru_RU.utf8",
                                      "it_IT.UTF-8", "es_ES.UTF-8", "pt_BR.UTF-8"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
  {
    if (setlocale(LC_ALL, names[i]) != NULL && localeconv()->decimal_point[0] == ',')
    {
      setenv("LRVX_TEST_COMMA_LOCALE", names[i], 1);
      return;
    }
  }
  setlocale(LC_ALL, "C");
}
`;

// Returns the name of the locale the process is now in, or null and the
// reason there is none.
function useCommaLocale(dir) {
  if (process.platform === 'win32') return [null, 'no setlocale helper for Windows'];
  const source = path.join(dir, 'comma_locale.c');
  const library = path.join(dir, 'comma_locale.node');
  fs.writeFileSync(source, SOURCE);
  const cc = spawnSync('cc', ['-shared', '-fPIC', '-o', library, source], { encoding: 'utf8' });
  if (cc.error) return [null, `no C compiler (${cc.error.code})`];
  if (cc.status !== 0) throw new Error(`cc failed: ${cc.stderr}`);
  // The library is not an addon, so dlopen throws, after its constructor ran.
  try { process.dlopen({ exports: {} }, library); } catch (e) { /* expected */ }
  const name = process.env.LRVX_TEST_COMMA_LOCALE;
  return name ? [name, null] : [null, 'no locale with a decimal comma on this machine'];
}

const COLUMNS = {
  open: [100.5, 100.75, 101.25],
  high: [101.75, 102.5, 101.5],
  low: [99.25, 100.25, 100.25],
  close: [100.75, 101.25, 100.5],
  volume: [1.5, 2.25, 0.0001],
};

const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'lrvx-csv-locale-'));
try {
  const csv = path.join(dir, 'bars.csv');
  fs.writeFileSync(csv, [
    'timestamp,open,high,low,close,volume',
    '1700000000000,100.5,101.75,99.25,100.75,1.5',
    '1700000060000,+100.75, 102.5,100.25,101.25,2.25',
    '1700000120000,101.25,101.5,1.0025e2,100.5,0.0001',
  ].join('\n') + '\n');

  const load = (where) => {
    const engine = new lrvx.Engine(1000, 0);
    engine.loadCsv(csv, 'BTCUSDT');
    for (const [column, want] of Object.entries(COLUMNS)) {
      const got = Array.from(engine[column]('BTCUSDT'));
      check(JSON.stringify(got) === JSON.stringify(want), `${where}: ${column} is ${want} (got ${got})`);
    }
  };

  load('C locale');
  const [name, reason] = useCommaLocale(dir);
  if (name === null) {
    console.log(`  skip  ${reason}`);
  } else {
    load(name);
  }
} finally {
  fs.rmSync(dir, { recursive: true, force: true });
}

console.log(`\n${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
