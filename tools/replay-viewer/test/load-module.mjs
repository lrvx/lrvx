// Node 20 cannot import .ts files, so transpile a module of src/ that has no
// runtime imports and load the result as a data: module.
import { readFileSync } from 'node:fs';
import ts from 'typescript';

export async function loadModule(path) {
  const source = readFileSync(new URL('../src/' + path, import.meta.url), 'utf8');
  const js = ts.transpileModule(source, {
    compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.ES2022 },
  }).outputText;
  return import('data:text/javascript;base64,' + Buffer.from(js).toString('base64'));
}
