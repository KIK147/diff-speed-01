import { readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { setFlagsFromString } from 'node:v8';

setFlagsFromString('--no-incremental-marking --no-maglev --no-turbofan');
const { run } = await import(new URL('./solve.js', import.meta.url).href);
const i = process.env.MAKEFUN_INPUT_DIR || '/input';
const o = process.env.MAKEFUN_OUTPUT_DIR || '/output';
const cases = JSON.parse(readFileSync(join(i, 'cases.json'), 'utf8'));
const answers = new Array(cases.length);
for (let k = 0; k < cases.length; k++) answers[k] = run(cases[k].input);
writeFileSync(join(o, 'answers.json'), JSON.stringify(answers), { mode: 0o644 });
