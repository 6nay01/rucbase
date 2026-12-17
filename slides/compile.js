const fs = require('fs');
const path = require('path');
const pptxgen = require('pptxgenjs');

const { createElementMapRecorder } = require('../tools/pptx/scripts/mavis-ppt-map.cjs');

const DECK_NAME = 'RUCBase-存储管理与索引管理-验收报告';
const OUT_DIR = path.join(__dirname, 'output');
const OUT_PPTX = path.join(OUT_DIR, `${DECK_NAME}.pptx`);

const pres = new pptxgen();
pres.layout = 'LAYOUT_16x9';
pres.author = '石岩';
pres.company = 'RUCBase Lab';
pres.title = 'RUCBase 存储管理与索引管理 实验验收报告';
pres.subject = 'Lab 1 存储管理 + Lab 2 索引管理';

// Palette 10 "Education & Charts" from references/design-system.md.
const theme = {
  primary: '264653',
  secondary: '2A9D8F',
  accent: 'E76F51',
  light: 'E9C46A',
  bg: 'FFFFFF',
};

const slideFiles = fs
  .readdirSync(__dirname)
  .filter((f) => /^slide-\d+\.js$/.test(f))
  .sort();

const elementMap = createElementMapRecorder({
  fileName: `${DECK_NAME}.pptx`,
  filePath: OUT_PPTX,
  layout: { name: 'LAYOUT_16x9', widthIn: 10, heightIn: 5.625 },
  expectedSlideCount: slideFiles.length,
});
pres.__mavisElementMap = elementMap;

slideFiles.forEach((f) => {
  require(path.join(__dirname, f)).createSlide(pres, theme);
});

fs.mkdirSync(OUT_DIR, { recursive: true });

pres
  .writeFile({ fileName: OUT_PPTX })
  .then(() => {
    elementMap.assertComplete({ slideCount: slideFiles.length });
    elementMap.writeFile(path.join(OUT_DIR, `${DECK_NAME}.mavis-ppt-map.json`));
    console.log(`Compiled ${slideFiles.length} slides -> ${OUT_PPTX}`);
  })
  .catch((err) => {
    console.error('COMPILE FAILED:', err);
    process.exit(1);
  });
