#!/usr/bin/env bash
# Build the acceptance deck: lint -> compile -> sanitize -> speaker notes -> preview render.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT/slides"

DECK="RUCBase-存储管理与索引管理-验收报告"
PPTX="output/${DECK}.pptx"

echo "== pre-compile lint =="
node lint.js

echo "== compile =="
node compile.js

echo "== sanitize (compiled) =="
python3 "$ROOT/tools/pptx/scripts/sanitize_pptx.py" "$PPTX"

echo "== speaker notes =="
cp "$PPTX" "output/${DECK}.mavis-ppt-static.pptx"
python3 "$ROOT/tools/pptx/scripts/pptx_notes_apply.py" \
  --input "output/${DECK}.mavis-ppt-static.pptx" \
  --notes "notes/${DECK}.mavis-ppt-notes.json" \
  --out "$PPTX" \
  --report "output/${DECK}.notes-report.json"
python3 "$ROOT/tools/pptx/scripts/sanitize_pptx.py" "$PPTX"

echo "== preview render + overflow check =="
python3 "$ROOT/tools/pptx/preview.py" "$PPTX" previews

echo "== publish to docs =="
cp "$PPTX" "$ROOT/docs/实验报告/${DECK}.pptx"
cp "output/${DECK}.mavis-ppt-map.json" "$ROOT/docs/实验报告/"
cp "notes/${DECK}.mavis-ppt-notes.json" "$ROOT/docs/实验报告/"
cp "notes/讲稿.md" "$ROOT/docs/实验报告/验收讲稿.md"

echo "== outputs =="
ls -la "$ROOT/docs/实验报告"
