#!/bin/bash
# pptx-screenshot.sh — Screenshot PPTX slides as PNG images
# Requires: LibreOffice (soffice), plus one renderer:
#   - macOS: Swift compiler (Xcode CLI tools) -> PDFKit renderer (pdf2png.swift)
#   - Linux / cloud sandbox / Windows Git Bash / macOS without swiftc:
#     poppler (pdftoppm + pdfinfo)
# Both renderers write slide-NN.png into the output dir and print one path per line.
set -euo pipefail

SKILL_DIR="$(cd "$(dirname "$0")/.." && pwd)"
SWIFT_SRC="$SKILL_DIR/scripts/pdf2png.swift"
# Compile into a per-user cache dir, never into the (possibly read-only) installed skill dir.
CACHE_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/minimax-pptx"
BINARY="$CACHE_DIR/pdf2png"

PAGES="1"
SCALE="2.0"
OUTDIR=""

usage() {
  cat >&2 <<EOF
Usage: pptx-screenshot.sh <pptx_file> [options]

Options:
  --pages <spec>    Page specification: "1", "1,3,5", "2-5", "all" (default: "1")
  --outdir <dir>    Output directory (default: same as input file)
  --scale <factor>  Rendering scale factor (default: 2.0)
  -h, --help        Show this help

Examples:
  pptx-screenshot.sh presentation.pptx
  pptx-screenshot.sh presentation.pptx --pages "1-3" --outdir /tmp/slides
  pptx-screenshot.sh presentation.pptx --pages all --scale 3.0
EOF
  exit 1
}

if [ $# -lt 1 ]; then
  usage
fi

PPTX_FILE="$1"
shift

while [ $# -gt 0 ]; do
  case "$1" in
    --pages)
      PAGES="$2"
      shift 2
      ;;
    --outdir)
      OUTDIR="$2"
      shift 2
      ;;
    --scale)
      SCALE="$2"
      shift 2
      ;;
    -h|--help)
      usage
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage
      ;;
  esac
done

if [ ! -f "$PPTX_FILE" ]; then
  echo "Error: file not found: $PPTX_FILE" >&2
  exit 1
fi

if [ -z "$OUTDIR" ]; then
  OUTDIR="$(dirname "$PPTX_FILE")"
fi

OS="$(uname -s)"
is_cloud_sandbox() { [ "${IS_SANDBOX:-}" = "1" ] || [ "${CLOUD_SANDBOX:-}" = "1" ]; }

if ! command -v soffice &>/dev/null; then
  echo "Error: LibreOffice (soffice) not found." >&2
  if is_cloud_sandbox; then
    echo "Cloud sandbox: LibreOffice should be preinstalled in the image -- report the missing dependency." >&2
  else
    case "$OS" in
      Darwin) echo "Install with: brew install --cask libreoffice" >&2 ;;
      Linux)  echo "Install with: apt-get install -y libreoffice-impress libreoffice-core" >&2 ;;
      MINGW*|MSYS*|CYGWIN*) echo "Install with: winget install TheDocumentFoundation.LibreOffice (see references/windows-tool-bootstrap.md)" >&2 ;;
      *)      echo "Install LibreOffice for your platform." >&2 ;;
    esac
  fi
  exit 1
fi

# Pick a renderer: Swift PDFKit on macOS when swiftc exists, otherwise poppler.
RENDERER=""
if [ "$OS" = "Darwin" ] && command -v swiftc &>/dev/null; then
  RENDERER="swift"
elif command -v pdftoppm &>/dev/null && command -v pdfinfo &>/dev/null; then
  RENDERER="pdftoppm"
else
  echo "Error: no PDF renderer found." >&2
  if is_cloud_sandbox; then
    echo "Cloud sandbox: poppler (pdftoppm, pdfinfo) should be preinstalled -- report the missing dependency." >&2
  elif [ "$OS" = "Darwin" ]; then
    echo "Install Xcode Command Line Tools (xcode-select --install) or poppler (brew install poppler)." >&2
  else
    echo "Install poppler (pdftoppm + pdfinfo): apt-get install -y poppler-utils, or on Windows see references/windows-tool-bootstrap.md." >&2
  fi
  exit 1
fi

if [ "$RENDERER" = "swift" ] && { [ ! -f "$BINARY" ] || [ "$SWIFT_SRC" -nt "$BINARY" ]; }; then
  echo "Compiling PDF renderer..." >&2
  mkdir -p "$CACHE_DIR"
  swiftc "$SWIFT_SRC" -o "$BINARY" -O 2>&1
  echo "Compilation done." >&2
fi

# Expand a page spec ("1", "1,3,5", "2-5", "all") into page numbers within 1..total.
expand_pages() {
  local spec="$1" total="$2" part f l n
  if [ "$spec" = "all" ]; then
    for ((n = 1; n <= total; n++)); do echo "$n"; done
    return
  fi
  IFS=',' read -ra PARTS <<< "$spec"
  for part in "${PARTS[@]}"; do
    part="${part// /}"
    if [[ "$part" == *-* ]]; then f="${part%-*}"; l="${part##*-}"; else f="$part"; l="$part"; fi
    [[ "$f" =~ ^[0-9]+$ && "$l" =~ ^[0-9]+$ ]] || continue
    [ "$l" -gt "$total" ] && l="$total"
    for ((n = f; n <= l; n++)); do [ "$n" -ge 1 ] && echo "$n"; done
  done
  return 0
}

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

BASENAME="$(basename "$PPTX_FILE" | sed 's/\.[^.]*$//')"

echo "Converting PPTX to PDF..." >&2
soffice --headless --convert-to pdf --outdir "$TMPDIR" "$PPTX_FILE" >/dev/null 2>&1

PDF_FILE="$TMPDIR/$BASENAME.pdf"
if [ ! -f "$PDF_FILE" ]; then
  echo "Error: LibreOffice failed to convert $PPTX_FILE to PDF" >&2
  exit 1
fi

mkdir -p "$OUTDIR"
if [ "$RENDERER" = "swift" ]; then
  "$BINARY" "$PDF_FILE" "$OUTDIR" --pages "$PAGES" --scale "$SCALE"
else
  # poppler branch (absorbed from the cloud overlay). SCALE x 72 -> DPI, so the
  # default 2.0 gives 144 dpi, matching the Swift renderer's pixel density.
  TOTAL="$(pdfinfo "$PDF_FILE" 2>/dev/null | awk '/^Pages:/ {print $2}')"
  if [ -z "$TOTAL" ] || [ "$TOTAL" -eq 0 ]; then
    echo "Error: cannot read page count from converted PDF" >&2
    exit 1
  fi
  echo "PDF has $TOTAL page(s)" >&2
  DPI="$(awk -v s="$SCALE" 'BEGIN { printf "%d", s * 72 }')"
  RENDERED=0
  for n in $(expand_pages "$PAGES" "$TOTAL"); do
    OUT_BASE="$OUTDIR/$(printf 'slide-%02d' "$n")"
    pdftoppm -f "$n" -l "$n" -r "$DPI" -png -singlefile "$PDF_FILE" "$OUT_BASE"
    echo "$OUT_BASE.png"
    RENDERED=$((RENDERED + 1))
  done
  if [ "$RENDERED" -eq 0 ]; then
    echo "Error: no valid pages to render from spec '$PAGES' (total: $TOTAL)" >&2
    exit 1
  fi
fi
