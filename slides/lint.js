// Pre-compile lint: reject non-ASCII quotes / full-width punctuation in slide sources.
const fs = require('fs');
const path = require('path');

const DIR = path.join(__dirname);
// Smart quotes, CJK punctuation, em/en dash, ellipsis, non-breaking space.
const BAD = /[“”‘’、。，；：！？（）—–… ]/g;

let ok = true;
for (const f of fs.readdirSync(DIR)) {
  if (!/\.js$/.test(f) || f === 'lint.js') continue;
  const lines = fs.readFileSync(path.join(DIR, f), 'utf8').split('\n');
  lines.forEach((line, i) => {
    const m = line.match(BAD);
    if (m) {
      console.error(`NON-ASCII in slides/${f}:${i + 1} -> ${JSON.stringify(m)}`);
      ok = false;
    }
  });
}
if (!ok) {
  console.error('FIX non-ASCII characters before compiling!');
  process.exit(1);
}
console.log('Pre-compile lint passed.');
