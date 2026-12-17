// Shared layout helpers for the RUCBase acceptance deck.
// Canvas: LAYOUT_16x9 = 10.0" x 5.625".
const {
  addMappedText,
  addMappedShape,
  addMappedImage,
} = require('../tools/pptx/scripts/mavis-ppt-map.cjs');

const W = 10;
const H = 5.625;
const M = 0.45;
const CW = W - 2 * M; // 9.10
const BODY_TOP = 1.16;
const BODY_BOT = 5.00;

// Absolute path helper for repository images (pptxgenjs resolves media
// relative to the process working directory).
const IMG = (name) => require('path').join(__dirname, '..', 'docs', 'pics', name);

const FONT = 'Microsoft YaHei';
const MONO = 'Consolas';

// Neutral scale from references/design-system.md (white / gray scales).
const NEUTRAL = {
  panel: 'F5F5F5',
  panelAlt: 'FAFAFA',
  border: 'E0E0E0',
  borderLight: 'EDEDED',
  muted: '737373',
  faint: 'A3A3A3',
  ink: '264653',
};

// Creates a slide plus a mapped-element context. Every element id is namespaced
// by the slide id so the recorder's global uniqueness check stays satisfied.
function newSlide(pres, theme, meta) {
  const slide = pres.addSlide();
  const map = pres.__mavisElementMap;
  map?.startSlide({
    slideNumber: meta.n,
    slideId: meta.id,
    title: meta.title,
    chapterId: meta.chapterId,
  });

  const src = { file: `slides/${meta.file}`, method: 'addText' };

  const c = {
    slide,
    map,
    pres,
    theme,
    n: meta.n,
    id: meta.id,
    file: meta.file,
    eid: (suffix) => `${meta.id}.${suffix}`,
    text(o) {
      addMappedText(slide, map, {
        source: src,
        ...o,
        options: { fontFace: FONT, margin: 0, ...(o.options || {}) },
      });
    },
    shape(o) {
      const { type, elementId, role, fill, line, options } = o;
      const shapeOptions = { ...(options || {}) };
      if (fill !== undefined) shapeOptions.fill = fill;
      if (line !== undefined) shapeOptions.line = line;
      addMappedShape(slide, map, type, {
        elementId,
        role,
        x: o.x,
        y: o.y,
        w: o.w,
        h: o.h,
        options: shapeOptions,
        source: { file: `slides/${meta.file}`, method: 'addShape' },
      });
    },
    image(o) {
      addMappedImage(slide, map, {
        source: { file: `slides/${meta.file}`, method: 'addImage' },
        ...o,
      });
    },
    chart(o) {
      // Charts have no mapped helper; record the chart box directly.
      slide.addChart(o.type, o.data, o.options);
      map?.recordElement({
        elementId: o.elementId,
        kind: 'chart',
        role: 'chart',
        x: o.options.x,
        y: o.options.y,
        w: o.options.w,
        h: o.options.h,
        style: { chartType: o.type },
        source: { file: `slides/${meta.file}`, method: 'addChart' },
      });
    },
    table(o) {
      const rowH = o.options.rowH || 0.3;
      const h = o.options.h || o.rows.length * rowH;
      slide.addTable(o.rows, { ...o.options, h });
      map?.recordElement({
        elementId: o.elementId,
        kind: 'table',
        role: 'table',
        x: o.options.x,
        y: o.options.y,
        w: o.options.w,
        h,
        style: { rowH },
        source: { file: `slides/${meta.file}`, method: 'addTable' },
      });
    },
  };
  return c;
}

// Standard content-slide chrome: kicker, title, optional deck, footer rule, page badge.
function chrome(c, theme, spec) {
  const { kicker, title, sub, source } = spec;
  c.slide.background = { color: theme.bg };

  c.shape({
    elementId: c.eid('kicker.dot'),
    role: 'decorative',
    type: c.pres.shapes.RECTANGLE,
    x: M,
    y: 0.228,
    w: 0.105,
    h: 0.105,
    fill: { color: theme.accent },
    line: { color: theme.accent, width: 0 },
  });
  c.text({
    elementId: c.eid('kicker'),
    role: 'label',
    text: kicker,
    x: M + 0.2,
    y: 0.14,
    w: 6.6,
    h: 0.26,
    options: {
      fontSize: 10.5,
      color: theme.secondary,
      charSpacing: 1.4,
      valign: 'middle',
    },
  });
  c.text({
    elementId: c.eid('title'),
    role: 'title',
    text: title,
    x: M,
    y: 0.40,
    w: CW,
    h: 0.50,
    options: {
      fontSize: 25,
      bold: true,
      color: theme.primary,
      valign: 'middle',
      fit: 'shrink',
    },
  });
  if (sub) {
    c.text({
      elementId: c.eid('subtitle'),
      role: 'subtitle',
      text: sub,
      x: M,
      y: 0.90,
      w: CW,
      h: 0.24,
      options: { fontSize: 11.5, color: NEUTRAL.muted, valign: 'middle' },
    });
  }

  c.shape({
    elementId: c.eid('footer.rule'),
    role: 'decorative',
    type: c.pres.shapes.RECTANGLE,
    x: M,
    y: 5.06,
    w: CW,
    h: 0.012,
    fill: { color: NEUTRAL.borderLight },
    line: { color: NEUTRAL.borderLight, width: 0 },
  });
  if (source) {
    c.text({
      elementId: c.eid('source'),
      role: 'source',
      text: source,
      x: M,
      y: 5.13,
      w: 7.6,
      h: 0.26,
      options: { fontSize: 8.5, color: NEUTRAL.faint, valign: 'middle' },
    });
  }
  c.text({
    elementId: c.eid('page'),
    role: 'pageNumber',
    text: String(c.n).padStart(2, '0'),
    x: 9.2,
    y: 5.13,
    w: 0.5,
    h: 0.26,
    options: { fontSize: 10, color: NEUTRAL.muted, align: 'right', valign: 'middle' },
  });
}

// Flat panel used as a content block.
function panel(c, theme, o) {
  const fill = o.fill || NEUTRAL.panel;
  c.shape({
    elementId: o.id,
    role: 'card',
    type: c.pres.shapes.RECTANGLE,
    x: o.x,
    y: o.y,
    w: o.w,
    h: o.h,
    fill: { color: fill },
    line: { color: o.border || NEUTRAL.border, width: 0.75 },
  });
  if (o.accent) {
    c.shape({
      elementId: `${o.id}.accent`,
      role: 'decorative',
      type: c.pres.shapes.RECTANGLE,
      x: o.x,
      y: o.y,
      w: 0.05,
      h: o.h,
      fill: { color: o.accent },
      line: { color: o.accent, width: 0 },
    });
  }
}

// Small filled chip used for tags, steps and legend keys.
function chip(c, theme, o) {
  c.shape({
    elementId: o.id,
    role: 'decorative',
    type: c.pres.shapes.RECTANGLE,
    x: o.x,
    y: o.y,
    w: o.w,
    h: o.h,
    fill: { color: o.fill },
    line: { color: o.line || o.fill, width: 0.75 },
  });
  if (o.text !== undefined) {
    c.text({
      elementId: `${o.id}.label`,
      role: 'label',
      text: o.text,
      x: o.x,
      y: o.y,
      w: o.w,
      h: o.h,
      options: {
        fontSize: o.fontSize || 10,
        color: o.color || 'FFFFFF',
        align: o.align || 'center',
        valign: 'middle',
        bold: o.bold !== false,
      },
    });
  }
}

// Panel title line placed inside a panel.
function panelTitle(c, theme, o) {
  c.text({
    elementId: o.id,
    role: 'heading',
    text: o.text,
    x: o.x,
    y: o.y,
    w: o.w,
    h: o.h || 0.26,
    options: {
      fontSize: o.fontSize || 12.5,
      bold: true,
      color: o.color || theme.primary,
      valign: 'middle',
    },
  });
}

// Bullet list helper. Each item may be:
//   'plain text'                     -> one normal run
//   { t: 'bold text' }               -> one bold run
//   [ { t: 'bold' }, { t: 'normal' } ] -> mixed runs inside one bullet
//
// NOTE: PptxGenJS starts a new paragraph for every run that carries a
// `bullet` option, so only the first run of each item may set it.
function bullets(c, theme, o) {
  const runs = [];
  o.items.forEach((item, i) => {
    const lastItem = i === o.items.length - 1;
    const segs = Array.isArray(item) ? item : [item];
    segs.forEach((seg, j) => {
      const firstSeg = j === 0;
      const lastSeg = j === segs.length - 1;
      const options = {
        fontSize: o.fontSize || 11.5,
        color: (typeof seg === 'object' && seg.color) || o.color || NEUTRAL.ink,
        bold: typeof seg === 'object' && seg.b !== undefined ? seg.b : true,
        paraSpaceAfter: o.gap === undefined ? 5 : o.gap,
      };
      if (firstSeg) options.bullet = { indent: 14 };
      if (lastSeg) options.breakLine = !lastItem;
      runs.push({ text: typeof seg === 'string' ? seg : seg.t, options });
    });
  });
  c.text({
    elementId: o.id,
    role: 'body',
    text: runs,
    x: o.x,
    y: o.y,
    w: o.w,
    h: o.h,
    options: { valign: 'top', lineSpacingMultiple: o.lineSpacing || 1.12 },
  });
}

// Monospace code / terminal block.
function codeBlock(c, theme, o) {
  c.shape({
    elementId: `${o.id}.bg`,
    role: 'card',
    type: c.pres.shapes.RECTANGLE,
    x: o.x,
    y: o.y,
    w: o.w,
    h: o.h,
    fill: { color: 'F0F2F3' },
    line: { color: NEUTRAL.border, width: 0.75 },
  });
  c.text({
    elementId: o.id,
    role: 'body',
    text: o.text,
    x: o.x + 0.14,
    y: o.y + 0.1,
    w: o.w - 0.28,
    h: o.h - 0.2,
    options: {
      fontFace: MONO,
      fontSize: o.fontSize || 9.5,
      color: '264653',
      valign: 'top',
      lineSpacingMultiple: 1.2,
    },
  });
}

// Section divider page.
function divider(c, theme, spec) {
  c.slide.background = { color: theme.primary };
  c.shape({
    elementId: c.eid('band'),
    role: 'decorative',
    type: c.pres.shapes.RECTANGLE,
    x: 0,
    y: 0,
    w: 3.05,
    h: H,
    fill: { color: theme.secondary },
    line: { color: theme.secondary, width: 0 },
  });
  c.shape({
    elementId: c.eid('band.edge'),
    role: 'decorative',
    type: c.pres.shapes.RECTANGLE,
    x: 3.05,
    y: 0,
    w: 0.07,
    h: H,
    fill: { color: theme.accent },
    line: { color: theme.accent, width: 0 },
  });
  c.text({
    elementId: c.eid('number'),
    role: 'title',
    text: spec.number,
    x: 0.45,
    y: 1.6,
    w: 2.3,
    h: 1.8,
    options: {
      fontSize: 92,
      bold: true,
      color: 'FFFFFF',
      fontFace: 'Arial',
      valign: 'middle',
      align: 'left',
    },
  });
  c.shape({
    elementId: c.eid('num.rule'),
    role: 'decorative',
    type: c.pres.shapes.RECTANGLE,
    x: 0.5,
    y: 3.28,
    w: 1.05,
    h: 0.05,
    fill: { color: theme.accent },
    line: { color: theme.accent, width: 0 },
  });
  c.text({
    elementId: c.eid('label'),
    role: 'label',
    text: spec.label,
    x: 0.5,
    y: 3.45,
    w: 2.3,
    h: 0.3,
    options: {
      fontSize: 10.5,
      color: 'FFFFFF',
      charSpacing: 1.6,
      valign: 'middle',
    },
  });
  c.text({
    elementId: c.eid('title'),
    role: 'title',
    text: spec.title,
    x: 3.62,
    y: 2.02,
    w: 5.9,
    h: 0.62,
    options: {
      fontSize: 34,
      bold: true,
      color: 'FFFFFF',
      valign: 'middle',
      fit: 'shrink',
    },
  });
  c.text({
    elementId: c.eid('desc'),
    role: 'body',
    text: spec.desc,
    x: 3.62,
    y: 2.74,
    w: 5.75,
    h: 0.8,
    options: { fontSize: 12.5, color: 'D7E3E6', valign: 'top', lineSpacingMultiple: 1.25 },
  });
  c.text({
    elementId: c.eid('page'),
    role: 'pageNumber',
    text: String(c.n).padStart(2, '0'),
    x: 9.2,
    y: 5.13,
    w: 0.5,
    h: 0.26,
    options: { fontSize: 10, color: '9DB8BE', align: 'right', valign: 'middle' },
  });
}

// Row of key/value stats used on result slides.
function statCard(c, theme, o) {
  panel(c, theme, {
    id: o.id,
    x: o.x,
    y: o.y,
    w: o.w,
    h: o.h,
    fill: o.fill || NEUTRAL.panelAlt,
    accent: o.accent,
  });
  c.text({
    elementId: `${o.id}.value`,
    role: 'value',
    text: o.value,
    x: o.x + 0.16,
    y: o.y + 0.1,
    w: o.w - 0.32,
    h: o.h * 0.46,
    options: {
      fontSize: o.valueSize || 21,
      bold: true,
      color: o.valueColor || theme.primary,
      fontFace: o.valueFont || 'Arial',
      valign: 'middle',
      fit: 'shrink',
    },
  });
  c.text({
    elementId: `${o.id}.label`,
    role: 'label',
    text: o.label,
    x: o.x + 0.16,
    y: o.y + o.h * 0.53,
    w: o.w - 0.32,
    h: o.h * 0.36,
    options: {
      fontSize: o.labelSize || 9.5,
      color: NEUTRAL.muted,
      valign: 'top',
      lineSpacingMultiple: 1.15,
    },
  });
}

module.exports = {
  W,
  IMG,
  H,
  M,
  CW,
  BODY_TOP,
  BODY_BOT,
  FONT,
  MONO,
  NEUTRAL,
  newSlide,
  chrome,
  panel,
  chip,
  panelTitle,
  bullets,
  codeBlock,
  divider,
  statCard,
};
