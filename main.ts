import { readFileSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { setFlagsFromString } from 'node:v8';

// Tune V8 flags before loading solve.js to avoid background JIT compilation CPU overhead on short runs.
setFlagsFromString('--no-incremental-marking --no-maglev --no-turbofan');

const { run } = (await import(new URL('./solve.js', import.meta.url).href)) as {
  run: (input: { old: string; new: string }) => string;
};

const inputDir = process.env.MAKEFUN_INPUT_DIR ?? '/input';
const outputDir = process.env.MAKEFUN_OUTPUT_DIR ?? '/output';

const cases = JSON.parse(readFileSync(join(inputDir, 'cases.json'), 'utf8')) as {
  id: string;
  input: { old: string; new: string };
}[];

const answers = new Array<string>(cases.length);
for (let i = 0; i < cases.length; i++) {
  answers[i] = run(cases[i].input);
}

writeFileSync(join(outputDir, 'answers.json'), JSON.stringify(answers), { mode: 0o644 });
