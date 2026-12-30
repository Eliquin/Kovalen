#!/usr/bin/env python3
"""
make_seeds.py - starting inputs for fuzz_kcalc.c: KCalculator's
expressions as text (the first byte even: its bits pick the angle unit
and complex results) and as key tokens (first byte odd).

    python3 make_seeds.py OUT_DIR
"""
import os
import sys

TEXTS = [
    "1+2*3", "2(3+4)", "-2^2", "2^3^2", "10 mod 3", "50%", "3!!", "0.1+0.2",
    "sin(30)", "asin(1)", "sqrt(2)*sin(45)+116.2182", "ln(e)", "log(2,8)",
    "(-8)^(1/3)", "170!", "i^2", "(1+2i)(3-4i)", "2\u222090", "e^(i*pi)",
    "integral(X^2,0,3)", "integral(e^(-X^2),-inf,inf)", "deriv(X^3,2)",
    "lim(sin(X)/X,0)", "solve(X^2=2,1)", "sum(X,1,100)", "prod(X,1,10)",
    "#c", "#hbar*2", "1[hp>kW]", "100[C>F]", "3_k", "0xFF+0b101", "nCr(10,3)",
    "1/0", "sqrt(-4)", "1E10001", "(1+2))", "30\u00b015\u203220\u2033",
    "Ans*X+Y-M", "3>2", "gcd(12,18)", "Ran#", "floor(2.7)+round(2.5)",
    "1E-400", "9999999999999999999999.5", "((((((((1))))))))",
]


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for i, text in enumerate(TEXTS):
        for mode in (0x00, 0x02, 0x40):
            with open(os.path.join(out, f"text-{i:02d}-{mode:02x}"), "wb") as f:
                f.write(bytes([mode]) + text.encode("utf-8"))
    # key tokens: sin ( 4 5 ) + 1, then edits (0xFF: backspace, left, right)
    keys = [
        bytes([1, 66, 0, 5, 0, 6, 0, 112, 0, 28, 0, 2, 0]),
        bytes([1, 2, 0, 3, 0, 0xFF, 1, 0xFF, 0, 29, 0, 0xFF, 2, 4, 0]),
        bytes([0x41, 49, 3, 30, 0, 49, 200, 2, 0]),
    ]
    for i, k in enumerate(keys):
        with open(os.path.join(out, f"keys-{i}"), "wb") as f:
            f.write(k)


if __name__ == "__main__":
    main()
