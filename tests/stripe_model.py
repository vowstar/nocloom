#!/usr/bin/env python3
"""Check the address stripe formulas byte by byte on small regions.

A region of global addresses is dealt round robin to N members in stripes of G
bytes. For region offset a, the member index is a // G % N and the member offset
is a // (G N) * G + a % G. The member's target sees local_address plus that
offset. This model is written from those formulas alone. It checks every byte
of regions with N up to 8, G up to 64 and size up to 4 KiB: the index and
offset ranges, the inverse in both directions, the bit slices, the packet cuts
of INCR bursts, the WRAP, FIXED and exclusive shapes, the cache line rule and
the shape rules that the formulas need.
"""

import itertools
import sys


def member(n, g, a):
    return a // g % n


def offset(n, g, a):
    return a // (g * n) * g + a % g


def inverse(n, g, h, m):
    return (m // g * n + h) * g + m % g


def log2(value):
    assert value > 0 and value & (value - 1) == 0, value
    return value.bit_length() - 1


def slice_member(n, g, address):
    """Address bits [g + k - 1 : g]."""
    return (address >> log2(g)) & (n - 1)


def slice_offset(n, g, base, address):
    """Round bits above g + k minus the base's round bits, joined to the bits below g."""
    high = log2(g) + log2(n)
    return ((address >> high) - (base >> high)) << log2(g) | address & (g - 1)


def slice_inverse(n, g, h, m):
    """Member index inserted between bit g - 1 and bit g of the member offset."""
    return (m >> log2(g)) << (log2(g) + log2(n)) | h << log2(g) | m & (g - 1)


SHAPES = [(n, g, rounds) for n in (2, 4, 8) for g in (1, 2, 4, 8, 16, 32, 64)
          for rounds in (1, 2, 3) if n * g * rounds <= 4096]


def check_bijection(failures):
    """Every byte has one owner, every member byte one region byte, bits equal division."""
    for n, g, rounds in SHAPES:
        size = n * g * rounds
        base = 0x8000_0000 + 5 * n * g
        local = [h * 3 * g for h in range(n)]
        seen = {}
        for a in range(size):
            h, m = member(n, g, a), offset(n, g, a)
            x = base + a
            if not (h < n and m < size // n):
                failures.append('range n=%d g=%d a=%d' % (n, g, a))
            if inverse(n, g, h, m) != a or slice_inverse(n, g, h, m) != a:
                failures.append('inverse n=%d g=%d a=%d' % (n, g, a))
            if slice_member(n, g, x) != h or slice_offset(n, g, base, x) != m:
                failures.append('bits n=%d g=%d a=%d' % (n, g, a))
            target = local[h] + m
            if not local[h] <= target < local[h] + size // n:
                failures.append('local n=%d g=%d a=%d' % (n, g, a))
            if target % g != x % g:
                failures.append('low bits n=%d g=%d a=%d' % (n, g, a))
            seen.setdefault((h, m), []).append(a)
        owners = {key: len(value) for key, value in seen.items()}
        expected = {(h, m) for h in range(n) for m in range(size // n)}
        if set(owners) != expected or any(count != 1 for count in owners.values()):
            failures.append('bijection n=%d g=%d size=%d' % (n, g, size))
        for h, m in expected:
            a = inverse(n, g, h, m)
            if member(n, g, a) != h or offset(n, g, a) != m:
                failures.append('inverse right n=%d g=%d h=%d m=%d' % (n, g, h, m))


def pieces(n, g, start, length):
    """Cut [start, start + length) before every byte that starts a stripe."""
    cuts = [start] + list(range((start // g + 1) * g, start + length, g))
    return [(lo, hi) for lo, hi in zip(cuts, cuts[1:] + [start + length])]


def check_incr(failures):
    """Each piece is on one member at consecutive local bytes, and no cut can be dropped."""
    for n, g, rounds in SHAPES:
        size = n * g * rounds
        # breaks[a]: byte a does not continue byte a - 1 on the same member and local address.
        breaks = [0] + [int(member(n, g, a) != member(n, g, a - 1)
                            or offset(n, g, a) != offset(n, g, a - 1) + 1)
                        for a in range(1, size)]
        if any(breaks[a] != (a % g == 0) for a in range(1, size)):
            failures.append('cut points n=%d g=%d' % (n, g))
        total = [0]
        for value in breaks:
            total.append(total[-1] + value)
        # Starts cover one round of all members. Lengths reach two stripe edges, so bursts
        # also cross from the last member back to member 0.
        for start in range(min(size, n * g + 1)):
            for length in range(1, min(2 * g + 2, size - start) + 1):
                parts = pieces(n, g, start, length)
                if any(total[hi] - total[lo + 1] for lo, hi in parts):
                    failures.append('piece n=%d g=%d start=%d' % (n, g, start))
                if not all(breaks[lo] for lo, _ in parts[1:]):
                    failures.append('cut not needed n=%d g=%d start=%d' % (n, g, start))


def one_member(n, g, addresses):
    return len({member(n, g, a) for a in addresses}) == 1


def check_wrap_fixed_exclusive(failures):
    """WRAP containers, FIXED beats and exclusive bursts against the stripe size."""
    for n, g, rounds in SHAPES:
        size = n * g * rounds
        container = 1
        while container <= size:
            for base in range(0, size, container):
                inside = one_member(n, g, range(base, base + container))
                if inside != (container <= g):
                    failures.append('wrap n=%d g=%d container=%d' % (n, g, container))
            container *= 2
        for beat in (1, 2, 4, 8):
            for start in range(0, size - beat + 1, beat):
                # A FIXED burst repeats the bytes of its first beat.
                if one_member(n, g, [start + i for i in range(beat)] * 4) != (beat <= g):
                    failures.append('fixed n=%d g=%d start=%d' % (n, g, start))
        for start in range(size):
            for length in (1, 2, 4, 8, 16, 32, 64, 128):
                if start + length > size:
                    continue
                crosses = any(a % g == 0 for a in range(start + 1, start + length))
                if crosses == one_member(n, g, range(start, start + length)):
                    failures.append('exclusive n=%d g=%d start=%d' % (n, g, start))


def whole_lines(g, line, base):
    return line & (line - 1) == 0 and g % line == 0 and base % line == 0


def check_lines(failures):
    """The cache line rule keeps aligned lines whole, and it is needed."""
    for n, g, rounds in SHAPES:
        size = n * g * rounds
        for line in (1, 2, 4, 8, 16, 32, 64, 128):
            if line > size:
                continue
            whole = all(one_member(n, g, range(x, x + line)) for x in range(0, size, line))
            if whole != whole_lines(g, line, 0):
                failures.append('line n=%d g=%d line=%d' % (n, g, line))
    if one_member(2, 32, range(0, 64)) or whole_lines(32, 64, 0):
        failures.append('line counterexample n=2 g=32 line=64')


def check_rules(failures):
    """Each shape rule is needed: breaking it breaks a formula."""
    n, g = 4, 16
    # A base not aligned to G N: the address bits no longer give the member index.
    base = 0x1000 + g
    if all(slice_member(n, g, base + a) == member(n, g, a) for a in range(n * g)):
        failures.append('rule base alignment')
    # A size that is not a multiple of G N: members get unequal byte counts.
    counts = [sum(1 for a in range(n * g + g) if member(n, g, a) == h) for h in range(n)]
    if len(set(counts)) == 1:
        failures.append('rule size multiple')
    # A local address not aligned to G: the low address bits do not pass unchanged.
    if all((g // 2 + offset(n, g, a)) % g == a % g for a in range(n * g)):
        failures.append('rule local alignment')
    # A stripe smaller than an 8-byte alignment word: one word spans two members.
    if all(one_member(n, 4, range(w, w + 8)) for w in range(0, 4 * n * 4, 8)):
        failures.append('rule alignment word')
    # A routing window per member: the window count is N whatever the stripe count.
    for stripes in (n, 64 * n, 4096 * n):
        windows = {member(n, g, s * g) for s in range(stripes)}
        if len(windows) != n:
            failures.append('rule routing windows %d' % stripes)


def check_example(failures):
    """The worked example: base 0x8000_0000, four members, 256-byte stripes."""
    base, n, g = 0x8000_0000, 4, 256
    for address, h, local in ((0x8000_0340, 3, 0x40), (0x8000_0740, 3, 0x140)):
        a = address - base
        if (member(n, g, a), offset(n, g, a)) != (h, local):
            failures.append('example %#x' % address)
        if (slice_member(n, g, address), slice_offset(n, g, base, address)) != (h, local):
            failures.append('example bits %#x' % address)


def main():
    failures = []
    for check in (check_bijection, check_incr, check_wrap_fixed_exclusive, check_lines,
                  check_rules, check_example):
        before = len(failures)
        check(failures)
        print('%s %s' % ('PASS' if len(failures) == before else 'FAIL', check.__name__))
    for failure in itertools.islice(failures, 20):
        print('FAIL', failure)
    print('%d shapes, %d failures' % (len(SHAPES), len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
