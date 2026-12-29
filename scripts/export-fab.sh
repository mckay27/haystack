#!/usr/bin/env bash
# Export fabrication outputs for the Haystack board with kicad-cli (KiCad 11).
#
# Usage: scripts/export-fab.sh <output-dir> [label]
#   output-dir  where outputs are written; created if missing
#   label       file name prefix, e.g. haystack-v1.0 (default: haystack)
#
# Runs ERC and DRC (errors only, with schematic parity) first and exits
# non-zero if either reports a violation. Set SKIP_CHECKS=1 to export anyway.
# Set KICAD_CLI to use a kicad-cli other than the one on PATH.
#
# Outputs:
#   <label>-gerbers.zip     Gerbers + Excellon drill files, ready for JLCPCB
#   <label>-positions.csv   pick-and-place, both sides, DNP excluded
#   <label>-bom.csv         grouped BOM, DNP excluded
#   <label>-inventree-bom.csv  BOM for InvenTree's import, DNP parts as optional
#                              lines (needs python3)
#   <label>-schematic.pdf   full schematic
#   reports/                ERC, DRC and KiCad 10 conversion reports
#   gerbers/                the loose Gerber and drill files, with drill maps
#   ibom-src/               the board in KiCad 10 format, input for the iBOM
set -euo pipefail

usage="usage: $0 <output-dir> [label]"
out=${1:?$usage}
label=${2:-haystack}

root=$(cd "$(dirname "$0")/.." && pwd)
proj="$root/hw/haystack"
pcb="$proj/haystack.kicad_pcb"
sch="$proj/haystack.kicad_sch"

[[ -f $pcb && -f $sch ]] || { echo "error: no KiCad project at $proj" >&2; exit 1; }

kicad=${KICAD_CLI:-kicad-cli}

mkdir -p "$out"
out=$(cd "$out" && pwd)
gerbers="$out/gerbers"
reports="$out/reports"
ibom_src="$out/ibom-src"
rm -rf "$gerbers" "$ibom_src"
mkdir -p "$gerbers" "$reports" "$ibom_src"

echo "kicad-cli $("$kicad" version)"
echo "Exporting $label into $out"

# --- Checks ------------------------------------------------------------------
# kicad-cli exits 5 when it finds violations; any other non-zero code means
# the check itself failed (e.g. the file could not be loaded), so stop.
failed=0
check() {
  local rc=0
  "$kicad" "$@" || rc=$?
  if (( rc == 5 )); then
    failed=1
  elif (( rc != 0 )); then
    echo "error: kicad-cli $1 $2 failed with exit code $rc" >&2
    exit "$rc"
  fi
}
check sch erc --severity-error --exit-code-violations \
  -o "$reports/$label-erc.rpt" "$sch"
check pcb drc --schematic-parity --severity-error --exit-code-violations \
  -o "$reports/$label-drc.rpt" "$pcb"

if (( failed )); then
  echo "ERC/DRC reported errors; see $reports" >&2
  if [[ ${SKIP_CHECKS:-} != 1 ]]; then
    exit 1
  fi
  echo "SKIP_CHECKS=1: exporting anyway" >&2
fi

# --- Gerbers and drill -------------------------------------------------------
# Plot every copper layer the board has enabled, plus mask, paste, silk and
# outline. The plot options are the ones used for hw/haystack/output/jlcpcb/.
layers=$(awk '/^\t\(layers/ { f = 1; next } f && /^\t\)/ { exit } f' "$pcb" \
  | grep -oE '"((F|B|In[0-9]+)\.Cu|[FB]\.(Mask|Paste|SilkS)|Edge\.Cuts)"' \
  | tr -d '"' | paste -sd, -)
[[ -n $layers ]] || { echo "error: could not read the layer table from $pcb" >&2; exit 1; }
echo "Gerber layers: $layers"

"$kicad" pcb export gerbers --layers "$layers" \
  --no-x2 --no-netlist --subtract-soldermask --check-zones \
  -o "$gerbers/" "$pcb"
"$kicad" pcb export drill --format excellon --drill-origin absolute \
  --excellon-zeros-format decimal --excellon-units mm --excellon-separate-th \
  --generate-map --map-format gerberx2 -o "$gerbers/" "$pcb"

# The drill maps are for people, not the fab, so they stay out of the zip.
zipfile="$out/$label-gerbers.zip"
rm -f "$zipfile"
(
  cd "$gerbers"
  files=()
  for f in *; do
    [[ $f == *drl_map* ]] || files+=("$f")
  done
  if command -v zip >/dev/null; then
    zip -q -X "$zipfile" "${files[@]}"
  else
    python3 -m zipfile -c "$zipfile" "${files[@]}"
  fi
)

# --- Assembly ----------------------------------------------------------------
"$kicad" pcb export pos --format csv --units mm --side both --exclude-dnp \
  -o "$out/$label-positions.csv" "$pcb"

"$kicad" sch export bom --exclude-dnp \
  --fields 'Reference,${QUANTITY},Value,Footprint,Manufacturer_1,MPN_1,Supplier_1_1,SPN_1_1,InvenTree' \
  --labels 'Reference,Qty,Value,Footprint,Manufacturer,MPN,Supplier,Supplier PN,InvenTree ID' \
  --group-by 'Value,Footprint,MPN_1' \
  -o "$out/$label-bom.csv" "$sch"

# InvenTree BOM import: one line per InvenTree part and DNP state, with
# references written out in full and separated by ", " so InvenTree can wrap
# them. The headers match InvenTree's BOM item fields, so its import maps them
# by itself; sub_part is the part ID from the InvenTree field. DNP parts are
# kept as optional lines. Parts with no InvenTree ID cannot be imported, so
# they are left out and listed.
raw_bom=$(mktemp)
trap 'rm -f "$raw_bom"' EXIT
"$kicad" sch export bom \
  --fields 'InvenTree,${QUANTITY},Reference,${DNP},Value' \
  --labels 'InvenTree,Qty,References,DNP,Value' \
  --group-by 'InvenTree,${DNP}' --ref-range-delimiter '' --ref-delimiter ', ' \
  -o "$raw_bom" "$sch"
python3 - "$raw_bom" "$out/$label-inventree-bom.csv" <<'EOF'
import csv
import sys

src, dst = sys.argv[1:]
with open(src, newline="", encoding="utf-8") as f:
    rows = list(csv.DictReader(f))
skipped = []
with open(dst, "w", newline="", encoding="utf-8") as f:
    out = csv.writer(f, quoting=csv.QUOTE_ALL)
    out.writerow(["sub_part", "raw_amount", "reference", "optional", "note"])
    for row in rows:
        dnp = bool(row["DNP"].strip())
        if not row["InvenTree"].strip():
            skipped.append(row["References"] + (" (DNP)" if dnp else ""))
            continue
        out.writerow([row["InvenTree"].strip(), row["Qty"], row["References"],
                      "true" if dnp else "false", "DNP" if dnp else ""])
if skipped:
    print("InvenTree BOM: no InvenTree part, left out: " + "; ".join(skipped), file=sys.stderr)
EOF

# --- Documentation -----------------------------------------------------------
"$kicad" sch export pdf -o "$out/$label-schematic.pdf" "$sch"

# --- Input for the interactive BOM -------------------------------------------
# InteractiveHtmlBom reads boards through the pcbnew Python module, which
# KiCad 11 removed, so give it a KiCad 10 copy. The copy is only drawn on
# screen, never fabricated: --force lets KiCad approximate what 10 lacks, and
# the report says what that was.
"$kicad" pcb downgrade --target 10.0 --force \
  --report "$reports/$label-kicad10-conversion.txt" \
  -o "$ibom_src/haystack.kicad_pcb" "$pcb"

echo "Done:"
ls -1 "$out"
