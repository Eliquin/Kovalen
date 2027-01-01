# KCalculator

KCalculator (`/bin/kcalc`, Applications > KCalculator) is Kovalen's
scientific calculator. It lives beside the Calculator (`/bin/calc`),
which stays as it is: the owner's plan (29 December 2026) is to make
KCalculator the default calculator later (K950). It has two views,
switched by the drop-down in its header:

- **Basic**: the Calculator, cloned: the same keys, memory row and exact
  decimal engine (user/programs/calc/engine.c and number.c are compiled
  in, not copied), in KCalculator's window.
- **Scientific**: an expression calculator with 256-bit numbers (LibBF),
  complex numbers, physical constants, unit conversions, statistics,
  integrals, derivatives, limits, sums, products and an equation solver.

The view, the angle unit, complex results, the number format, the word
size, the History panel's state and the variables X, Y, M and Ans are
kept in the `kcalc` settings (Settings' store, docs/SETTINGS.md) and come
back at the next start.

The history and the expressions being worked on are kept too, but only
while **Keep history after closing** is on (the ⋯ menu, off until the
person turns it on: a history may hold what they don't want kept). Then:

- the history is the file /config/kcalc-history.txt, in the person's own
  settings folder, which no other account reads. It is written whole in
  one step (file_save_atomic: after a power cut it is the old file or the
  new one, docs/SAFE_SAVING.md), 1.5 s after a change (one save for a
  burst of keys) and at closing;
- the Scientific expression and the Basic view's number with its line go
  in the `kcalc` settings ([state]);
- Clear history removes the file at once; turning the switch off removes
  the file and the kept expressions at once.

The file is read as hostile (keep.c, history.c): at most 128 KiB, a
magic line with its version ("kcalc-history 1", a file without it is
left alone and not loaded), at most 40 lines, each with its five fields
checked: UTF-8 with no control characters, the expression must read, a
value must be a plain number (a Basic one a finite double), and what was
shown is made again from the expression, not taken from the file. A
damaged line is passed over. Nothing in the file is worked out at start:
a result shown is the text that was saved.

## One history

Both views show one history (history.c, the newest 40 lines): a line
worked out in either view is there in both. A line is recalled as each
view can take it:

- In Scientific, a Scientific line puts its expression back to edit; a
  Basic line puts its value in (as the Basic view showed it, 16 digits),
  not its expression line: "2 + 3 × 4 =" is worked left to right there
  (20), and read as an expression it would give 14.
- In Basic, a Basic line comes back as the Calculator's own history did
  (the exact value, its line above the display); a Scientific line puts
  its value in, with its expression above, drawn in KCalculator's font. A
  line the Basic engine can't hold (a complex number, True or False, a
  number beyond 1.8E308) is greyed, and its tooltip and its name in the
  meaning tree say why.

Clear history (the menu, the bin, Ctrl+Shift+Delete) clears it for both.

## The look

The design is the owner's (the approved mockup, 29 December 2026), in
Kovalen's style, not the reference picture's:

- The header: the view drop-down where the mockup shows "Scientific",
  the History button (a clock) and the menu (⋯).
- The display: chips for SHIFT, hyp, the angle unit, CPLX, the number
  format, the display form, M and STAT; the expression with its caret;
  the result right-aligned in a large font, with "=" or "≈" (≈ for a
  numerical answer: ∫, d/dx, lim, SOLVE). An error shows its title at the
  bottom right and the reason, in words, above it. The (i) button opens
  the result at 40 digits, as a fraction when it is one, and the error
  estimate of a numerical answer.
- SHIFT follows the person's accent colour (Settings > Appearance): accent
  text when off, filled accent when on, and it changes at once with the
  accent. AC and backspace use the theme's warning colour; X, XY,M, MR and
  x→M accent text. A key's second meaning is written small above it; the
  base conversions (→BIN, →OCT, →DEC, →HEX) are small pills. The confirm
  key is "=", filled with the accent.
- Two window shapes, by width: **portrait** (the keys only; History opens
  as a dialog) and **landscape** from 760 pixels wide (the scientific keys
  and the number pad side by side, the History panel beside them; the
  clock button hides or shows the panel).
- Dark, light and high contrast themes, like every kui app. In the light
  theme the function keys keep the Calculator's palette.

## The keys (Scientific)

Each key has a second meaning on SHIFT; its tooltip and its name in the
meaning tree say both ("sin (Shift: sin⁻¹)"). While hyp is on, sin, cos
and tan read sinh, cosh, tanh (sinh⁻¹ ... with SHIFT) and are named for
what they insert ("Hyperbolic sine"). MTRX is disabled until matrices
exist (K947); its tooltip says so.

| Key | SHIFT | Key | SHIFT |
|---|---|---|---|
| DRG (angle marks ° ′ ″ ʳ ᵍ) | →DRG (convert the result) | x⇔E (FSE: number format) | FSE |
| MTRX (disabled, K947) | - | Σ (sum) | Π (product) |
| ∫dx | d/dx | SOLVE | TABLE |
| π | hyp | sin cos tan | sin⁻¹ cos⁻¹ tan⁻¹ |
| i | ∠ (polar r∠θ) | e | logₓy |
| x⁻¹ | lim | x² | x³ |
| √x | ³√x | xʸ | ˣ√y |
| log₁₀ | 10ˣ | ln | eˣ |
| D°M′S | STAT | a b/c | d/c |
| X | Y | XY,M (store) | HISTORY |
| MR | M+ | x→M | M− |
| 7 8 9 | CPLX, ∞, recurring | ( ) | %, mod |
| 4 5 6 | n!, nCr, nPr | × ÷ | →BIN, →OCT |
| 1 2 3 | CNST, CONV, abs | + − | →DEC, →HEX |
| 0 . +/− | OTHER, Ran#, Ans | EXP | EXP SI |
| = | comparisons =, <, > | | |

**MENU** (and ⋯): the angle unit (degrees, radians, grads), complex
results on or off, the number format, the word size of the base forms (8,
16, 32 or 64 bits), Copy, Paste, Clear variables, Clear history, About.
**OTHER**: Re, Im, arg, conj, abs, sign, floor, ceil, round, int, frac,
gcd, lcm, the comma and the polar form. **CNST**: 31 constants (below).
**CONV**: unit conversions in groups (length, area, volume, mass, speed,
pressure, energy, power, temperature; a temperature below absolute zero
is refused in words). **STAT**: a list of x values or x,
y pairs (up to 200): n, mean, Σx, Σx², sample and population deviations,
min, max, Q1, median and Q3 of x (the medians of the sorted values and
of their lower and upper halves, the middle value in neither half when n
is odd, as Casio's fx-991 class; one value has no quartiles, said in
words), and for pairs Σy, Σy², Σxy, min y, max y and a regression chosen in the
dialog's drop-down - linear y = a + bx, quadratic y = a + bx + cx²,
logarithmic y = a + b·ln x, e exponential y = a·e^(bx), ab exponential
y = a·b^x, power y = a·x^b and inverse y = a + b/x (as Casio's
calculators) - with its a, b (c) and r (R² for the quadratic) listed
first. A rule the data break (x > 0 for ln x, y > 0 for ln y, no x = 0
for 1/x, two or three different x) is said in words under the drop-down.
Each statistic is worked out on its own: one that leaves the range (Σx²
of 1E5001) or can't be given (sx of one value) is listed greyed with its
reason, and the others are still there (the mean and the deviations never
leave the range when the data don't). A statistic pressed goes into the
expression at 20 digits.
**SOLVE** wraps the expression (after "=" or an error too: the same
expression) as SOLVE(f) with the caret before ")" for a guess or bounds.
**TABLE** (SHIFT SOLVE): the expression in the display becomes f(X) and
is worked out for X from Start to End by Step (typed, and read as
expressions: π/4 works; 1 to 5 by 1 the first time). At most 200 rows,
counted on the 256-bit numbers (0 to 1 by 0.1 is 11 rows, the last X is
1 exactly: X is start + i·step, not a running sum). A step of 0, one that
goes away from the end, too many rows or a bound that isn't a real
number are refused in words; a row whose f(X) is refused (ln of a
negative X) shows the refusal's title and the table goes on; the whole
table shares one calculation's step budget (each row gets what is left),
so a slow f(X) stops the table with the rows done and the reason, and
the window is held no longer than one "=" can hold it (nothing cancels a
calculation yet: K1262). A row pressed puts its f(X) into the expression at the
cursor; Copy table puts X and f(X) on the clipboard, tab-separated, one
row a line (a spreadsheet reads it).

## The keyboard

Typed by character, so every keyboard layout works. Scientific: digits,
`.` (the point), `,` (the argument separator of log(b, x), gcd, nCr, Σ,
as Paste reads it), `+ - * / ^ ( )`, `%`, `!`, `=` or Enter (equals),
`p` π, `e`, `i`, `s` sin, `c` cos, `t` tan, `l` ln, `g` log, `r` √, `x`
X, `y` Y, `m` MR, `E` EXP, `n` +/−, `a` Ans, and the signs on the keys
typed or from an input method (× ÷ − π √ ² ³); Backspace, Esc (AC),
Delete (deletes the key after the caret; after a result or an error it
clears the entry, as Windows' CE), the arrows (move the caret), Home and
End, Ctrl+Up and Ctrl+Down (walk the history into the expression: each
Ctrl+Up the next older line, Ctrl+Down back; past the newest line what
was being typed comes back; plain Up and Down stay the keyboard focus
moves), F2 (SHIFT), F3, F4, F5 (degrees, radians, gradians, as Windows'
Calculator), F9 (+/−). A
character no key takes is said under the expression, never dropped
silently. A typed character means itself: SHIFT lit on the screen
doesn't change it (only F2, the keyboard's SHIFT, gives the next typed
key its second meaning). Basic: as the Calculator. In both: Ctrl+C copies the result (plain text, as many
digits as shown), Ctrl+V pastes an expression or a number (all or
nothing: text that doesn't read or doesn't fit changes nothing and says
why), Ctrl+H shows
the history, Ctrl+Shift+Delete clears it.

## The engine and its precision

`user/musl/kcalc`: `expr.c` (the tokens and the editor, and reading
plain text), `eval.c` (our own parser: precedence, implied
multiplication "2π", prefix √, postfix ! % ² ° and SI prefixes; a tree of
at most 512 nodes and 64 levels), `kcmath.c` (complex numbers on LibBF:
every function with its branch cuts as in C99's `<complex.h>`),
`calculus.c` (∫ by tanh-sinh quadrature, d/dx by Richardson-extrapolated
central differences, lim by extrapolation from both sides, SOLVE by
Illinois regula falsi with a bracket search and Newton as a fallback),
`numfmt.c` (the display forms), `consts.c`, `stat.c` (STAT) and
`table.c` (TABLE).

- Numbers carry **256 bits** (about 77 decimal digits) and a 32-bit guard,
  and are shown with up to 20 significant digits (the (i) flyout: 40).
  Results are rounded once, when shown, so 0.1 + 0.2 shows 0.3, and 1/3 ×
  3 shows 1.
- Limits: |x| < 1E10000 (beyond that: "Overflow"), n! up to 3248!, an
  expression of 240 keys and 1024 bytes of text, and 400 000 steps of work
  per evaluation (∫ Σ Π lim SOLVE count each function value; a longer run
  is refused as "Too long", never left hanging).
- Every refusal says why, in words: syntax (with the caret at the place),
  maths error, division by zero, overflow, not real (with CPLX off),
  wrong argument, memory, too deep, too long, no root, not built yet.
- ∫, d/dx, lim and SOLVE are numerical: the result shows ≈ and the (i)
  flyout gives the estimated error. ∫ takes infinite limits and
  end-point singularities (∫₀¹ 1/√x = 2); a non-integrable singularity is
  refused.
- Display forms: decimal (Normal, Fixed, Scientific, Engineering;
  grouped digits), the exponent form, D°M′S, a b/c and d/c (denominators
  up to 10⁹), recurring decimals (0.1(6), 0.(142857)), the bases 2, 8, 10
  and 16 in the chosen word size (two's complement), and polar r∠θ.
- STAT (stat.c) works on the same 256-bit numbers: the means first, then
  the squared deviations from them, so data far from zero (1E15 + 1, 2, 3)
  keep their spread. The five regressions after the quadratic are the line
  through ln x, ln y or 1/x (r is that of the transformed data); the
  quadratic solves its normal equations on x centred on its mean. Every
  statistic is worked out once after each change, not per frame. No
  frequency column yet (K941's rest).
- Constants: CODATA 2022 (NIST, https://physics.nist.gov/cuu/Constants/):
  the exact SI ones (c, h, ħ, e, k, NA, R, F, σ ...) and the measured ones
  with their standard uncertainty shown beside them in the CNST list.

## For agents (docs/AI.md 3.1)

Every key is a named control: `window > main > calculator > body >
scientific > row R > key K` and `... > pad > row R > key K`, named by
what it does now ("sine", "inverse sine" while SHIFT is on, "hyperbolic
sine" while hyp is on); MTRX is disabled with its reason as the tip. The
display says three things (`body > display-stack`; audit 14): `display`
is the expression with a caret ‸ where the next key goes in, or
"expression = result", or "expression: error. reason"; `display-top >
note` is the refusal or reason shown under it ("Work something out
first: there is no result to store."); `display-top > modes` is the mode
chips in words ("Modes: radians, complex results, SHIFT on, hyperbolic
on, fixed 4 decimals, shown in binary, word size 32-bit, memory M = 42,
STAT 3 values."). The meaning tree shows 200 bytes of a name; the
display's name keeps within them itself (K1263: a long expression
shortened with "…" around the caret, or to its end before a result or
an error, which stay whole).
STAT's rows are named with their values ("Remove 2.5", "Remove x = 1, y =
6"), its statistics with theirs ("mean x = 4", or "sx: none. sx needs at
least two values."); history lines with their expression ("2*3 = 6");
the Basic display with its pending operation ("12 + 3") and the memory.
An agent presses keys with `kui_act` or types text, and reads the honest
state from the meaning tree. Nothing KCalculator does is
destructive beyond its own history and variables, which the person clears
from the menu.

## Tests

- `kcalc --selftest` (user/musl/kcalc/selftest.c): the Scientific machine
  key by key and the whole window headless, both views, pressed as a
  person and as an agent, the pop-ups, the shared history, the kept
  history's file (a round trip in a folder of the run's own under /tmp,
  removed after; a file not ours and one too long refused) and the kept expressions, and 30
  reference pictures (Basic, its history panel with Scientific lines,
  and Scientific; dark, light and high contrast; portrait and landscape;
  SHIFT on; the error, the constants, the menu, the number format, OTHER,
  the variables, STAT with its regression list and a quadratic fit in
  three themes, TABLE in three themes, and the info flyout). The KTEST
  `kcalculator_passes_its_selftest` runs it on Kovalen
  (src/proc/kcalc_test.c); `make host-tests` runs it on the build machine
  under ASan and UBSan (tests/host/kcalc_test.c), with the same hashes.
- tests/host/kcalc_engine_test.c: known values, precedence, implied
  multiplication, domain errors, overflow, complex branches, angles, the
  display forms, the CODATA values, the calculus and the plain text read
  back to the same tokens, and STAT: each regression's coefficients from
  data on a known curve, to 20 digits, and every refusal by its words;
  TABLE: row counts (0 to 1 by 0.1, downwards, 200 exactly), each limit
  and refusal, a refused row inside a table, the work budget (shared
  inside a row too), the
  clipboard's text and the fields' bounds; the history file: a round
  trip, a cut file never written, and hostile files (no magic line,
  another version, too long, 23 kinds of damaged line, more than 40
  lines, the shown text never taken).
- tools/fuzz/kcalc: the reader, the editor, the evaluator and the
  formatter with hostile text and key sequences, and the history file
  (every line taken writes back the same), TABLE's fields and STAT's
  data (`make fuzz-kcalc`; `fuzz-kcalc-quick` is part of `make test`).

## LibBF

KCalculator's numbers are **LibBF** by Fabrice Bellard
(https://bellard.org/libbf/), version 2025-06-03, under the MIT licence:
"Copyright (c) 2017-2021 Fabrice Bellard". It is fetched at build time by
`tools/fetch_libbf.sh` and checked by SHA-256 (PLAN.md section 7); its
source is never committed. Two memory leaks the fuzzer found in it (a
decimal number whose exponent overflows; a power with a fractional binary
part, 9^0.5) are fixed by tools/libbf/0001-memory-leaks.patch, applied
when the tarball is unpacked, and offered upstream (K940). Its licence text is in the shipped licences
(tools/make_licenses.sh). LibBF has one maintainer and rare releases, with
no security advisories (K940); it reads no outside data here (the
expression parser is ours), only does arithmetic on numbers that our
parser made.

## What it doesn't do yet

Matrices (MTRX, K947). Against Windows 11's Scientific mode: sec, csc and
cot, Γ for n! of non-integers, a memory list, deleting one history line,
the converter's breadth (K1260). STAT's typed entry, editing,
frequencies, the mode, the estimates x̂ and ŷ, and keeping the data
(K1261). Cancelling
a long calculation (K1262).

The display's name in the meaning tree keeps within the 200 bytes kui
shows of a name: a long expression is shortened with "…" around the
caret, or to its end before the result or error, which stay whole
(K1263); Copy gives the whole expression.
