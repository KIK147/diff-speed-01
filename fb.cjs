const { readFileSync, writeFileSync } = require('node:fs');
const { join } = require('node:path');
const { setFlagsFromString } = require('node:v8');
setFlagsFromString('--no-incremental-marking --no-maglev --no-turbofan');
import('./solve.js').then(({ run }) => {
  const i = process.env.MAKEFUN_INPUT_DIR || '/input';
  const o = process.env.MAKEFUN_OUTPUT_DIR || '/output';
  const cs = JSON.parse(readFileSync(join(i, 'cases.json'), 'utf8'));
  writeFileSync(join(o, 'answers.json'), JSON.stringify(cs.map(c => run(c.input))), { mode: 0o644 });
});
