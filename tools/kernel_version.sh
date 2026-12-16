#!/usr/bin/env bash
# =============================================================================
# kernel_version.sh - read the kernel's version from kernel-version.txt
# (PLAN.md section 6, "Versioning").
#
#   tools/kernel_version.sh [FILE]      (default: kernel-version.txt)
#
# The file holds one line per kernel generation, newest first: an element
# of the periodic table, a dash, and a number ("Helium-830"). The first
# line is the kernel's version today; the lines below it are the
# generations before it, kept as a record. Every commit into Development
# raises the first line's number by 1. A new generation (the owner's
# decision only) puts its own line on top, and the old one moves down.
#
# Prints the first line. Refuses (a message naming the line and the rule,
# exit 1) when the file is missing or empty, when any line is not
# Element-Number, or when an element appears twice - so a damaged file
# stops the build instead of naming a kernel wrongly.
# =============================================================================
set -euo pipefail
FILE="${1:-kernel-version.txt}"

if [ ! -r "$FILE" ]; then
    echo "kernel_version.sh: $FILE is missing or unreadable (PLAN.md \"Versioning\")" >&2
    exit 1
fi

# The 118 elements in order of atomic number, American spelling (PLAN.md
# "Versioning"): a name outside this list, or a chemical symbol, is refused.
ELEMENTS="
Hydrogen Helium Lithium Beryllium Boron Carbon Nitrogen Oxygen Fluorine Neon
Sodium Magnesium Aluminum Silicon Phosphorus Sulfur Chlorine Argon Potassium Calcium
Scandium Titanium Vanadium Chromium Manganese Iron Cobalt Nickel Copper Zinc
Gallium Germanium Arsenic Selenium Bromine Krypton Rubidium Strontium Yttrium Zirconium
Niobium Molybdenum Technetium Ruthenium Rhodium Palladium Silver Cadmium Indium Tin
Antimony Tellurium Iodine Xenon Cesium Barium Lanthanum Cerium Praseodymium Neodymium
Promethium Samarium Europium Gadolinium Terbium Dysprosium Holmium Erbium Thulium Ytterbium
Lutetium Hafnium Tantalum Tungsten Rhenium Osmium Iridium Platinum Gold Mercury
Thallium Lead Bismuth Polonium Astatine Radon Francium Radium Actinium Thorium
Protactinium Uranium Neptunium Plutonium Americium Curium Berkelium Californium Einsteinium Fermium
Mendelevium Nobelium Lawrencium Rutherfordium Dubnium Seaborgium Bohrium Hassium Meitnerium Darmstadtium
Roentgenium Copernicium Nihonium Flerovium Moscovium Livermorium Tennessine Oganesson"

n=0
first=""
declare -A seen=()
while IFS= read -r line || [ -n "$line" ]; do
    n=$((n + 1))
    # Element (capitalized, letters only), a dash, a number without
    # leading zeros, nothing else (no spaces, no carriage return).
    if ! [[ "$line" =~ ^([A-Z][a-z]+)-(0|[1-9][0-9]{0,8})$ ]]; then
        echo "kernel_version.sh: $FILE line $n is \"$line\"; every line must be Element-Number, like Helium-830" >&2
        exit 1
    fi
    element="${BASH_REMATCH[1]}"
    if ! grep -qw -- "$element" <<<"$ELEMENTS"; then
        echo "kernel_version.sh: $FILE line $n names \"$element\", which is not an element of the periodic table (full name, American spelling, like Helium)" >&2
        exit 1
    fi
    if [ -n "${seen[$element]:-}" ]; then
        echo "kernel_version.sh: $FILE line $n repeats the element $element (line ${seen[$element]}); each generation has one line" >&2
        exit 1
    fi
    seen[$element]=$n
    [ $n -eq 1 ] && first="$line"
done < "$FILE"

if [ $n -eq 0 ]; then
    echo "kernel_version.sh: $FILE is empty; its first line must be the kernel's version, like Helium-830" >&2
    exit 1
fi
printf '%s\n' "$first"
