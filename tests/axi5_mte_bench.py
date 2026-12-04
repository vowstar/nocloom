"""AXI5 Memory Tagging Extension (MTE) end-to-end RTL verification against an independent Python
tagged memory model (IHI 0022 Issue L A12.2.4 to A12.2.7).

Modes:
  widths32   : 32-bit network, all 9 width pairs {64,128,256} x {64,128,256}, all read/write tag
               operations, strobe-aware narrow merging, mid-word WRAP bursts, backpressure.
  widths64   : 64-bit network, all 9 width pairs {64,128,256} x {64,128,256}, strobe-aware narrow
               merging, mid-word WRAP bursts, random backpressure.
  twopart    : Deterministic two-part B merge (combined, Completion-first incl. SLVERR+Pass,
               Match-first, interleaved other-ID), unique_id, pooled IDs, async CDC.
  stress     : Concurrent stress covering single-context R/W target, multi-pending out-of-order
               two-part B (shared, pooled, separate R/W, async CDC with 16-byte links).
  nontag_err : Targets without tags (AXI5 mte:none with split, AXI4, APB4), decode miss, all local
               SLVERR rules (A12.2.4, A12.10, A12.11, A12.13), target timeout on_expiry: error.
  check      : interface_check: all clean traffic and parity fault injection on AxCTLCHK3,
               WTAGCHK, BRESPCHK (BCOMP/BTAGMATCH) and RTAGCHK.
"""
import argparse
import json
import random
import subprocess
import tempfile
from pathlib import Path

from cross_hardware_sim import simulate
from sim_engine import generated_rtl

# AXI5 tag operation encodings (IHI 0022 Issue L Tables A12.10, A12.12).
OP_INVALID = 0
OP_TRANSFER = 1
OP_UPDATE = 2  # write only (reserved on read)
OP_MATCH = 3   # write only
OP_FETCH = 3   # read only

# AXI5 BTAGMATCH encodings (Table A12.15).
TM_NONE = 0
TM_SEPARATE = 1
TM_FAIL = 2
TM_PASS = 3


def generate_network(cli, work, name, cfg):
    work.mkdir(parents=True, exist_ok=True)
    yaml_path = work / f'{name}.yaml'
    yaml_path.write_text(json.dumps(cfg, indent=1) + '\n')
    out = work / 'generated'
    proc = subprocess.run([cli, 'generate', str(yaml_path), '--out-dir', str(out)],
                          capture_output=True, text=True, timeout=600)
    if proc.returncode:
        raise RuntimeError(f'generate failed for {name}:\n{proc.stderr}')
    mapping = json.loads((out / f'nocloom_{name}.map.json').read_text())
    rtl = generated_rtl(out / f'nocloom_{name}.v')
    (work / 'network.v').write_text(rtl)
    return mapping['ports']


def sv_decls(ports, clocks=('clk_main',)):
    decl, init = [], []
    for p in ports:
        name = p['name']
        if name in clocks:
            continue
        kind = 'reg' if p['direction'] == 'input' else 'wire'
        decl.append(f"{kind} [{p['width'] - 1}:0] {name};")
        if p['direction'] == 'input' and name != 'reset_n':
            init.append(f"{name} = 0;")
    conn = ', '.join(f".{p['name']}({p['name']})" for p in ports)
    return '\n'.join(decl), ' '.join(init), conn


def beat_addr(addr, length, size, burst, k):
    step = 1 << size
    if burst == 0:
        return addr
    if burst == 2:
        container = step * (length + 1)
        base = addr & ~(container - 1)
        return base + ((addr - base + k * step) % container)
    return addr if k == 0 else (addr & ~(step - 1)) + k * step


def beat_span(addr, length, size, burst, k):
    """Return (lo, hi) addressed byte range [lo, hi) for beat k."""
    b = beat_addr(addr, length, size, burst, k)
    hi = (b | ((1 << size) - 1)) + 1
    return b, hi


class TaggedMemoryModel:
    """Independent byte + 16-byte-granule tag memory model from IHI 0022 Issue L A12.2.4-A12.2.7."""

    def __init__(self, has_tags=True):
        self.has_tags = has_tags
        self.data = {}
        self.tags = {}

    def apply_write(self, addr, length, size, burst, tag_op, beats, port_bytes):
        """Apply write transaction and return expected (bresp, bcomp, btagmatch).

        Each beat in `beats` is (wdata_int, wstrb_int, wtag_int, wtagupdate_int).
        """
        gcount = max(1, port_bytes // 16)
        match_ok = True
        for k, (wdata, wstrb, wtag, wupd) in enumerate(beats):
            lo, hi = beat_span(addr, length, size, burst, k)
            word_base = lo & ~(port_bytes - 1)
            # Data bytes.
            for lane in range(port_bytes):
                if (wstrb >> lane) & 1:
                    self.data[word_base + lane] = (wdata >> (lane * 8)) & 0xFF
            # Tag operations per 16-byte granule touched by this beat.
            if not self.has_tags:
                continue
            for g in range(gcount):
                if port_bytes <= 16:
                    gran = lo >> 4
                    glo, ghi = gran * 16, gran * 16 + 16
                else:
                    glo = word_base + g * 16
                    ghi = glo + 16
                    gran = glo >> 4
                touched = glo < hi and ghi > lo
                if not touched:
                    continue
                nib = (wtag >> (g * 4)) & 0xF
                upd = (wupd >> g) & 1
                if tag_op == OP_TRANSFER:
                    self.tags[gran] = nib
                elif tag_op == OP_UPDATE:
                    if upd:
                        self.tags[gran] = nib
                elif tag_op == OP_MATCH:
                    # Any strobed lane in this granule triggers a tag check.
                    strobed_in_g = False
                    for lane in range(port_bytes):
                        if ((wstrb >> lane) & 1) and glo <= (word_base + lane) < ghi:
                            strobed_in_g = True
                            break
                    if strobed_in_g and self.tags.get(gran, 0) != nib:
                        match_ok = False
        if tag_op == OP_MATCH:
            tm = (TM_PASS if match_ok else TM_FAIL) if self.has_tags else TM_FAIL
        else:
            tm = TM_NONE
        return 0, 1, tm

    def apply_read(self, addr, length, size, burst, tag_op, port_bytes):
        """Return list of per-beat (expected_bytes_by_lane, expected_rtag_by_granule)."""
        gcount = max(1, port_bytes // 16)
        out = []
        for k in range(length + 1):
            lo, hi = beat_span(addr, length, size, burst, k)
            word_base = lo & ~(port_bytes - 1)
            exp_bytes = {}
            for byte_addr in range(lo, hi):
                exp_bytes[byte_addr - word_base] = self.data.get(byte_addr, 0)
            exp_tags = {}
            for g in range(gcount):
                if port_bytes <= 16:
                    gran = lo >> 4
                    glo, ghi = gran * 16, gran * 16 + 16
                else:
                    glo = word_base + g * 16
                    ghi = glo + 16
                    gran = glo >> 4
                if glo < hi and ghi > lo:
                    if self.has_tags and tag_op in (OP_TRANSFER, OP_FETCH):
                        exp_tags[g] = self.tags.get(gran, 0)
                    else:
                        exp_tags[g] = 0
            out.append((exp_bytes, exp_tags))
        return out


# ---------------------------------------------------------------------------
# Modes widths32 & widths64: all 9 width pairs {64, 128, 256} x {64, 128, 256}
# ---------------------------------------------------------------------------

WIDTHS = (64, 128, 256)
TARGET_BASE_STEP = 0x10000
REGION_STRIDE = 0x1000  # 4 KiB per (source, target) pair; 64 lines of 64B


def make_widths_cfg(net_bits):
    sources = [
        dict(name=f's{w}', clock_domain='main', protocol='axi5', data_width=w,
             id_width=3, len_width=8, max_outstanding=4, narrow_bursts='merge',
             axi5=dict(mte='standard'))
        for w in WIDTHS
    ]
    targets = [
        dict(name=f't{w}', clock_domain='main', protocol='axi5', data_width=w,
             id_width=6, len_width=8, max_outstanding=4, attributes='amba',
             axi5=dict(mte='standard'),
             mappings=[dict(base=hex(i * TARGET_BASE_STEP), size=hex(TARGET_BASE_STEP),
                            local_address='0x0')])
        for i, w in enumerate(WIDTHS)
    ]
    return dict(
        schema_version=10, name=f'axi5_mte_w{net_bits}', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=sources, targets=targets,
        transport=dict(data_width=net_bits),
        connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))


def build_pair_ops(rng, model, base, src_bytes, pair_id):
    """Build a rich sequence of MTE writes & reads for one (source, target) pair and run them
    through the independent Python TaggedMemoryModel to collect exact expectations."""
    ops = []
    gcount = max(1, src_bytes // 16)
    full_size = {8: 3, 16: 4, 32: 5}[src_bytes]

    def make_wbeats(addr, length, size, burst, gran_tag_fn, gran_upd_fn, strb_mode='full'):
        beats = []
        for k in range(length + 1):
            lo, hi = beat_span(addr, length, size, burst, k)
            word_base = lo & ~(src_bytes - 1)
            wdata = 0
            wstrb = 0
            for lane in range(src_bytes):
                baddr = word_base + lane
                if lo <= baddr < hi:
                    byte_val = ((baddr * 37 + pair_id * 13 + len(ops) * 7 + k) ^ 0xA5) & 0xFF
                    wdata |= byte_val << (lane * 8)
                    if strb_mode == 'full':
                        wstrb |= 1 << lane
                    elif strb_mode == 'zero':
                        pass
                    elif strb_mode == 'low_gran_only':
                        if ((baddr >> 4) & 1) == 0:
                            wstrb |= 1 << lane
            wtag = 0
            wupd = 0
            for g in range(gcount):
                gran = (lo >> 4) if src_bytes <= 16 else ((word_base + g * 16) >> 4)
                wtag |= (gran_tag_fn(gran) & 0xF) << (g * 4)
                wupd |= (gran_upd_fn(gran) & 1) << g
            beats.append((wdata, wstrb, wtag, wupd))
        return beats

    def add_write(addr, length, size, burst, tag_op, gran_tag_fn, gran_upd_fn,
                  strb_mode='full', tx_id=0):
        beats = make_wbeats(addr, length, size, burst, gran_tag_fn, gran_upd_fn, strb_mode)
        bresp, bcomp, btm = model.apply_write(addr, length, size, burst, tag_op, beats, src_bytes)
        ops.append(dict(kind='W', addr=addr, length=length, size=size, burst=burst,
                        tag_op=tag_op, id=tx_id, beats=beats,
                        exp_bresp=bresp, exp_bcomp=bcomp, exp_btm=btm))

    def add_read(addr, length, size, burst, tag_op, tx_id=0):
        exp = model.apply_read(addr, length, size, burst, tag_op, src_bytes)
        ops.append(dict(kind='R', addr=addr, length=length, size=size, burst=burst,
                        tag_op=tag_op, id=tx_id, exp_beats=exp))

    line_beats = 64 // src_bytes - 1

    # 1. Full 64-byte line Update (all 4 granules updated with distinct tags).
    line0 = base + 0x000
    tmap0 = { (line0 >> 4) + i: ((pair_id * 3 + i + 1) & 0xF) or 1 for i in range(4) }
    add_write(line0, line_beats, full_size, 1, OP_UPDATE,
              lambda g: tmap0[g], lambda g: 1, tx_id=0)
    add_read(line0, line_beats, full_size, 1, OP_TRANSFER, tx_id=1)
    add_read(line0, line_beats, full_size, 1, OP_FETCH, tx_id=2)
    add_read(line0, line_beats, full_size, 1, OP_INVALID, tx_id=3)

    # 2. Selective Update: update granules 1 and 3 only (WTAGUPDATE=0 on 0 and 2), with WSTRB=0
    #    (tag-only write!). Data must stay intact, only granules 1 and 3 tags change.
    tmap1 = { (line0 >> 4) + i: ((tmap0[(line0 >> 4) + i] ^ 0x7) & 0xF) for i in range(4) }
    add_write(line0, line_beats, full_size, 1, OP_UPDATE,
              lambda g: tmap1[g], lambda g: (g & 1), strb_mode='zero', tx_id=4)
    add_read(line0, line_beats, full_size, 1, OP_TRANSFER, tx_id=5)
    add_read(line0, line_beats, full_size, 1, OP_FETCH, tx_id=6)

    # 3. Match Pass on line0 (using current exact tags), and Match Fail (flipping granule 2 tag).
    cur0 = { (line0 >> 4) + i: model.tags[(line0 >> 4) + i] for i in range(4) }
    add_write(line0, line_beats, full_size, 1, OP_MATCH,
              lambda g: cur0[g], lambda g: 0, tx_id=7)
    add_write(line0, line_beats, full_size, 1, OP_MATCH,
              lambda g: cur0[g] ^ (0x5 if (g & 3) == 2 else 0), lambda g: 0, tx_id=0)
    # Match Pass where an unstrobed granule carries a decoy wrong tag (only even granules strobed).
    add_write(line0, line_beats, full_size, 1, OP_MATCH,
              lambda g: cur0[g] ^ (0xF if (g & 1) == 1 else 0), lambda g: 0,
              strb_mode='low_gran_only', tx_id=1)
    add_read(line0, line_beats, full_size, 1, OP_TRANSFER, tx_id=2)

    # 4. Transfer write on line1 (64B) followed by Invalid write with decoy tags (tags must hold).
    line1 = base + 0x040
    tmap2 = { (line1 >> 4) + i: ((0xC - i + pair_id) & 0xF) for i in range(4) }
    add_write(line1, line_beats, full_size, 1, OP_TRANSFER,
              lambda g: tmap2[g], lambda g: 0, tx_id=3)
    add_write(line1, line_beats, full_size, 1, OP_INVALID,
              lambda g: 0xF, lambda g: 1, tx_id=4)
    add_read(line1, line_beats, full_size, 1, OP_TRANSFER, tx_id=5)

    # 5. Narrow tagged writes merged into wider words (size=2 = 4B and size=3 = 8B across 32B =
    #    2 granules): Update, tag-only Update (WSTRB=0), Match Pass, Match Fail.
    line2 = base + 0x080
    ntags = { (line2 >> 4) + i: ((0x5 + i * 3 + pair_id) & 0xF) for i in range(4) }
    # 8 beats of 4 bytes (32 bytes = granules 0 and 1) via narrow Update.
    add_write(line2, 7, 2, 1, OP_UPDATE, lambda g: ntags[g], lambda g: 1, tx_id=6)
    # 4 beats of 8 bytes at line2+0x20 (granules 2 and 3) via narrow Transfer.
    add_write(line2 + 0x20, 3, 3, 1, OP_TRANSFER, lambda g: ntags[g], lambda g: 0, tx_id=7)
    add_read(line2, line_beats, full_size, 1, OP_TRANSFER, tx_id=0)
    # Narrow tag-only Update (WSTRB=0, size=2, 4 beats = 16 bytes = granule 1 only).
    ntags_new1 = (ntags[(line2 >> 4) + 1] ^ 0xA) & 0xF
    add_write(line2 + 0x10, 3, 2, 1, OP_UPDATE,
              lambda g: ntags_new1, lambda g: 1, strb_mode='zero', tx_id=1)
    add_read(line2, line_beats, full_size, 1, OP_FETCH, tx_id=2)
    # Narrow Match Pass & Narrow Match Fail across granules 0 and 1 (8 beats of 4 bytes).
    cur2 = { (line2 >> 4) + i: model.tags[(line2 >> 4) + i] for i in range(4) }
    add_write(line2, 7, 2, 1, OP_MATCH, lambda g: cur2[g], lambda g: 0, tx_id=3)
    add_write(line2, 7, 2, 1, OP_MATCH,
              lambda g: cur2[g] ^ (0x3 if g == (line2 >> 4) + 1 else 0),
              lambda g: 0, tx_id=4)

    # 6. WRAP 64-byte burst starting at +0x20 (granules 2, 3, 0, 1).
    line3 = base + 0x0C0
    wtags = { (line3 >> 4) + i: ((0x9 + i * 2 + pair_id) & 0xF) for i in range(4) }
    add_write(line3 + 0x20, line_beats, full_size, 2, OP_UPDATE,
              lambda g: wtags[g], lambda g: 1, tx_id=5)
    add_read(line3 + 0x20, line_beats, full_size, 2, OP_TRANSFER, tx_id=6)
    add_write(line3 + 0x20, line_beats, full_size, 2, OP_MATCH,
              lambda g: wtags[g], lambda g: 0, tx_id=7)
    add_write(line3 + 0x20, line_beats, full_size, 2, OP_MATCH,
              lambda g: wtags[g] ^ (0x1 if g == (line3 >> 4) else 0), lambda g: 0, tx_id=0)

    # 7. Narrow writes where unstrobed beats in a 16B granule carry invalid (zero or
    #    stale) WTAG while a later strobed beat carries the real tag, plus tag-only Update
    #    fallback when no beat in the granule has any strobe set (IHI 0022L A12.2.2, A12.2.6).
    def add_custom_write(addr, size, burst, tag_op, beat_specs, tx_id):
        length = len(beat_specs) - 1
        beats = []
        for k, (strobed, tag_val, upd_val) in enumerate(beat_specs):
            lo, hi = beat_span(addr, length, size, burst, k)
            word_base = lo & ~(src_bytes - 1)
            wdata = 0
            wstrb = 0
            for lane in range(src_bytes):
                baddr = word_base + lane
                if lo <= baddr < hi:
                    byte_val = ((baddr * 41 + pair_id * 17 + len(ops) * 5 + k) ^ 0x5A) & 0xFF
                    wdata |= byte_val << (lane * 8)
                    if strobed:
                        wstrb |= 1 << lane
            wtag = 0
            wupd = 0
            for g in range(gcount):
                wtag |= (tag_val & 0xF) << (g * 4)
                wupd |= (upd_val & 1) << g
            beats.append((wdata, wstrb, wtag, wupd))
        bresp, bcomp, btm = model.apply_write(addr, length, size, burst, tag_op, beats, src_bytes)
        ops.append(dict(kind='W', addr=addr, length=length, size=size, burst=burst,
                        tag_op=tag_op, id=tx_id, beats=beats,
                        exp_bresp=bresp, exp_bcomp=bcomp, exp_btm=btm))

    line4 = base + 0x100
    t4 = {(line4 >> 4) + j: (((pair_id + 5 + j * 3) & 0xF) or 1) for j in range(4)}
    g4_0 = (line4 >> 4) + 0
    g4_1 = (line4 >> 4) + 1
    add_write(line4, line_beats, full_size, 1, OP_UPDATE, lambda g: t4[g], lambda g: 1, tx_id=1)
    # 7a. 8B narrow beats in granule 0: unstrobed-then-strobed Match Pass, Match Fail,
    #     strobed-then-unstrobed Match Pass, strobe-preferred Update, all-unstrobed Update.
    add_custom_write(line4, 3, 1, OP_MATCH, [(False, 0, 0), (True, t4[g4_0], 0)], tx_id=2)
    add_custom_write(line4, 3, 1, OP_MATCH,
                     [(False, t4[g4_0], 0), (True, t4[g4_0] ^ 0x6, 0)], tx_id=3)
    add_custom_write(line4, 3, 1, OP_MATCH,
                     [(True, t4[g4_0], 0), (False, t4[g4_0] ^ 0x9, 0)], tx_id=4)
    new_t4_0 = (t4[g4_0] ^ 0x3) or 2
    add_custom_write(line4, 3, 1, OP_UPDATE, [(False, 0, 0), (True, new_t4_0, 1)], tx_id=5)
    add_read(line4, line_beats, full_size, 1, OP_TRANSFER, tx_id=6)
    fb_t4_0 = (new_t4_0 ^ 0x5) or 3
    add_custom_write(line4, 3, 1, OP_UPDATE, [(False, fb_t4_0, 1), (False, fb_t4_0, 1)], tx_id=7)
    add_read(line4, line_beats, full_size, 1, OP_TRANSFER, tx_id=0)
    # 7b. 4B narrow beats across granule 1: unstrobed beats around one strobed beat.
    add_custom_write(line4 + 0x10, 2, 1, OP_MATCH,
                     [(False, 0, 0), (False, 0, 0), (True, t4[g4_1], 0), (False, 0xF, 0)], tx_id=1)
    add_custom_write(line4 + 0x10, 2, 1, OP_MATCH,
                     [(False, t4[g4_1], 0), (False, t4[g4_1], 0),
                      (True, t4[g4_1] ^ 0x5, 0), (False, t4[g4_1], 0)], tx_id=2)
    # 7c. Two granules in one 32B merged burst (4 x 8B beats), both starting unstrobed.
    add_custom_write(line4, 3, 1, OP_MATCH,
                     [(False, 0, 0), (True, fb_t4_0, 0),
                      (False, 0, 0), (True, t4[g4_1], 0)], tx_id=3)
    add_custom_write(line4, 3, 1, OP_MATCH,
                     [(False, fb_t4_0, 0), (True, fb_t4_0, 0),
                      (False, t4[g4_1], 0), (True, t4[g4_1] ^ 0x4, 0)], tx_id=4)

    # 8. 64B WRAP bursts starting mid-target-word (0x08, 0x18, 0x28, 0x38 floored to
    #    src_bytes) covering Update, Transfer, Fetch, Match Pass/Fail and INCR read-back.
    seen_offs = []
    for raw_off in (0x08, 0x18, 0x28, 0x38):
        off = (raw_off // src_bytes) * src_bytes
        if off not in seen_offs:
            seen_offs.append(off)
    for n, off in enumerate(seen_offs):
        wline = base + 0x140 + 0x40 * n
        mtags = {(wline >> 4) + j: ((pair_id + 3 * j + n + 1) & 0xF) for j in range(4)}
        add_write(wline + off, line_beats, full_size, 2, OP_UPDATE,
                  lambda g: mtags[g], lambda g: 1, tx_id=(n * 3) % 8)
        add_read(wline, line_beats, full_size, 1, OP_TRANSFER, tx_id=(n * 3 + 1) % 8)
        add_read(wline + off, line_beats, full_size, 2, OP_FETCH, tx_id=(n * 3 + 2) % 8)
        add_write(wline + off, line_beats, full_size, 2, OP_MATCH,
                  lambda g: mtags[g], lambda g: 0, tx_id=(n * 3 + 3) % 8)
        add_write(wline + off, line_beats, full_size, 2, OP_MATCH,
                  lambda g: mtags[g] ^ (1 if g == (wline >> 4) else 0),
                  lambda g: 0, tx_id=(n * 3 + 4) % 8)
        mtags2 = {g: (v ^ 0x6) for g, v in mtags.items()}
        add_write(wline + off, line_beats, full_size, 2, OP_TRANSFER,
                  lambda g: mtags2[g], lambda g: 0, tx_id=(n * 3 + 5) % 8)
        add_read(wline, line_beats, full_size, 1, OP_TRANSFER, tx_id=(n * 3 + 6) % 8)

    # 8b. Upsize hold-word strobe merge: 64B WRAP starting at +0x08 on 64-bit source
    #     puts beat 0 (0x08..0x0f, unstrobed) into axi4_upsize hold storage and beat 7
    #     (0x00..0x07, strobed) into the completing merge of the same granule 0.
    if src_bytes == 8:
        hline = base + 0x280
        htags = {(hline >> 4) + j: (((pair_id + 9 + j * 3) & 0xF) or 1) for j in range(4)}
        hg0 = hline >> 4
        add_write(hline, line_beats, full_size, 1, OP_UPDATE, lambda g: htags[g], lambda g: 1,
                  tx_id=5)
        add_custom_write(
            hline + 0x08, 3, 2, OP_MATCH,
            [(False, 0, 0),
             (True, htags[hg0 + 1], 0), (True, htags[hg0 + 1], 0),
             (True, htags[hg0 + 2], 0), (True, htags[hg0 + 2], 0),
             (True, htags[hg0 + 3], 0), (True, htags[hg0 + 3], 0),
             (True, htags[hg0], 0)],
            tx_id=6)
        add_custom_write(
            hline + 0x08, 3, 2, OP_MATCH,
            [(False, htags[hg0], 0),
             (True, htags[hg0 + 1], 0), (True, htags[hg0 + 1], 0),
             (True, htags[hg0 + 2], 0), (True, htags[hg0 + 2], 0),
             (True, htags[hg0 + 3], 0), (True, htags[hg0 + 3], 0),
             (True, htags[hg0] ^ 0x5, 0)],
            tx_id=7)

    return ops


def gen_tagged_target_sv(tname, twidth, id_width, mem_bytes, seed, two_part_rotate=True):
    """Generate a Verilog tagged memory target responder supporting combined and two-part B."""
    tbytes = twidth // 8
    gcount = max(1, tbytes // 16)
    tag_bits = gcount * 4
    p = f'nl_t_{tname}_'
    gran_count = mem_bytes // 16
    return f'''
reg [7:0] mem_{tname} [0:{mem_bytes - 1}];
reg [3:0] tmem_{tname} [0:{gran_count - 1}];
integer t_writes_{tname} = 0, t_reads_{tname} = 0;

function automatic [31:0] tbeat_{tname}(input [31:0] a, input [7:0] len, input [2:0] sz,
                                        input [1:0] brst, input integer k);
  reg [31:0] step, cont, b;
  begin
    step = 32'd1 << sz;
    if (brst == 2'd0) tbeat_{tname} = a;
    else if (brst == 2'd2) begin
      cont = step * (len + 1); b = a & ~(cont - 1);
      tbeat_{tname} = b + ((a - b + k * step) % cont);
    end else tbeat_{tname} = (k == 0) ? a : ((a & ~(step - 1)) + k * step);
  end
endfunction

initial begin : init_mem_{tname}
  integer idx;
  for (idx = 0; idx < {mem_bytes}; idx = idx + 1) mem_{tname}[idx] = 8'd0;
  for (idx = 0; idx < {gran_count}; idx = idx + 1) tmem_{tname}[idx] = 4'd0;
end

// Write responder with optional combined / Completion-first / Match-first rotation and backpressure.
initial begin : write_{tname}
  integer k, lane, g, lfsr, mode;
  reg [31:0] a, b, lo, hi, wbase, glo, ghi, gran;
  reg [7:0] len;
  reg [2:0] sz;
  reg [1:0] brst, top;
  reg [{id_width - 1}:0] wid;
  reg match_ok, any_strb;
  reg [3:0] nib;
  lfsr = {seed};
  {p}awready = 0; {p}wready = 0; {p}bvalid = 0; {p}bresp = 0; {p}bid = 0;
  {p}bcomp = 1; {p}btagmatch = 0;
  wait (reset_n);
  forever begin
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    repeat (lfsr % 3) @(negedge clk_main);
    {p}awready = 1;
    @(posedge clk_main);
    while (!{p}awvalid) @(posedge clk_main);
    a = {p}awaddr; len = {p}awlen; sz = {p}awsize; brst = {p}awburst;
    wid = {p}awid; top = {p}awtagop;
    @(negedge clk_main); {p}awready = 0;

    match_ok = 1'b1;
    for (k = 0; k <= len; k = k + 1) begin
      lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
      if ((lfsr & 3) == 0) @(negedge clk_main);
      {p}wready = 1;
      @(posedge clk_main);
      while (!{p}wvalid) @(posedge clk_main);
      check({p}wlast == (k == len), "T_WLAST_{tname}");
      b = tbeat_{tname}(a, len, sz, brst, k);
      lo = b;
      hi = (b | ((32'd1 << sz) - 32'd1)) + 32'd1;
      wbase = lo & ~32'd{tbytes - 1};
      for (lane = 0; lane < {tbytes}; lane = lane + 1) begin
        if ({p}wstrb[lane]) mem_{tname}[wbase + lane] = {p}wdata[lane*8 +: 8];
      end
      for (g = 0; g < {gcount}; g = g + 1) begin
        if ({tbytes} <= 16) begin
          gran = lo >> 4; glo = gran * 16; ghi = glo + 16;
        end else begin
          glo = wbase + g * 16; ghi = glo + 16; gran = glo >> 4;
        end
        if (glo < hi && ghi > lo) begin
          nib = {p}wtag[g*4 +: 4];
          if (top == 2'd1) begin
            tmem_{tname}[gran] = nib;
          end else if (top == 2'd2) begin
            if ({p}wtagupdate[g]) tmem_{tname}[gran] = nib;
          end else if (top == 2'd3) begin
            any_strb = 1'b0;
            for (lane = 0; lane < {tbytes}; lane = lane + 1)
              if ({p}wstrb[lane] && (wbase + lane) >= glo && (wbase + lane) < ghi)
                any_strb = 1'b1;
            if (any_strb && tmem_{tname}[gran] != nib) match_ok = 1'b0;
          end
        end
      end
      @(negedge clk_main); {p}wready = 0;
    end

    t_writes_{tname} = t_writes_{tname} + 1;
    mode = { 't_writes_' + tname + ' % 3' if two_part_rotate else '0' };
    if (top != 2'd3 || mode == 0) begin
      // Combined B.
      {p}bid = wid; {p}bresp = 2'd0; {p}bcomp = 1'b1;
      {p}btagmatch = (top == 2'd3) ? (match_ok ? 2'd3 : 2'd2) : 2'd0;
      {p}bvalid = 1;
      @(posedge clk_main); while (!{p}bready) @(posedge clk_main);
      @(negedge clk_main); {p}bvalid = 0;
    end else if (mode == 1) begin
      // Completion first, then Match.
      {p}bid = wid; {p}bresp = 2'd0; {p}bcomp = 1'b1; {p}btagmatch = 2'd1; {p}bvalid = 1;
      @(posedge clk_main); while (!{p}bready) @(posedge clk_main);
      @(negedge clk_main); {p}bvalid = 0;
      @(negedge clk_main);
      {p}bid = wid; {p}bresp = 2'd0; {p}bcomp = 1'b0;
      {p}btagmatch = match_ok ? 2'd3 : 2'd2; {p}bvalid = 1;
      @(posedge clk_main); while (!{p}bready) @(posedge clk_main);
      @(negedge clk_main); {p}bvalid = 0;
    end else begin
      // Match first, then Completion.
      {p}bid = wid; {p}bresp = 2'd0; {p}bcomp = 1'b0;
      {p}btagmatch = match_ok ? 2'd3 : 2'd2; {p}bvalid = 1;
      @(posedge clk_main); while (!{p}bready) @(posedge clk_main);
      @(negedge clk_main); {p}bvalid = 0;
      @(negedge clk_main);
      {p}bid = wid; {p}bresp = 2'd0; {p}bcomp = 1'b1; {p}btagmatch = 2'd1; {p}bvalid = 1;
      @(posedge clk_main); while (!{p}bready) @(posedge clk_main);
      @(negedge clk_main); {p}bvalid = 0;
    end
  end
end

// Read responder with backpressure.
initial begin : read_{tname}
  integer k, lane, g, lfsr;
  reg [31:0] a, b, lo, wbase, gran;
  reg [7:0] len;
  reg [2:0] sz;
  reg [1:0] brst, top;
  reg [{id_width - 1}:0] rid;
  lfsr = {seed + 7919};
  {p}arready = 0; {p}rvalid = 0; {p}rresp = 0; {p}rid = 0; {p}rlast = 0;
  {p}rdata = 0; {p}rtag = 0;
  wait (reset_n);
  forever begin
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    repeat (lfsr % 3) @(negedge clk_main);
    {p}arready = 1;
    @(posedge clk_main);
    while (!{p}arvalid) @(posedge clk_main);
    a = {p}araddr; len = {p}arlen; sz = {p}arsize; brst = {p}arburst;
    rid = {p}arid; top = {p}artagop;
    @(negedge clk_main); {p}arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      b = tbeat_{tname}(a, len, sz, brst, k);
      lo = b;
      wbase = lo & ~32'd{tbytes - 1};
      {p}rdata = 0;
      for (lane = 0; lane < {tbytes}; lane = lane + 1)
        {p}rdata[lane*8 +: 8] = mem_{tname}[wbase + lane];
      {p}rtag = {tag_bits}'d0;
      if (top == 2'd1 || top == 2'd3) begin
        for (g = 0; g < {gcount}; g = g + 1) begin
          gran = ({tbytes} <= 16) ? (lo >> 4) : ((wbase + g * 16) >> 4);
          {p}rtag[g*4 +: 4] = tmem_{tname}[gran];
        end
      end
      {p}rid = rid; {p}rresp = 2'd0; {p}rlast = (k == len); {p}rvalid = 1;
      @(posedge clk_main); while (!{p}rready) @(posedge clk_main);
      @(negedge clk_main); {p}rvalid = 0;
    end
    t_reads_{tname} = t_reads_{tname} + 1;
  end
end
'''


def run_widths(cli, work, cache, net_bits, seed):
    cfg = make_widths_cfg(net_bits)
    top = f'nocloom_axi5_mte_w{net_bits}'
    ports = generate_network(cli, work, f'axi5_mte_w{net_bits}', cfg)
    decl, init, conn = sv_decls(ports)
    rng = random.Random(seed)
    models = {f't{w}': TaggedMemoryModel(has_tags=True) for w in WIDTHS}

    driver_blocks = []
    total_ops = 0
    for si, sw in enumerate(WIDTHS):
        sname = f's{sw}'
        sbytes = sw // 8
        gcount = max(1, sbytes // 16)
        tag_bits = gcount * 4
        p = f'nl_i_{sname}_'
        stmts = []
        for ti, tw in enumerate(WIDTHS):
            tname = f't{tw}'
            local_base = si * REGION_STRIDE
            global_base = ti * TARGET_BASE_STEP + local_base
            pair_ops = build_pair_ops(rng, models[tname], local_base, sbytes, si * 3 + ti)
            total_ops += len(pair_ops)
            for op in pair_ops:
                gaddr = ti * TARGET_BASE_STEP + op['addr']
                if op['kind'] == 'W':
                    stmts.append(f'''
    begin
      {p}awaddr = 32'h{gaddr:x}; {p}awlen = 8'd{op['length']}; {p}awsize = 3'd{op['size']};
      {p}awburst = 2'd{op['burst']}; {p}awid = 3'd{op['id']}; {p}awtagop = 2'd{op['tag_op']};
      {p}awcache = 4'b1111; {p}awvalid = 1;
      @(posedge clk_main); while (!{p}awready) @(posedge clk_main);
      @(negedge clk_main); {p}awvalid = 0;''')
                    for k, (wdata, wstrb, wtag, wupd) in enumerate(op['beats']):
                        last = 1 if k == op['length'] else 0
                        stmts.append(f'''
      {p}wdata = {sw}'h{wdata:x}; {p}wstrb = {sbytes}'h{wstrb:x};
      {p}wtag = {tag_bits}'h{wtag:x}; {p}wtagupdate = {gcount}'h{wupd:x};
      {p}wlast = 1'b{last}; {p}wvalid = 1;
      @(posedge clk_main); while (!{p}wready) @(posedge clk_main);
      @(negedge clk_main); {p}wvalid = 0;''')
                    stmts.append(f'''
      if (({op['id']} & 1) == 1) @(negedge clk_main);
      {p}bready = 1;
      @(posedge clk_main); while (!{p}bvalid) @(posedge clk_main);
      check({p}bresp == 2'd{op['exp_bresp']} && {p}bid == 3'd{op['id']} &&
            {p}bcomp == 1'b{op['exp_bcomp']} && {p}btagmatch == 2'd{op['exp_btm']},
            $sformatf("W_{sname}_{tname} a=%h op={op['tag_op']} bresp=%0d bcomp=%0d btm=%0d exp={op['exp_btm']}",
                      32'h{gaddr:x}, {p}bresp, {p}bcomp, {p}btagmatch));
      @(negedge clk_main); {p}bready = 0;
    end''')
                else:
                    stmts.append(f'''
    begin
      {p}araddr = 32'h{gaddr:x}; {p}arlen = 8'd{op['length']}; {p}arsize = 3'd{op['size']};
      {p}arburst = 2'd{op['burst']}; {p}arid = 3'd{op['id']}; {p}artagop = 2'd{op['tag_op']};
      {p}arcache = 4'b1111; {p}arvalid = 1;
      @(posedge clk_main); while (!{p}arready) @(posedge clk_main);
      @(negedge clk_main); {p}arvalid = 0;''')
                    for k, (exp_bytes, exp_tags) in enumerate(op['exp_beats']):
                        last = 1 if k == op['length'] else 0
                        checks = [f'{p}rresp == 2\'d0', f'{p}rid == 3\'d{op["id"]}',
                                  f'{p}rlast == 1\'b{last}']
                        for lane, val in exp_bytes.items():
                            checks.append(f'{p}rdata[{lane * 8} +: 8] == 8\'h{val:02x}')
                        for g, tval in exp_tags.items():
                            checks.append(f'{p}rtag[{g * 4} +: 4] == 4\'h{tval:x}')
                        cond = ' && '.join(checks)
                        stmts.append(f'''
      {p}rready = 1;
      @(posedge clk_main); while (!{p}rvalid) @(posedge clk_main);
      check({cond},
            $sformatf("R_{sname}_{tname} a=%h k={k} op={op['tag_op']} rtag=%h rresp=%0d",
                      32'h{gaddr:x}, {p}rtag, {p}rresp));
      @(negedge clk_main); {p}rready = 0;''')
                    stmts.append('    end')
        driver_blocks.append(f'''
initial begin : drv_{sname}
  wait (reset_n);
  repeat ({si + 2}) @(negedge clk_main);
  {''.join(stmts)}
  done[{si}] = 1'b1;
end''')

    # Final oracle memory & tag checks against Python TaggedMemoryModel.
    final_checks = []
    for tw in WIDTHS:
        tname = f't{tw}'
        m = models[tname]
        for baddr, val in sorted(m.data.items()):
            final_checks.append(f'check(mem_{tname}[{baddr}] == 8\'h{val:02x}, "FINAL_MEM_{tname}");')
        for gran, tval in sorted(m.tags.items()):
            final_checks.append(f'check(tmem_{tname}[{gran}] == 4\'h{tval:x}, "FINAL_TAG_{tname}");')

    target_blocks = [
        gen_tagged_target_sv(f't{w}', w, 6, len(WIDTHS) * REGION_STRIDE, seed + i * 1009)
        for i, w in enumerate(WIDTHS)
    ]

    tb = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl}
{top} dut({conn});
integer errors = 0;
reg [2:0] done = 3'b000;

task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    if (errors <= 30) $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

{''.join(target_blocks)}
{''.join(driver_blocks)}

initial begin
  {init}
  reset_n = 0;
  repeat (6) @(negedge clk_main);
  reset_n = 1;
  wait (done == 3'b111);
  repeat (6) @(negedge clk_main);
  {chr(10).join('  ' + c for c in final_checks)}
  if (errors == 0)
    $display("CHECK_PASS AXI5_MTE_WIDTHS{net_bits} ops={total_ops} w64=%0d w128=%0d w256=%0d",
             t_writes_t64, t_writes_t128, t_writes_t256);
  else
    $display("CHECK_FAIL AXI5_MTE_WIDTHS{net_bits} errors=%0d", errors);
  $finish;
end

initial begin
  #20000000;
  $display("CHECK_FAIL TIMEOUT AXI5_MTE_WIDTHS{net_bits} done=%b", done);
  $finish;
end
endmodule
'''
    (work / 'tb.sv').write_text(tb)
    code = simulate(work, cache)
    log = (work / 'simulation.log').read_text()
    passed = code == 0 and 'CHECK_PASS' in log and 'CHECK_FAIL' not in log
    print(log[-3000:] if not passed else log.splitlines()[0])
    return 0 if passed else 1


# ---------------------------------------------------------------------------
# Mode twopart: two-part B merge, unique_id, pooled IDs, async CDC
# ---------------------------------------------------------------------------

def run_twopart(cli, base_work, cache):
    # Sub-case A: Multi-outstanding interleaved two-part B + unique_id + SLVERR+Pass.
    work_a = base_work / 'interleaved'
    cfg_a = dict(
        schema_version=10, name='axi5_mte_twopart', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[dict(name='cpu', clock_domain='main', protocol='axi5', data_width=128,
                         id_width=3, len_width=8, max_outstanding=4,
                         axi5=dict(mte='standard', unique_id=True))],
        targets=[dict(name='ram', clock_domain='main', protocol='axi5', data_width=128,
                      id_width=6, len_width=8, max_outstanding=4, attributes='amba',
                      axi5=dict(mte='standard', unique_id=True),
                      mappings=[dict(base='0x0', size='0x10000', local_address='0x0')])],
        transport=dict(data_width=32),
        connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))
    ports_a = generate_network(cli, work_a, 'axi5_mte_twopart', cfg_a)
    decl_a, init_a, conn_a = sv_decls(ports_a)
    tb_a = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl_a}
nocloom_axi5_mte_twopart dut({conn_a});
integer errors = 0;
reg [5:0] got_awid [0:3];
reg [1:0] got_awtagop [0:3];
reg       got_awidunq [0:3];
integer   aw_cnt = 0, b_cnt = 0;
reg [3:0] b_seen = 4'b0000;
reg [1:0] b_resp_got [0:3], b_tm_got [0:3];
reg       b_comp_got [0:3], b_unq_got [0:3];

task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

// Target write responder: accepts 4 writes, then returns B responses out of order and split:
//   write 0 (Match): Completion-only (SLVERR!) -> wait -> Match-only (Pass)
//   write 1 (Match): Combined (OKAY + Fail) interleaved BETWEEN write 0's parts!
//   write 2 (Match): Match-only (Fail) -> wait -> Completion-only (OKAY)
//   write 3 (Invalid): Combined (OKAY + None), checking AWIDUNQ==0 on Invalid vs 1 on tagged!
initial begin : target_w
  integer idx;
  nl_t_ram_awready = 0; nl_t_ram_wready = 0; nl_t_ram_bvalid = 0;
  nl_t_ram_bid = 0; nl_t_ram_bresp = 0; nl_t_ram_bcomp = 1; nl_t_ram_btagmatch = 0;
  wait (reset_n);
  for (idx = 0; idx < 4; idx = idx + 1) begin
    nl_t_ram_awready = 1;
    @(posedge clk_main); while (!nl_t_ram_awvalid) @(posedge clk_main);
    got_awid[idx] = nl_t_ram_awid;
    got_awtagop[idx] = nl_t_ram_awtagop;
    got_awidunq[idx] = nl_t_ram_awidunq;
    @(negedge clk_main); nl_t_ram_awready = 0;
    nl_t_ram_wready = 1;
    @(posedge clk_main); while (!nl_t_ram_wvalid) @(posedge clk_main);
    check(nl_t_ram_wlast == 1'b1, "TW_WLAST");
    @(negedge clk_main); nl_t_ram_wready = 0;
    aw_cnt = aw_cnt + 1;
  end
  // Check AWIDUNQ at target: 1 for tagged (0,1,2), 0 for Invalid (3).
  check(got_awidunq[0] == 1'b1 && got_awtagop[0] == 2'd3, "AWIDUNQ_0");
  check(got_awidunq[1] == 1'b1 && got_awtagop[1] == 2'd3, "AWIDUNQ_1");
  check(got_awidunq[2] == 1'b1 && got_awtagop[2] == 2'd3, "AWIDUNQ_2");
  check(got_awidunq[3] == 1'b0 && got_awtagop[3] == 2'd0, "AWIDUNQ_3");

  // 1) Write 0: Completion-only with SLVERR! (Must NOT emit B to initiator yet.)
  nl_t_ram_bid = got_awid[0]; nl_t_ram_bresp = 2'd2; nl_t_ram_bcomp = 1'b1;
  nl_t_ram_btagmatch = 2'd1; nl_t_ram_bvalid = 1;
  @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
  @(negedge clk_main); nl_t_ram_bvalid = 0;
  repeat (6) @(posedge clk_main);
  check(!b_seen[0], "NO_EARLY_B_AFTER_COMP0");
  @(negedge clk_main);  // drive the next B away from the sampling edge

  // 2) Write 1: Combined B (OKAY + Fail) interleaved while write 0 is half-done.
  nl_t_ram_bid = got_awid[1]; nl_t_ram_bresp = 2'd0; nl_t_ram_bcomp = 1'b1;
  nl_t_ram_btagmatch = 2'd2; nl_t_ram_bvalid = 1;
  @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
  @(negedge clk_main); nl_t_ram_bvalid = 0;

  // 3) Write 2: Match-only (Fail) first. (Must NOT emit B to initiator yet.)
  nl_t_ram_bid = got_awid[2]; nl_t_ram_bresp = 2'd0; nl_t_ram_bcomp = 1'b0;
  nl_t_ram_btagmatch = 2'd2; nl_t_ram_bvalid = 1;
  @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
  @(negedge clk_main); nl_t_ram_bvalid = 0;
  repeat (6) @(posedge clk_main);
  check(!b_seen[2], "NO_EARLY_B_AFTER_MATCH2");
  @(negedge clk_main);  // drive the next B away from the sampling edge

  // 4) Write 3 (Invalid): Combined B (OKAY + None) interleaved while 0 and 2 are half-done.
  nl_t_ram_bid = got_awid[3]; nl_t_ram_bresp = 2'd0; nl_t_ram_bcomp = 1'b1;
  nl_t_ram_btagmatch = 2'd0; nl_t_ram_bvalid = 1;
  @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
  @(negedge clk_main); nl_t_ram_bvalid = 0;

  // 5) Write 0: Match-only (Pass) completes write 0 -> SLVERR + Pass!
  nl_t_ram_bid = got_awid[0]; nl_t_ram_bresp = 2'd0; nl_t_ram_bcomp = 1'b0;
  nl_t_ram_btagmatch = 2'd3; nl_t_ram_bvalid = 1;
  @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
  @(negedge clk_main); nl_t_ram_bvalid = 0;

  // 6) Write 2: Completion-only (OKAY) completes write 2 -> OKAY + Fail!
  nl_t_ram_bid = got_awid[2]; nl_t_ram_bresp = 2'd0; nl_t_ram_bcomp = 1'b1;
  nl_t_ram_btagmatch = 2'd1; nl_t_ram_bvalid = 1;
  @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
  @(negedge clk_main); nl_t_ram_bvalid = 0;
end

// Target read responder: checks ARIDUNQ=1 for 64B Fetch and 0 for Invalid.
initial begin : target_r
  integer k;
  reg [5:0] rid; reg [1:0] rtop; reg [7:0] rlen;
  nl_t_ram_arready = 0; nl_t_ram_rvalid = 0; nl_t_ram_rid = 0; nl_t_ram_rdata = 0;
  nl_t_ram_rresp = 0; nl_t_ram_rlast = 0; nl_t_ram_rtag = 0;
  wait (reset_n);
  forever begin
    nl_t_ram_arready = 1;
    @(posedge clk_main); while (!nl_t_ram_arvalid) @(posedge clk_main);
    rid = nl_t_ram_arid; rtop = nl_t_ram_artagop; rlen = nl_t_ram_arlen;
    check(nl_t_ram_aridunq == (rtop != 2'd0), "TARGET_ARIDUNQ");
    @(negedge clk_main); nl_t_ram_arready = 0;
    for (k = 0; k <= rlen; k = k + 1) begin
      nl_t_ram_rid = rid; nl_t_ram_rdata = 128'hCAFE_BABE_1234_5678_9ABC_DEF0_1122_3344 + k;
      nl_t_ram_rtag = (rtop != 2'd0) ? 4'hB : 4'h0;
      nl_t_ram_rresp = 2'd0; nl_t_ram_rlast = (k == rlen); nl_t_ram_rvalid = 1;
      @(posedge clk_main); while (!nl_t_ram_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_ram_rvalid = 0;
    end
  end
end

// Initiator B collector with backpressure.
initial begin : init_b
  wait (reset_n);
  nl_i_cpu_bready = 0;
  forever begin
    @(negedge clk_main);
    nl_i_cpu_bready = 1;
    @(posedge clk_main);
    if (nl_i_cpu_bvalid) begin
      check(!b_seen[nl_i_cpu_bid[1:0]], "DUPLICATE_B");
      b_seen[nl_i_cpu_bid[1:0]] = 1'b1;
      b_resp_got[nl_i_cpu_bid[1:0]] = nl_i_cpu_bresp;
      b_tm_got[nl_i_cpu_bid[1:0]] = nl_i_cpu_btagmatch;
      b_comp_got[nl_i_cpu_bid[1:0]] = nl_i_cpu_bcomp;
      b_unq_got[nl_i_cpu_bid[1:0]] = nl_i_cpu_bidunq;
      b_cnt = b_cnt + 1;
    end
    @(negedge clk_main);
    nl_i_cpu_bready = 0;
  end
end

initial begin
  {init_a}
  reset_n = 0;
  repeat (6) @(negedge clk_main);
  reset_n = 1;
  repeat (2) @(negedge clk_main);

  // Issue 4 writes with distinct IDs 0..3 and alternating AWIDUNQ echo values.
  begin
    integer idx;
    for (idx = 0; idx < 4; idx = idx + 1) begin
      nl_i_cpu_awaddr = 32'h100 * idx; nl_i_cpu_awlen = 8'd0; nl_i_cpu_awsize = 3'd4;
      nl_i_cpu_awburst = 2'd1; nl_i_cpu_awid = idx[2:0]; nl_i_cpu_awcache = 4'b1111;
      nl_i_cpu_awtagop = (idx == 3) ? 2'd0 : 2'd3;
      nl_i_cpu_awidunq = idx[0];
      nl_i_cpu_awvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_awvalid = 0;
      nl_i_cpu_wdata = 128'h11 * (idx + 1); nl_i_cpu_wstrb = 16'hFFFF;
      nl_i_cpu_wtag = 4'hA; nl_i_cpu_wtagupdate = 1'b0; nl_i_cpu_wlast = 1'b1; nl_i_cpu_wvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_wvalid = 0;
    end
  end

  wait (b_cnt == 4);
  repeat (4) @(negedge clk_main);
  check(b_seen == 4'b1111, "ALL_4_B_SEEN");
  // Write 0: Comp(SLVERR) + Match(Pass) -> SLVERR, BCOMP=1, Pass, BIDUNQ=0.
  check(b_resp_got[0] == 2'd2 && b_comp_got[0] == 1'b1 && b_tm_got[0] == 2'd3 && b_unq_got[0] == 1'b0, "B0_SLVERR_TM_OK");
  // Write 1: Combined(OKAY, Fail) -> OKAY, BCOMP=1, Fail, BIDUNQ=1.
  check(b_resp_got[1] == 2'd0 && b_comp_got[1] == 1'b1 && b_tm_got[1] == 2'd2 && b_unq_got[1] == 1'b1, "B1_OKAY_FAIL");
  // Write 2: Match(Fail) + Comp(OKAY) -> OKAY, BCOMP=1, Fail, BIDUNQ=0.
  check(b_resp_got[2] == 2'd0 && b_comp_got[2] == 1'b1 && b_tm_got[2] == 2'd2 && b_unq_got[2] == 1'b0, "B2_MATCH_FIRST_FAIL");
  // Write 3: Invalid -> OKAY, BCOMP=1, None, BIDUNQ=1.
  check(b_resp_got[3] == 2'd0 && b_comp_got[3] == 1'b1 && b_tm_got[3] == 2'd0 && b_unq_got[3] == 1'b1, "B3_INVALID_NONE");

  // Reads checking ARIDUNQ->RIDUNQ echo and target ARIDUNQ drive (64B Fetch vs Invalid).
  begin
    integer r, k, rlen;
    for (r = 0; r < 2; r = r + 1) begin
      rlen = (r == 0) ? 3 : 0;
      nl_i_cpu_araddr = 32'h400 + r * 32'h40; nl_i_cpu_arlen = rlen[7:0]; nl_i_cpu_arsize = 3'd4;
      nl_i_cpu_arburst = 2'd1; nl_i_cpu_arid = r[2:0]; nl_i_cpu_arcache = 4'b1111;
      nl_i_cpu_artagop = (r == 0) ? 2'd3 : 2'd0;
      nl_i_cpu_aridunq = (r == 1) ? 1'b1 : 1'b0; // intentionally opposite of target ARIDUNQ!
      nl_i_cpu_arvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_arvalid = 0;
      for (k = 0; k <= rlen; k = k + 1) begin
        nl_i_cpu_rready = 1;
        @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
        check(nl_i_cpu_ridunq == ((r == 1) ? 1'b1 : 1'b0), "INIT_RIDUNQ_ECHO");
        check(nl_i_cpu_rtag == ((r == 0) ? 4'hB : 4'h0), "INIT_RTAG");
        check(nl_i_cpu_rlast == (k == rlen), "INIT_RLAST");
        @(negedge clk_main); nl_i_cpu_rready = 0;
      end
    end
  end

  if (errors == 0) $display("CHECK_PASS AXI5_MTE_TWOPART_INTERLEAVED");
  else $display("CHECK_FAIL AXI5_MTE_TWOPART_INTERLEAVED errors=%0d", errors);
  $finish;
end
initial begin #2000000; $display("CHECK_FAIL TIMEOUT_TWOPART"); $finish; end
endmodule
'''
    (work_a / 'tb.sv').write_text(tb_a)
    if simulate(work_a, cache) != 0 or 'CHECK_FAIL' in (work_a / 'simulation.log').read_text():
        print((work_a / 'simulation.log').read_text()[-3000:])
        return 1
    print((work_a / 'simulation.log').read_text().splitlines()[0])

    # Sub-case B: id_policy: pooled with 2 initiators and narrow target id_width=2 + two-part B.
    work_b = base_work / 'pooled'
    cfg_b = dict(
        schema_version=10, name='axi5_mte_pooled', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[
            dict(name='s0', clock_domain='main', protocol='axi5', data_width=64, id_width=3,
                 len_width=8, max_outstanding=2, axi5=dict(mte='standard')),
            dict(name='s1', clock_domain='main', protocol='axi5', data_width=64, id_width=3,
                 len_width=8, max_outstanding=2, axi5=dict(mte='standard')),
        ],
        targets=[dict(name='ram', clock_domain='main', protocol='axi5', data_width=64,
                      id_width=2, len_width=8, max_outstanding=4, id_policy='pooled',
                      attributes='amba', axi5=dict(mte='standard'),
                      mappings=[dict(base='0x0', size='0x10000', local_address='0x0')])],
        transport=dict(data_width=32),
        connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))
    ports_b = generate_network(cli, work_b, 'axi5_mte_pooled', cfg_b)
    decl_b, init_b, conn_b = sv_decls(ports_b)
    tb_b = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl_b}
nocloom_axi5_mte_pooled dut({conn_b});
integer errors = 0;
reg [1:0] done = 2'b00;
task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask
{gen_tagged_target_sv('ram', 64, 2, 0x2000, 1337, two_part_rotate=True)}
'''
    for si, sname in enumerate(('s0', 's1')):
        p = f'nl_i_{sname}_'
        base = si * 0x1000
        tb_b += f'''
initial begin : drv_{sname}
  integer k;
  wait (reset_n); repeat ({si + 2}) @(negedge clk_main);
  // Update 64B line with tag 4'h{5 + si}, then 3 Match writes hitting all 3 B shapes.
  {p}awaddr = 32'h{base:x}; {p}awlen = 8'd7; {p}awsize = 3'd3; {p}awburst = 2'd1;
  {p}awid = 3'd{si}; {p}awcache = 4'b1111; {p}awtagop = 2'd2; {p}awvalid = 1;
  @(posedge clk_main); while (!{p}awready) @(posedge clk_main);
  @(negedge clk_main); {p}awvalid = 0;
  for (k = 0; k < 8; k = k + 1) begin
    {p}wdata = 64'h1122334455667700 + k + {si * 16}; {p}wstrb = 8'hFF;
    {p}wtag = 4'h{5 + si}; {p}wtagupdate = 1'b1; {p}wlast = (k == 7); {p}wvalid = 1;
    @(posedge clk_main); while (!{p}wready) @(posedge clk_main);
    @(negedge clk_main); {p}wvalid = 0;
  end
  {p}bready = 1; @(posedge clk_main); while (!{p}bvalid) @(posedge clk_main);
  check({p}bresp == 2'd0 && {p}bcomp == 1'b1 && {p}btagmatch == 2'd0, "POOLED_UPD_{sname}");
  @(negedge clk_main); {p}bready = 0;

  for (k = 0; k < 3; k = k + 1) begin
    {p}awaddr = 32'h{base:x}; {p}awlen = 8'd0; {p}awsize = 3'd3; {p}awburst = 2'd1;
    {p}awid = k[2:0]; {p}awcache = 4'b1111; {p}awtagop = 2'd3; {p}awvalid = 1;
    @(posedge clk_main); while (!{p}awready) @(posedge clk_main);
    @(negedge clk_main); {p}awvalid = 0;
    {p}wdata = 64'hA0B0C0D0E0F00000 + k; {p}wstrb = 8'hFF;
    {p}wtag = (k == 1) ? 4'hF : 4'h{5 + si}; {p}wtagupdate = 1'b0; {p}wlast = 1'b1; {p}wvalid = 1;
    @(posedge clk_main); while (!{p}wready) @(posedge clk_main);
    @(negedge clk_main); {p}wvalid = 0;
    {p}bready = 1; @(posedge clk_main); while (!{p}bvalid) @(posedge clk_main);
    check({p}bresp == 2'd0 && {p}bcomp == 1'b1 &&
          {p}btagmatch == ((k == 1) ? 2'd2 : 2'd3), "POOLED_MATCH_{sname}");
    @(negedge clk_main); {p}bready = 0;
  end

  {p}araddr = 32'h{base:x}; {p}arlen = 8'd7; {p}arsize = 3'd3; {p}arburst = 2'd1;
  {p}arid = 3'd{si}; {p}arcache = 4'b1111; {p}artagop = 2'd3; {p}arvalid = 1;
  @(posedge clk_main); while (!{p}arready) @(posedge clk_main);
  @(negedge clk_main); {p}arvalid = 0;
  for (k = 0; k < 8; k = k + 1) begin
    {p}rready = 1; @(posedge clk_main); while (!{p}rvalid) @(posedge clk_main);
    check({p}rresp == 2'd0 && {p}rtag == 4'h{5 + si} && {p}rlast == (k == 7), "POOLED_FETCH_{sname}");
    @(negedge clk_main); {p}rready = 0;
  end
  done[{si}] = 1'b1;
end
'''
    tb_b += f'''
initial begin
  {init_b}
  reset_n = 0; repeat (6) @(negedge clk_main); reset_n = 1;
  wait (done == 2'b11);
  repeat (4) @(negedge clk_main);
  if (errors == 0) $display("CHECK_PASS AXI5_MTE_POOLED writes=%0d", t_writes_ram);
  else $display("CHECK_FAIL AXI5_MTE_POOLED errors=%0d", errors);
  $finish;
end
initial begin #4000000; $display("CHECK_FAIL TIMEOUT_POOLED done=%b", done); $finish; end
endmodule
'''
    (work_b / 'tb.sv').write_text(tb_b)
    if simulate(work_b, cache) != 0 or 'CHECK_FAIL' in (work_b / 'simulation.log').read_text():
        print((work_b / 'simulation.log').read_text()[-3000:])
        return 1
    print((work_b / 'simulation.log').read_text().splitlines()[0])

    # Sub-case C: Async CDC (clk_fast 5ns / clk_slow 7ns) with width conversion (128->64, 64->256).
    work_c = base_work / 'cdc'
    cfg_c = dict(
        schema_version=10, name='axi5_mte_cdc', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='fast', clock_port='clk_fast', reset_port='reset_n'),
                       dict(name='slow', clock_port='clk_slow', reset_port='reset_n')],
        initiators=[
            dict(name='s128', clock_domain='fast', protocol='axi5', data_width=128, id_width=2,
                 len_width=8, max_outstanding=2, axi5=dict(mte='standard')),
            dict(name='s64', clock_domain='fast', protocol='axi5', data_width=64, id_width=2,
                 len_width=8, max_outstanding=2, axi5=dict(mte='standard')),
        ],
        targets=[
            dict(name='t64', clock_domain='slow', protocol='axi5', data_width=64, id_width=5,
                 len_width=8, max_outstanding=2, attributes='amba', axi5=dict(mte='standard'),
                 mappings=[dict(base='0x0', size='0x10000', local_address='0x0')]),
            dict(name='t256', clock_domain='slow', protocol='axi5', data_width=256, id_width=5,
                 len_width=8, max_outstanding=2, attributes='amba', axi5=dict(mte='standard'),
                 mappings=[dict(base='0x10000', size='0x10000', local_address='0x0')]),
        ],
        transport=dict(data_width=32),
        connectivity=dict(s128=['t64'], s64=['t256']),
        topology=dict(
            request=dict(nodes=[dict(name='r0', clock_domain='fast'),
                                dict(name='r1', clock_domain='slow')],
                         links=[{'from': 'r0', 'to': 'r1'}],
                         entries=[dict(endpoint='s128', node='r0'), dict(endpoint='s64', node='r0')],
                         exits=[dict(endpoint='t64', node='r1'), dict(endpoint='t256', node='r1')]),
            response=dict(nodes=[dict(name='r0', clock_domain='fast'),
                                 dict(name='r1', clock_domain='slow')],
                          links=[{'from': 'r1', 'to': 'r0'}],
                          entries=[dict(endpoint='t64', node='r1'), dict(endpoint='t256', node='r1')],
                          exits=[dict(endpoint='s128', node='r0'), dict(endpoint='s64', node='r0')])),
        output=dict(backend='verilog', language='verilog_2001'))
    ports_c = generate_network(cli, work_c, 'axi5_mte_cdc', cfg_c)
    decl_c, init_c, conn_c = sv_decls(ports_c, clocks=('clk_fast', 'clk_slow'))
    t64_sv = gen_tagged_target_sv('t64', 64, 5, 0x1000, 2021).replace('clk_main', 'clk_slow')
    t256_sv = gen_tagged_target_sv('t256', 256, 5, 0x1000, 2029).replace('clk_main', 'clk_slow')
    tb_c = f'''`timescale 1ns/1ps
module tb;
reg clk_fast = 0, clk_slow = 0;
always #5 clk_fast = ~clk_fast;
always #7 clk_slow = ~clk_slow;
{decl_c}
nocloom_axi5_mte_cdc dut({conn_c});
integer errors = 0;
reg [1:0] done = 2'b00;
task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask
{t64_sv}
{t256_sv}

initial begin : drv_s128
  integer k;
  wait (reset_n); repeat (3) @(negedge clk_fast);
  // 4-beat 128b Update (64B) to 64b target across CDC.
  nl_i_s128_awaddr = 32'h0; nl_i_s128_awlen = 8'd3; nl_i_s128_awsize = 3'd4;
  nl_i_s128_awburst = 2'd1; nl_i_s128_awid = 2'd0; nl_i_s128_awcache = 4'b1111;
  nl_i_s128_awtagop = 2'd2; nl_i_s128_awvalid = 1;
  @(posedge clk_fast); while (!nl_i_s128_awready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s128_awvalid = 0;
  for (k = 0; k < 4; k = k + 1) begin
    nl_i_s128_wdata = {{32'hD0 + k, 32'hC0 + k, 32'hB0 + k, 32'hA0 + k}};
    nl_i_s128_wstrb = 16'hFFFF; nl_i_s128_wtag = 4'd3 + k[3:0]; nl_i_s128_wtagupdate = 1'b1;
    nl_i_s128_wlast = (k == 3); nl_i_s128_wvalid = 1;
    @(posedge clk_fast); while (!nl_i_s128_wready) @(posedge clk_fast);
    @(negedge clk_fast); nl_i_s128_wvalid = 0;
  end
  nl_i_s128_bready = 1; @(posedge clk_fast); while (!nl_i_s128_bvalid) @(posedge clk_fast);
  check(nl_i_s128_bresp == 0 && nl_i_s128_bcomp == 1 && nl_i_s128_btagmatch == 0, "CDC_128_UPD");
  @(negedge clk_fast); nl_i_s128_bready = 0;

  // Match Pass + Match Fail + Fetch across CDC.
  for (k = 0; k < 2; k = k + 1) begin
    nl_i_s128_awaddr = 32'h10; nl_i_s128_awlen = 8'd0; nl_i_s128_awsize = 3'd4;
    nl_i_s128_awburst = 2'd1; nl_i_s128_awid = k[1:0]; nl_i_s128_awcache = 4'b1111;
    nl_i_s128_awtagop = 2'd3; nl_i_s128_awvalid = 1;
    @(posedge clk_fast); while (!nl_i_s128_awready) @(posedge clk_fast);
    @(negedge clk_fast); nl_i_s128_awvalid = 0;
    nl_i_s128_wdata = 128'hFACE_0000_0000_0000 + k; nl_i_s128_wstrb = 16'hFFFF;
    nl_i_s128_wtag = (k == 0) ? 4'd4 : 4'd9; nl_i_s128_wtagupdate = 1'b0;
    nl_i_s128_wlast = 1'b1; nl_i_s128_wvalid = 1;
    @(posedge clk_fast); while (!nl_i_s128_wready) @(posedge clk_fast);
    @(negedge clk_fast); nl_i_s128_wvalid = 0;
    nl_i_s128_bready = 1; @(posedge clk_fast); while (!nl_i_s128_bvalid) @(posedge clk_fast);
    check(nl_i_s128_bresp == 0 && nl_i_s128_bcomp == 1 &&
          nl_i_s128_btagmatch == ((k == 0) ? 2'd3 : 2'd2), "CDC_128_MATCH");
    @(negedge clk_fast); nl_i_s128_bready = 0;
  end

  nl_i_s128_araddr = 32'h0; nl_i_s128_arlen = 8'd3; nl_i_s128_arsize = 3'd4;
  nl_i_s128_arburst = 2'd1; nl_i_s128_arid = 2'd2; nl_i_s128_arcache = 4'b1111;
  nl_i_s128_artagop = 2'd1; nl_i_s128_arvalid = 1;
  @(posedge clk_fast); while (!nl_i_s128_arready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s128_arvalid = 0;
  for (k = 0; k < 4; k = k + 1) begin
    nl_i_s128_rready = 1; @(posedge clk_fast); while (!nl_i_s128_rvalid) @(posedge clk_fast);
    check(nl_i_s128_rresp == 0 && nl_i_s128_rtag == (4'd3 + k[3:0]), "CDC_128_RTAG");
    @(negedge clk_fast); nl_i_s128_rready = 0;
  end
  done[0] = 1'b1;
end

initial begin : drv_s64
  integer k;
  wait (reset_n); repeat (4) @(negedge clk_fast);
  // 8-beat 64b Update (64B = 4 granules) to 256b target across CDC, then 64B Regular Fetch.
  nl_i_s64_awaddr = 32'h10000; nl_i_s64_awlen = 8'd7; nl_i_s64_awsize = 3'd3;
  nl_i_s64_awburst = 2'd1; nl_i_s64_awid = 2'd1; nl_i_s64_awcache = 4'b1111;
  nl_i_s64_awtagop = 2'd2; nl_i_s64_awvalid = 1;
  @(posedge clk_fast); while (!nl_i_s64_awready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s64_awvalid = 0;
  for (k = 0; k < 8; k = k + 1) begin
    nl_i_s64_wdata = 64'h5500_0000_0000_0000 + k; nl_i_s64_wstrb = 8'hFF;
    nl_i_s64_wtag = (k < 2) ? 4'hA : (k < 4) ? 4'hE : (k < 6) ? 4'h3 : 4'hC;
    nl_i_s64_wtagupdate = 1'b1; nl_i_s64_wlast = (k == 7); nl_i_s64_wvalid = 1;
    @(posedge clk_fast); while (!nl_i_s64_wready) @(posedge clk_fast);
    @(negedge clk_fast); nl_i_s64_wvalid = 0;
  end
  nl_i_s64_bready = 1; @(posedge clk_fast); while (!nl_i_s64_bvalid) @(posedge clk_fast);
  check(nl_i_s64_bresp == 0 && nl_i_s64_bcomp == 1 && nl_i_s64_btagmatch == 0, "CDC_64_UPD");
  @(negedge clk_fast); nl_i_s64_bready = 0;

  nl_i_s64_araddr = 32'h10000; nl_i_s64_arlen = 8'd7; nl_i_s64_arsize = 3'd3;
  nl_i_s64_arburst = 2'd1; nl_i_s64_arid = 2'd1; nl_i_s64_arcache = 4'b1111;
  nl_i_s64_artagop = 2'd3; nl_i_s64_arvalid = 1;
  @(posedge clk_fast); while (!nl_i_s64_arready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s64_arvalid = 0;
  for (k = 0; k < 8; k = k + 1) begin
    nl_i_s64_rready = 1; @(posedge clk_fast); while (!nl_i_s64_rvalid) @(posedge clk_fast);
    check(nl_i_s64_rresp == 0 &&
          nl_i_s64_rtag == ((k < 2) ? 4'hA : (k < 4) ? 4'hE : (k < 6) ? 4'h3 : 4'hC),
          "CDC_64_RTAG");
    @(negedge clk_fast); nl_i_s64_rready = 0;
  end
  done[1] = 1'b1;
end

initial begin
  {init_c}
  reset_n = 0; repeat (8) @(negedge clk_slow); reset_n = 1;
  wait (done == 2'b11);
  repeat (6) @(negedge clk_slow);
  if (errors == 0) $display("CHECK_PASS AXI5_MTE_CDC");
  else $display("CHECK_FAIL AXI5_MTE_CDC errors=%0d", errors);
  $finish;
end
initial begin #4000000; $display("CHECK_FAIL TIMEOUT_CDC done=%b", done); $finish; end
endmodule
'''
    (work_c / 'tb.sv').write_text(tb_c)
    if simulate(work_c, cache) != 0 or 'CHECK_FAIL' in (work_c / 'simulation.log').read_text():
        print((work_c / 'simulation.log').read_text()[-3000:])
        return 1
    print((work_c / 'simulation.log').read_text().splitlines()[0])
    return 0

# ---------------------------------------------------------------------------
# Mode stress: single-context R/W target & concurrent multi-pending B stress
# ---------------------------------------------------------------------------

def stress_target_sv(tw, tid, unique, clk, pending=16, seed=11):
    p = 'nl_t_ram_'
    tb = tw // 8
    gc = max(1, tb // 16)
    return f'''
reg [{tid - 1}:0] pend_id [0:{pending - 1}];
reg [1:0] pend_resp [0:{pending - 1}];
reg       pend_ok [0:{pending - 1}];
reg       pend_match [0:{pending - 1}];
reg [1:0] pend_shape [0:{pending - 1}];
reg [1:0] pend_sent [0:{pending - 1}];
reg       pend_valid [0:{pending - 1}];
integer   t_writes = 0, t_parts = 0, max_pend = 0;
integer   saw_mf_fail = 0, saw_mf_ok = 0, saw_cf_err = 0;
initial begin : tinit
  integer i;
  for (i = 0; i < {pending}; i = i + 1) pend_valid[i] = 0;
end
initial begin : t_aw
  integer k, slot, lfsr, n;
  reg [{tid - 1}:0] id; reg [1:0] top; reg [7:0] len; reg unq;
  lfsr = {seed};
  {p}awready = 0; {p}wready = 0;
  wait (reset_n);
  forever begin
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    repeat (lfsr % 3) @(negedge {clk});
    {p}awready = 1;
    @(posedge {clk}); while (!{p}awvalid) @(posedge {clk});
    id = {p}awid; top = {p}awtagop; len = {p}awlen;
    {'unq = ' + p + 'awidunq;' if unique else 'unq = (top != 0);'}
    @(negedge {clk}); {p}awready = 0;
    check(unq == (top != 2'd0), "T_AWIDUNQ");
    for (k = 0; k <= len; k = k + 1) begin
      lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
      if (lfsr & 1) @(negedge {clk});
      {p}wready = 1;
      @(posedge {clk}); while (!{p}wvalid) @(posedge {clk});
      if (k == 0) begin
        slot = -1;
        for (n = 0; n < {pending}; n = n + 1) if (!pend_valid[n] && slot < 0) slot = n;
        for (n = 0; n < {pending}; n = n + 1)
          if (pend_valid[n] && pend_id[n] == id) check(0, "T_DUP_ID_IN_FLIGHT");
        pend_id[slot] = id;
        pend_resp[slot] = {p}wdata[1:0];
        pend_ok[slot] = {p}wdata[2];
        pend_shape[slot] = {p}wdata[4:3];
        pend_match[slot] = (top == 2'd3);
        pend_sent[slot] = 0;
      end
      @(negedge {clk}); {p}wready = 0;
    end
    pend_valid[slot] = 1;
    t_writes = t_writes + 1;
  end
end
initial begin : t_b
  integer lfsr, n, pick, cnt, start;
  lfsr = {seed + 101};
  {p}bvalid = 0; {p}bid = 0; {p}bresp = 0; {p}bcomp = 1; {p}btagmatch = 0;
  wait (reset_n);
  forever begin
    @(negedge {clk});
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    cnt = 0;
    for (n = 0; n < {pending}; n = n + 1) if (pend_valid[n]) cnt = cnt + 1;
    if (cnt > max_pend) max_pend = cnt;
    if (cnt > 0 && ((lfsr >> 4) % 8 == 0 || cnt >= 5)) begin
      start = (lfsr >> 8) % {pending};
      pick = -1;
      for (n = 0; n < {pending}; n = n + 1)
        if (pick < 0 && pend_valid[(start + n) % {pending}]) pick = (start + n) % {pending};
      {p}bid = pend_id[pick];
      if (!pend_match[pick]) begin
        {p}bresp = pend_resp[pick]; {p}bcomp = 1; {p}btagmatch = 0; pend_sent[pick] = 3;
      end else if (pend_shape[pick] == 0) begin
        {p}bresp = pend_resp[pick]; {p}bcomp = 1; {p}btagmatch = pend_ok[pick] ? 3 : 2;
        pend_sent[pick] = 3;
      end else if ((pend_shape[pick] == 1 && pend_sent[pick] == 0) ||
                   (pend_shape[pick] != 1 && pend_sent[pick] == 2)) begin
        {p}bresp = pend_resp[pick]; {p}bcomp = 1; {p}btagmatch = 1;
        if (pend_sent[pick] == 0 && pend_resp[pick] == 2) saw_cf_err = saw_cf_err + 1;
        pend_sent[pick] = pend_sent[pick] | 1;
      end else begin
        {p}bresp = 2'd0; {p}bcomp = 0; {p}btagmatch = pend_ok[pick] ? 3 : 2;
        if (pend_sent[pick] == 0) begin
          if (pend_ok[pick]) saw_mf_ok = saw_mf_ok + 1;
          else saw_mf_fail = saw_mf_fail + 1;
        end
        pend_sent[pick] = pend_sent[pick] | 2;
      end
      {p}bvalid = 1;
      @(posedge {clk}); while (!{p}bready) @(posedge {clk});
      t_parts = t_parts + 1;
      if (pend_sent[pick] == 3) pend_valid[pick] = 0;
      @(negedge {clk}); {p}bvalid = 0;
    end
  end
end
initial begin : t_r
  integer k, lfsr;
  reg [{tid - 1}:0] id; reg [1:0] top; reg [7:0] len; reg [31:0] a;
  lfsr = {seed + 7};
  {p}arready = 0; {p}rvalid = 0; {p}rlast = 0; {p}rdata = 0; {p}rresp = 0; {p}rtag = 0;
  wait (reset_n);
  forever begin
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    repeat (lfsr % 3) @(negedge {clk});
    {p}arready = 1;
    @(posedge {clk}); while (!{p}arvalid) @(posedge {clk});
    id = {p}arid; top = {p}artagop; len = {p}arlen; a = {p}araddr;
    @(negedge {clk}); {p}arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
      if (lfsr & 2) @(negedge {clk});
      {p}rid = id; {p}rresp = 0; {p}rlast = (k == len);
      {p}rdata = {{{tb // 4}{{a}}}};
      {p}rtag = (top != 0) ? {{{gc}{{a[7:4] ^ 4'h9}}}} : 0;
      {p}rvalid = 1;
      @(posedge {clk}); while (!{p}rready) @(posedge {clk});
      @(negedge {clk}); {p}rvalid = 0;
    end
  end
end
'''


def stress_initiator_sv(name, sw, ids, count, seed, clk, unique, idx):
    p = f'nl_i_{name}_'
    sb = sw // 8
    gc = max(1, sb // 16)
    size = {8: 3, 16: 4, 32: 5}[sb]
    beats_line = 64 // sb
    return f'''
reg busy_{name} [0:{ids - 1}];
reg [1:0] exp_resp_{name} [0:{ids - 1}];
reg [1:0] exp_tm_{name} [0:{ids - 1}];
integer issued_{name} = 0, got_{name} = 0, reads_{name} = 0;
reg wdone_{name} = 0, rdone_{name} = 0;
initial begin : wdrv_{name}
  integer i, lfsr, id, k, len, shape, resp, ok_flag, op;
  reg [{sw - 1}:0] wd;
  for (i = 0; i < {ids}; i = i + 1) busy_{name}[i] = 0;
  lfsr = {seed};
  {p}awvalid = 0; {p}wvalid = 0;
  wait (reset_n); repeat (4 + {idx}) @(negedge {clk});
  for (i = 0; i < {count}; i = i + 1) begin
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    id = (lfsr >> 3) % {ids};
    while (busy_{name}[id]) begin
      @(negedge {clk}); id = (id + 1) % {ids};
    end
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    // Guarantee all three Match B shapes (combined, Comp-first SLVERR, Match-first Fail/Pass)
    // run early, then mix randomized ops/shapes/responses.
    if (i < 6) begin
      op = 3;
      shape = i % 3;
      resp = (i == 1 || i == 4) ? 2 : 0;
      ok_flag = (i == 2 || i == 5) ? 0 : 1;
      len = 0;
    end else begin
      op = (lfsr >> 5) % 4;
      if (op != 3 && ((lfsr >> 9) & 1)) op = 3;
      shape = (lfsr >> 11) % 3;
      resp = ((lfsr >> 14) & 1) ? 2 : 0;
      ok_flag = (lfsr >> 15) & 1;
      len = ((lfsr >> 17) & 1) ? {beats_line - 1} : 0;
    end
    busy_{name}[id] = 1;
    exp_resp_{name}[id] = resp;
    exp_tm_{name}[id] = (op == 3) ? (ok_flag ? 3 : 2) : 0;
    {p}awaddr = 32'h{idx * 0x1000:x} + ((lfsr >> 20) % 16) * 64; {p}awlen = len;
    {p}awsize = 3'd{size}; {p}awburst = 2'd1; {p}awid = id; {p}awtagop = op;
    {p}awcache = 4'b1111; {'' if not unique else p + 'awidunq = 1;'}
    {p}awvalid = 1;
    @(posedge {clk}); while (!{p}awready) @(posedge {clk});
    @(negedge {clk}); {p}awvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      wd = 0; wd[1:0] = resp; wd[2] = ok_flag; wd[4:3] = shape; wd[15:8] = i;
      {p}wdata = wd; {p}wstrb = {{{sb}{{1'b1}}}}; {p}wtag = 0;
      {p}wtagupdate = (op == 2) ? {{{gc}{{1'b1}}}} : 0; {p}wlast = (k == len); {p}wvalid = 1;
      @(posedge {clk}); while (!{p}wready) @(posedge {clk});
      @(negedge {clk}); {p}wvalid = 0;
    end
    issued_{name} = issued_{name} + 1;
  end
  wdone_{name} = 1;
end
initial begin : bcol_{name}
  integer lfsr;
  lfsr = {seed + 3};
  {p}bready = 0;
  wait (reset_n);
  forever begin
    @(negedge {clk});
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    {p}bready = ((lfsr >> 6) % 3) != 0;
    @(posedge {clk});
    if ({p}bvalid && {p}bready) begin
      check(busy_{name}[{p}bid], $sformatf("{name}_B_WITHOUT_WRITE id=%0d", {p}bid));
      check({p}bcomp == 1'b1, "{name}_BCOMP");
      check({p}bresp == exp_resp_{name}[{p}bid] && {p}btagmatch == exp_tm_{name}[{p}bid],
            $sformatf("{name}_B id=%0d resp=%0d/%0d tm=%0d/%0d", {p}bid,
                      {p}bresp, exp_resp_{name}[{p}bid], {p}btagmatch, exp_tm_{name}[{p}bid]));
      busy_{name}[{p}bid] = 0;
      got_{name} = got_{name} + 1;
    end
  end
end
initial begin : rdrv_{name}
  integer i, k, lfsr, len, top;
  reg [31:0] a;
  lfsr = {seed + 5};
  {p}arvalid = 0; {p}rready = 0;
  wait (reset_n); repeat (7) @(negedge {clk});
  for (i = 0; i < {count // 2}; i = i + 1) begin
    lfsr = ((lfsr * 1103515245) + 12345) & 32'h7fffffff;
    len = ((lfsr >> 3) & 1) ? {beats_line - 1} : 0;
    top = (len == {beats_line - 1} && ((lfsr >> 4) % 3 == 2)) ? 3 : (((lfsr >> 4) & 1) ? 1 : 0);
    a = 32'h{0x8000 + idx * 0x1000:x} + ((lfsr >> 8) % 16) * 64;
    {p}araddr = a; {p}arlen = len; {p}arsize = 3'd{size}; {p}arburst = 2'd1;
    {p}arid = (lfsr >> 12) % {ids}; {p}artagop = top; {p}arcache = 4'b1111; {p}arvalid = 1;
    @(posedge {clk}); while (!{p}arready) @(posedge {clk});
    @(negedge {clk}); {p}arvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      {p}rready = 1;
      @(posedge {clk}); while (!{p}rvalid) @(posedge {clk});
      check({p}rresp == 0 && {p}rlast == (k == len), "{name}_R");
      check({p}rtag == (top ? {{{gc}{{a[7:4] ^ 4'h9}}}} : 0), $sformatf("{name}_RTAG %h", {p}rtag));
      @(negedge {clk}); {p}rready = 0;
    end
    reads_{name} = reads_{name} + 1;
  end
  rdone_{name} = 1;
end
'''


def run_stress(cli, base_work, cache):
    def make_cfg(name, inits, target, extra=None, domains=('main',)):
        cfg = dict(
            schema_version=10, name=name, address_width=32, clock_gating=False,
            reset_ports=[dict(name='reset_n')],
            clock_domains=[dict(name=d, clock_port=f'clk_{d}', reset_port='reset_n')
                           for d in domains],
            initiators=inits, targets=[target], transport=dict(data_width=32),
            connectivity='all', output=dict(backend='verilog', language='verilog_2001'))
        if extra:
            cfg.update(extra)
        return cfg

    def ini(name, w, ids, mo, dom='main', unique=False):
        a = dict(mte='standard')
        if unique:
            a['unique_id'] = True
        return dict(name=name, clock_domain=dom, protocol='axi5', data_width=w,
                    id_width=(ids - 1).bit_length(), len_width=8, max_outstanding=mo, axi5=a)

    def tgt(w, idw, mo, dom='main', unique=False, **kw):
        a = dict(mte='standard')
        if unique:
            a['unique_id'] = True
        t = dict(name='ram', clock_domain=dom, protocol='axi5', data_width=w, id_width=idw,
                 len_width=8, max_outstanding=mo, attributes='amba', axi5=a,
                 mappings=[dict(base='0x0', size='0x10000', local_address='0x0')])
        t.update(kw)
        return t

    def run_case(label, cfg, inits, tw, tid, unique, tclk, iclk, count, min_pend):
        work = base_work / label
        ports = generate_network(cli, work, cfg['name'], cfg)
        clocks = tuple(sorted({tclk, iclk}))
        decl, init, conn = sv_decls(ports, clocks)
        blocks = ''.join(stress_initiator_sv(n, w, ids, count, 1000 + 17 * i, iclk, unique, i)
                         for i, (n, w, ids) in enumerate(inits))
        done = ' && '.join(f'wdone_{n} && rdone_{n} && got_{n} == issued_{n}' for n, _, _ in inits)
        clk_decl = ''.join(f'reg {c} = 0;\nalways #{5 if c == iclk else 7} {c} = ~{c};\n'
                           for c in clocks)
        tb = f'''`timescale 1ns/1ps
module tb;
{clk_decl}
{decl}
nocloom_{cfg['name']} dut({conn});
integer errors = 0;
task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; if (errors <= 20) $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask
{stress_target_sv(tw, tid, unique, tclk)}
{blocks}
initial begin
  {init}
  reset_n = 0; repeat (8) @(negedge {iclk}); reset_n = 1;
  wait ({done});
  repeat (16) @(negedge {iclk});
  check(max_pend >= {min_pend}, $sformatf("MIN_PEND %0d < {min_pend}", max_pend));
  check(saw_mf_fail > 0 && saw_mf_ok > 0 && saw_cf_err > 0,
        $sformatf("SHAPES mf_fail=%0d mf_ok=%0d cf_err=%0d", saw_mf_fail, saw_mf_ok, saw_cf_err));
  if (errors == 0)
    $display("CHECK_PASS AXI5_MTE_STRESS_{label} writes=%0d parts=%0d max_pend=%0d",
             t_writes, t_parts, max_pend);
  else
    $display("CHECK_FAIL AXI5_MTE_STRESS_{label} errors=%0d", errors);
  $finish;
end
initial begin #3000000; $display("CHECK_FAIL TIMEOUT_STRESS_{label} w=%0d p=%0d", t_writes, t_parts); $finish; end
endmodule
'''
        (work / 'tb.sv').write_text(tb)
        if simulate(work, cache) != 0 or 'CHECK_FAIL' in (work / 'simulation.log').read_text():
            print((work / 'simulation.log').read_text()[-3000:])
            return 1
        print((work / 'simulation.log').read_text().splitlines()[0])
        return 0

    cases = [
        # Single-context read-write target (a Match-first Fail must not be stored as Pass).
        ('single_rw',
         make_cfg('axi5_mte_s_single', [ini('cpu', 128, 4, 4)], tgt(128, 6, 1)),
         [('cpu', 128, 4)], 128, 6, False, 'clk_main', 'clk_main', 32, 1),
        # Multi-pending shared path with unique_id and interleaved out-of-order two-part B.
        ('multi_pend',
         make_cfg('axi5_mte_s_multi', [ini('cpu', 128, 8, 8, unique=True)],
                  tgt(128, 6, 8, unique=True)),
         [('cpu', 128, 8)], 128, 6, True, 'clk_main', 'clk_main', 48, 4),
        # Pooled target IDs with 2 initiators and concurrent multi-pending two-part B.
        ('pooled_pend',
         make_cfg('axi5_mte_s_pooled', [ini('s0', 64, 4, 4), ini('s1', 64, 4, 4)],
                  tgt(64, 3, 8, id_policy='pooled')),
         [('s0', 64, 4), ('s1', 64, 4)], 64, 3, False, 'clk_main', 'clk_main', 32, 3),
        # Separate read and write paths with concurrent multi-pending two-part B.
        ('sep_pend',
         make_cfg('axi5_mte_s_sep', [ini('cpu', 128, 8, 8)], tgt(128, 6, 8),
                  extra=dict(read_write='separate')),
         [('cpu', 128, 8)], 128, 6, False, 'clk_main', 'clk_main', 48, 4),
        # Async CDC + 16-byte link words + mixed-width initiators (64b + 256b -> 128b target).
        ('cdc_wide',
         make_cfg('axi5_mte_s_cdc',
                  [ini('s0', 64, 4, 4, dom='fast'), ini('s1', 256, 4, 4, dom='fast')],
                  tgt(128, 6, 8, dom='slow'), domains=('fast', 'slow'),
                  extra=dict(topology=dict(
                      request=dict(
                          nodes=[dict(name='r0', clock_domain='fast'),
                                 dict(name='r1', clock_domain='slow')],
                          links=[{'from': 'r0', 'to': 'r1', 'transport_word_bytes': 16}],
                          entries=[dict(endpoint='s0', node='r0'), dict(endpoint='s1', node='r0')],
                          exits=[dict(endpoint='ram', node='r1')]),
                      response=dict(
                          nodes=[dict(name='r0', clock_domain='fast'),
                                 dict(name='r1', clock_domain='slow')],
                          links=[{'from': 'r1', 'to': 'r0', 'transport_word_bytes': 16}],
                          entries=[dict(endpoint='ram', node='r1')],
                          exits=[dict(endpoint='s0', node='r0'), dict(endpoint='s1', node='r0')])))),
         [('s0', 64, 4), ('s1', 256, 4)], 128, 6, False, 'clk_slow', 'clk_fast', 32, 3),
    ]
    for args in cases:
        if run_case(*args):
            return 1
    return 0


# ---------------------------------------------------------------------------
# Mode nontag_err: targets without tags, decode miss, local SLVERR, timeout
# ---------------------------------------------------------------------------

def run_nontag_err(cli, base_work, cache):
    # Sub-case A: Targets without tags (AXI5 mte:none + split, AXI4, APB4) + decode miss.
    work_a = base_work / 'nontag'
    cfg_a = dict(
        schema_version=10, name='axi5_mte_nontag', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[dict(name='cpu', clock_domain='main', protocol='axi5', data_width=128,
                         id_width=3, len_width=8, max_outstanding=2, axi5=dict(mte='standard'))],
        targets=[
            dict(name='plain5', clock_domain='main', protocol='axi5', data_width=64, id_width=5,
                 len_width=8, attributes='amba', axi5=dict(mte='none'),
                 mappings=[dict(base='0x0', size='0x1000', local_address='0x0')]),
            dict(name='axi4t', clock_domain='main', protocol='axi4', data_width=32, id_width=5,
                 len_width=8, attributes='amba',
                 mappings=[dict(base='0x1000', size='0x1000', local_address='0x0')]),
            dict(name='apbt', clock_domain='main', protocol='apb4', data_width=32,
                 attributes='amba',
                 mappings=[dict(base='0x2000', size='0x1000', local_address='0x0')]),
        ],
        transport=dict(data_width=32,
                       packet_limits=[dict(source='cpu', target='plain5', max_bytes=32)]),
        connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))
    ports_a = generate_network(cli, work_a, 'axi5_mte_nontag', cfg_a)
    decl_a, init_a, conn_a = sv_decls(ports_a)
    tb_a = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl_a}
nocloom_axi5_mte_nontag dut({conn_a});
integer errors = 0;
reg [7:0] mem_p5 [0:255], mem_a4 [0:255], mem_apb [0:255];

task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask

// plain5 (64b AXI5 mte:none)
initial begin : p5_w
  integer k, l; reg [31:0] a; reg [7:0] len; reg [4:0] id;
  nl_t_plain5_awready = 0; nl_t_plain5_wready = 0; nl_t_plain5_bvalid = 0;
  nl_t_plain5_bresp = 0; nl_t_plain5_bid = 0;
  wait (reset_n);
  forever begin
    nl_t_plain5_awready = 1; @(posedge clk_main); while (!nl_t_plain5_awvalid) @(posedge clk_main);
    a = nl_t_plain5_awaddr; len = nl_t_plain5_awlen; id = nl_t_plain5_awid;
    @(negedge clk_main); nl_t_plain5_awready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_plain5_wready = 1; @(posedge clk_main); while (!nl_t_plain5_wvalid) @(posedge clk_main);
      for (l = 0; l < 8; l = l + 1)
        if (nl_t_plain5_wstrb[l]) mem_p5[(a & ~32'd7) + k*8 + l] = nl_t_plain5_wdata[l*8 +: 8];
      @(negedge clk_main); nl_t_plain5_wready = 0;
    end
    nl_t_plain5_bid = id; nl_t_plain5_bresp = 0; nl_t_plain5_bvalid = 1;
    @(posedge clk_main); while (!nl_t_plain5_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_plain5_bvalid = 0;
  end
end
initial begin : p5_r
  integer k, l; reg [31:0] a; reg [7:0] len; reg [4:0] id;
  nl_t_plain5_arready = 0; nl_t_plain5_rvalid = 0; nl_t_plain5_rresp = 0;
  nl_t_plain5_rid = 0; nl_t_plain5_rlast = 0; nl_t_plain5_rdata = 0;
  wait (reset_n);
  forever begin
    nl_t_plain5_arready = 1; @(posedge clk_main); while (!nl_t_plain5_arvalid) @(posedge clk_main);
    a = nl_t_plain5_araddr; len = nl_t_plain5_arlen; id = nl_t_plain5_arid;
    @(negedge clk_main); nl_t_plain5_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      for (l = 0; l < 8; l = l + 1) nl_t_plain5_rdata[l*8 +: 8] = mem_p5[(a & ~32'd7) + k*8 + l];
      nl_t_plain5_rid = id; nl_t_plain5_rresp = 0; nl_t_plain5_rlast = (k == len);
      nl_t_plain5_rvalid = 1;
      @(posedge clk_main); while (!nl_t_plain5_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_plain5_rvalid = 0;
    end
  end
end

// axi4t (32b AXI4)
initial begin : a4_w
  integer k, l; reg [31:0] a; reg [7:0] len; reg [4:0] id;
  nl_t_axi4t_awready = 0; nl_t_axi4t_wready = 0; nl_t_axi4t_bvalid = 0;
  nl_t_axi4t_bresp = 0; nl_t_axi4t_bid = 0;
  wait (reset_n);
  forever begin
    nl_t_axi4t_awready = 1; @(posedge clk_main); while (!nl_t_axi4t_awvalid) @(posedge clk_main);
    a = nl_t_axi4t_awaddr; len = nl_t_axi4t_awlen; id = nl_t_axi4t_awid;
    @(negedge clk_main); nl_t_axi4t_awready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_axi4t_wready = 1; @(posedge clk_main); while (!nl_t_axi4t_wvalid) @(posedge clk_main);
      for (l = 0; l < 4; l = l + 1)
        if (nl_t_axi4t_wstrb[l]) mem_a4[(a & ~32'd3) + k*4 + l] = nl_t_axi4t_wdata[l*8 +: 8];
      @(negedge clk_main); nl_t_axi4t_wready = 0;
    end
    nl_t_axi4t_bid = id; nl_t_axi4t_bresp = 0; nl_t_axi4t_bvalid = 1;
    @(posedge clk_main); while (!nl_t_axi4t_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_axi4t_bvalid = 0;
  end
end
initial begin : a4_r
  integer k, l; reg [31:0] a; reg [7:0] len; reg [4:0] id;
  nl_t_axi4t_arready = 0; nl_t_axi4t_rvalid = 0; nl_t_axi4t_rresp = 0;
  nl_t_axi4t_rid = 0; nl_t_axi4t_rlast = 0; nl_t_axi4t_rdata = 0;
  wait (reset_n);
  forever begin
    nl_t_axi4t_arready = 1; @(posedge clk_main); while (!nl_t_axi4t_arvalid) @(posedge clk_main);
    a = nl_t_axi4t_araddr; len = nl_t_axi4t_arlen; id = nl_t_axi4t_arid;
    @(negedge clk_main); nl_t_axi4t_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      for (l = 0; l < 4; l = l + 1) nl_t_axi4t_rdata[l*8 +: 8] = mem_a4[(a & ~32'd3) + k*4 + l];
      nl_t_axi4t_rid = id; nl_t_axi4t_rresp = 0; nl_t_axi4t_rlast = (k == len);
      nl_t_axi4t_rvalid = 1;
      @(posedge clk_main); while (!nl_t_axi4t_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_axi4t_rvalid = 0;
    end
  end
end

// apbt (32b APB4)
initial begin : apb_t
  integer l;
  nl_t_apbt_pready = 0; nl_t_apbt_pslverr = 0; nl_t_apbt_prdata = 0;
  wait (reset_n);
  forever begin
    @(posedge clk_main);
    if (nl_t_apbt_psel && nl_t_apbt_penable) begin
      if (nl_t_apbt_pwrite) begin
        for (l = 0; l < 4; l = l + 1)
          if (nl_t_apbt_pstrb[l]) mem_apb[nl_t_apbt_paddr[7:0] + l] = nl_t_apbt_pwdata[l*8 +: 8];
      end else begin
        for (l = 0; l < 4; l = l + 1)
          nl_t_apbt_prdata[l*8 +: 8] = mem_apb[nl_t_apbt_paddr[7:0] + l];
      end
      nl_t_apbt_pready = 1;
      @(posedge clk_main);
      @(negedge clk_main);
      nl_t_apbt_pready = 0;
    end
  end
end

task automatic do_write(input [31:0] addr, input [7:0] len, input [1:0] op,
                        input [127:0] pat, input [1:0] exp_resp, input [1:0] exp_tm);
  integer k;
  begin
    nl_i_cpu_awaddr = addr; nl_i_cpu_awlen = len; nl_i_cpu_awsize = 3'd4;
    nl_i_cpu_awburst = 2'd1; nl_i_cpu_awid = 3'd1; nl_i_cpu_awcache = 4'b1111;
    nl_i_cpu_awtagop = op; nl_i_cpu_awvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_awvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_cpu_wdata = pat + k; nl_i_cpu_wstrb = 16'hFFFF;
      nl_i_cpu_wtag = 4'hD; nl_i_cpu_wtagupdate = 1'b1; nl_i_cpu_wlast = (k == len);
      nl_i_cpu_wvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_wvalid = 0;
    end
    nl_i_cpu_bready = 1; @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
    check(nl_i_cpu_bresp == exp_resp && nl_i_cpu_bcomp == 1'b1 && nl_i_cpu_btagmatch == exp_tm,
          $sformatf("NONTAG_W a=%h op=%0d resp=%0d/%0d tm=%0d/%0d",
                    addr, op, nl_i_cpu_bresp, exp_resp, nl_i_cpu_btagmatch, exp_tm));
    @(negedge clk_main); nl_i_cpu_bready = 0;
  end
endtask

task automatic do_read(input [31:0] addr, input [7:0] len, input [1:0] op,
                       input [127:0] exp_pat, input [1:0] exp_resp);
  integer k;
  begin
    nl_i_cpu_araddr = addr; nl_i_cpu_arlen = len; nl_i_cpu_arsize = 3'd4;
    nl_i_cpu_arburst = 2'd1; nl_i_cpu_arid = 3'd2; nl_i_cpu_arcache = 4'b1111;
    nl_i_cpu_artagop = op; nl_i_cpu_arvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_arvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_cpu_rready = 1; @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
      check(nl_i_cpu_rresp == exp_resp && nl_i_cpu_rtag == 4'h0,
            $sformatf("NONTAG_R a=%h op=%0d resp=%0d/%0d rtag=%h",
                      addr, op, nl_i_cpu_rresp, exp_resp, nl_i_cpu_rtag));
      if (exp_resp == 0)
        check(nl_i_cpu_rdata == exp_pat + k, "NONTAG_RDATA");
      @(negedge clk_main); nl_i_cpu_rready = 0;
    end
  end
endtask

initial begin
  {init_a}
  reset_n = 0; repeat (6) @(negedge clk_main); reset_n = 1; repeat (2) @(negedge clk_main);
  // 1) plain5 (mte:none) with 64B split write (2 packets of 32B): Update -> OKAY/None,
  //    Match -> OKAY/Fail, Read Transfer & Fetch -> data intact & RTAG==0.
  do_write(32'h0000, 8'd3, 2'd2, 128'h11223344_55667788_99AABBCC_DDEEFF00, 2'd0, 2'd0);
  do_read (32'h0000, 8'd3, 2'd1, 128'h11223344_55667788_99AABBCC_DDEEFF00, 2'd0);
  do_write(32'h0000, 8'd3, 2'd3, 128'h22334455_66778899_AABBCCDD_EEFF0011, 2'd0, 2'd2);
  do_read (32'h0000, 8'd3, 2'd3, 128'h22334455_66778899_AABBCCDD_EEFF0011, 2'd0);
  // 2) AXI4 target: Match -> OKAY/Fail, data intact, Read Transfer -> RTAG==0.
  do_write(32'h1000, 8'd0, 2'd3, 128'hCAFEBABE_01234567_89ABCDEF_FEDCBA98, 2'd0, 2'd2);
  do_read (32'h1000, 8'd0, 2'd1, 128'hCAFEBABE_01234567_89ABCDEF_FEDCBA98, 2'd0);
  // 3) APB4 target: 64B Match -> OKAY/Fail, data intact, 64B Read Fetch -> RTAG==0.
  do_write(32'h2000, 8'd3, 2'd3, 128'hDEADBEEF_10203040_50607080_90A0B0C0, 2'd0, 2'd2);
  do_read (32'h2000, 8'd3, 2'd3, 128'hDEADBEEF_10203040_50607080_90A0B0C0, 2'd0);
  // 4) Decode miss (0xF000): Match -> DECERR/Fail, Update -> DECERR/None,
  //    Transfer & 64B Fetch -> DECERR/RTAG=0.
  do_write(32'hF000, 8'd0, 2'd3, 128'h0, 2'd3, 2'd2);
  do_write(32'hF000, 8'd0, 2'd2, 128'h0, 2'd3, 2'd0);
  do_read (32'hF000, 8'd0, 2'd1, 128'h0, 2'd3);
  do_read (32'hF000, 8'd3, 2'd3, 128'h0, 2'd3);

  if (errors == 0) $display("CHECK_PASS AXI5_MTE_NONTAG");
  else $display("CHECK_FAIL AXI5_MTE_NONTAG errors=%0d", errors);
  $finish;
end
initial begin #4000000; $display("CHECK_FAIL TIMEOUT_NONTAG"); $finish; end
endmodule
'''
    (work_a / 'tb.sv').write_text(tb_a)
    if simulate(work_a, cache) != 0 or 'CHECK_FAIL' in (work_a / 'simulation.log').read_text():
        print((work_a / 'simulation.log').read_text()[-3000:])
        return 1
    print((work_a / 'simulation.log').read_text().splitlines()[0])

    # Sub-case B: Local SLVERR rules (AxMMUVALID, FIXED, reserved ARTAGOP, basic/simplified
    # limits, AWLOCK+Match, ACE5-Lite tagged CMO) + target timeout on_expiry: error (before B and
    # after Completion-only B!).
    work_b = base_work / 'local_err'
    cfg_b = dict(
        schema_version=10, name='axi5_mte_err', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[
            dict(name='std_mmu', clock_domain='main', protocol='axi5', data_width=64, id_width=2,
                 len_width=8, translation_target='tram',
                 axi5=dict(mte='standard', untranslated='v3', sid_width=8)),
            dict(name='s_basic', clock_domain='main', protocol='axi5', data_width=64, id_width=2,
                 len_width=8, axi5=dict(mte='basic')),
            dict(name='s_simp', clock_domain='main', protocol='axi5', data_width=64, id_width=2,
                 len_width=8, axi5=dict(mte='simplified')),
            dict(name='s_ace', clock_domain='main', protocol='ace5_lite', data_width=64,
                 id_width=2, len_width=8, axi5=dict(mte='standard', cmo_on_read=True)),
        ],
        targets=[
            dict(name='tram', clock_domain='main', protocol='axi5', data_width=64, id_width=6,
                 len_width=8, attributes='amba',
                 axi5=dict(mte='standard', untranslated='v3', sid_width=8, cmo_on_read=True,
                           shareable=True),
                 mappings=[dict(base='0x0', size='0x10000', local_address='0x0')]),
            dict(name='hangt', clock_domain='main', protocol='axi5', data_width=64, id_width=6,
                 len_width=8, attributes='amba',
                 timeout=dict(cycles=16, on_expiry='error'),
                 axi5=dict(mte='standard'),
                 mappings=[dict(base='0x10000', size='0x10000', local_address='0x0')]),
            dict(name='hangr', clock_domain='main', protocol='axi5', data_width=64, id_width=6,
                 len_width=8, attributes='amba',
                 timeout=dict(cycles=16, on_expiry='error'),
                 axi5=dict(mte='standard'),
                 mappings=[dict(base='0x20000', size='0x10000', local_address='0x0')]),
        ],
        transport=dict(data_width=32),
        connectivity=dict(std_mmu=['tram', 'hangt', 'hangr'], s_basic=['tram'],
                          s_simp=['tram'], s_ace=['tram']),
        output=dict(backend='verilog', language='verilog_2001'))
    ports_b = generate_network(cli, work_b, 'axi5_mte_err', cfg_b)
    decl_b, init_b, conn_b = sv_decls(ports_b)
    tb_b = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl_b}
nocloom_axi5_mte_err dut({conn_b});
integer errors = 0, tram_aw = 0, tram_ar = 0, hang_aw = 0, hang_ar = 0, hangr_ar = 0;

task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask

// tram responder counts accesses so we verify local SLVERR never reaches tram!
initial begin : tram_w
  integer k; reg [5:0] id; reg [7:0] len; reg [1:0] top;
  nl_t_tram_awready = 0; nl_t_tram_wready = 0; nl_t_tram_bvalid = 0;
  nl_t_tram_bresp = 0; nl_t_tram_bid = 0; nl_t_tram_bcomp = 1; nl_t_tram_btagmatch = 0;
  wait (reset_n);
  forever begin
    nl_t_tram_awready = 1; @(posedge clk_main); while (!nl_t_tram_awvalid) @(posedge clk_main);
    id = nl_t_tram_awid; len = nl_t_tram_awlen; top = nl_t_tram_awtagop; tram_aw = tram_aw + 1;
    @(negedge clk_main); nl_t_tram_awready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_tram_wready = 1; @(posedge clk_main); while (!nl_t_tram_wvalid) @(posedge clk_main);
      @(negedge clk_main); nl_t_tram_wready = 0;
    end
    nl_t_tram_bid = id; nl_t_tram_bresp = 3'd0; nl_t_tram_bcomp = 1'b1;
    nl_t_tram_btagmatch = (top == 2'd3) ? 2'd3 : 2'd0; nl_t_tram_bvalid = 1;
    @(posedge clk_main); while (!nl_t_tram_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_tram_bvalid = 0;
  end
end
initial begin : tram_r
  integer k; reg [5:0] id; reg [7:0] len; reg [1:0] top;
  nl_t_tram_arready = 0; nl_t_tram_rvalid = 0; nl_t_tram_rresp = 0;
  nl_t_tram_rid = 0; nl_t_tram_rlast = 0; nl_t_tram_rdata = 0; nl_t_tram_rtag = 0;
  wait (reset_n);
  forever begin
    nl_t_tram_arready = 1; @(posedge clk_main); while (!nl_t_tram_arvalid) @(posedge clk_main);
    id = nl_t_tram_arid; len = nl_t_tram_arlen; top = nl_t_tram_artagop; tram_ar = tram_ar + 1;
    @(negedge clk_main); nl_t_tram_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_tram_rid = id; nl_t_tram_rresp = 3'd0; nl_t_tram_rdata = 64'hAABBCCDD_11223344;
      nl_t_tram_rtag = (top != 0) ? 4'h7 : 4'h0; nl_t_tram_rlast = (k == len);
      nl_t_tram_rvalid = 1;
      @(posedge clk_main); while (!nl_t_tram_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_tram_rvalid = 0;
    end
  end
end

// hangt: accepts Match write, sends ONLY Completion then hangs (post-Completion timeout).
// Accepts 64B Fetch AR then never sends R (read timeout).
initial begin : hang_w
  reg [5:0] id;
  nl_t_hangt_awready = 0; nl_t_hangt_wready = 0; nl_t_hangt_bvalid = 0;
  nl_t_hangt_bresp = 0; nl_t_hangt_bid = 0; nl_t_hangt_bcomp = 1; nl_t_hangt_btagmatch = 0;
  wait (reset_n);
  nl_t_hangt_awready = 1; @(posedge clk_main); while (!nl_t_hangt_awvalid) @(posedge clk_main);
  id = nl_t_hangt_awid; hang_aw = hang_aw + 1;
  @(negedge clk_main); nl_t_hangt_awready = 0;
  nl_t_hangt_wready = 1; @(posedge clk_main); while (!nl_t_hangt_wvalid) @(posedge clk_main);
  @(negedge clk_main); nl_t_hangt_wready = 0;
  nl_t_hangt_bid = id; nl_t_hangt_bresp = 2'd0; nl_t_hangt_bcomp = 1'b1;
  nl_t_hangt_btagmatch = 2'd1; nl_t_hangt_bvalid = 1;
  @(posedge clk_main); while (!nl_t_hangt_bready) @(posedge clk_main);
  @(negedge clk_main); nl_t_hangt_bvalid = 0;
end
initial begin : hang_r
  nl_t_hangt_arready = 0; nl_t_hangt_rvalid = 0; nl_t_hangt_rresp = 0;
  nl_t_hangt_rid = 0; nl_t_hangt_rdata = 0; nl_t_hangt_rtag = 0; nl_t_hangt_rlast = 0;
  wait (reset_n);
  nl_t_hangt_arready = 1; @(posedge clk_main); while (!nl_t_hangt_arvalid) @(posedge clk_main);
  hang_ar = hang_ar + 1;
  @(negedge clk_main); nl_t_hangt_arready = 0;
end
initial begin : hangr_only
  nl_t_hangr_awready = 0; nl_t_hangr_wready = 0; nl_t_hangr_bvalid = 0;
  nl_t_hangr_bresp = 0; nl_t_hangr_bid = 0; nl_t_hangr_bcomp = 1; nl_t_hangr_btagmatch = 0;
  nl_t_hangr_arready = 0; nl_t_hangr_rvalid = 0; nl_t_hangr_rresp = 0;
  nl_t_hangr_rid = 0; nl_t_hangr_rdata = 0; nl_t_hangr_rtag = 0; nl_t_hangr_rlast = 0;
  wait (reset_n);
  nl_t_hangr_arready = 1; @(posedge clk_main); while (!nl_t_hangr_arvalid) @(posedge clk_main);
  hangr_ar = hangr_ar + 1;
  @(negedge clk_main); nl_t_hangr_arready = 0;
end

task automatic mmu_w(input [31:0] addr, input [7:0] len, input [2:0] sz, input [1:0] brst,
                     input [3:0] cache, input lock, input mmu, input [1:0] op,
                     input [2:0] exp_resp, input [1:0] exp_tm, input string lbl);
  integer k;
  begin
    nl_i_std_mmu_awaddr = addr; nl_i_std_mmu_awlen = len; nl_i_std_mmu_awsize = sz;
    nl_i_std_mmu_awburst = brst; nl_i_std_mmu_awcache = cache; nl_i_std_mmu_awlock = lock;
    nl_i_std_mmu_awmmuvalid = mmu; nl_i_std_mmu_awtagop = op; nl_i_std_mmu_awvalid = 1;
    @(posedge clk_main); while (!nl_i_std_mmu_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_std_mmu_awvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_std_mmu_wdata = 64'h1 + k; nl_i_std_mmu_wstrb = 8'hFF;
      nl_i_std_mmu_wlast = (k == len); nl_i_std_mmu_wvalid = 1;
      @(posedge clk_main); while (!nl_i_std_mmu_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_std_mmu_wvalid = 0;
    end
    nl_i_std_mmu_bready = 1; @(posedge clk_main); while (!nl_i_std_mmu_bvalid) @(posedge clk_main);
    check(nl_i_std_mmu_bresp == exp_resp && nl_i_std_mmu_bcomp == 1'b1 &&
          nl_i_std_mmu_btagmatch == exp_tm,
          $sformatf("%0s bresp=%0d/%0d btm=%0d/%0d", lbl, nl_i_std_mmu_bresp, exp_resp,
                    nl_i_std_mmu_btagmatch, exp_tm));
    @(negedge clk_main); nl_i_std_mmu_bready = 0;
    nl_i_std_mmu_awmmuvalid = 0; nl_i_std_mmu_awlock = 0; nl_i_std_mmu_awburst = 1;
    nl_i_std_mmu_awcache = 4'b1111;
  end
endtask

task automatic mmu_r(input [31:0] addr, input [7:0] len, input [2:0] sz, input [1:0] brst,
                     input [3:0] cache, input mmu, input [1:0] op,
                     input [2:0] exp_resp, input [3:0] exp_tag, input string lbl);
  integer k;
  begin
    nl_i_std_mmu_araddr = addr; nl_i_std_mmu_arlen = len; nl_i_std_mmu_arsize = sz;
    nl_i_std_mmu_arburst = brst; nl_i_std_mmu_arcache = cache;
    nl_i_std_mmu_armmuvalid = mmu; nl_i_std_mmu_artagop = op; nl_i_std_mmu_arvalid = 1;
    @(posedge clk_main); while (!nl_i_std_mmu_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_std_mmu_arvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_std_mmu_rready = 1; @(posedge clk_main); while (!nl_i_std_mmu_rvalid) @(posedge clk_main);
      check(nl_i_std_mmu_rresp == exp_resp && nl_i_std_mmu_rtag == exp_tag &&
            nl_i_std_mmu_rlast == (k == len),
            $sformatf("%0s k=%0d rresp=%0d/%0d rtag=%h/%h", lbl, k, nl_i_std_mmu_rresp, exp_resp,
                      nl_i_std_mmu_rtag, exp_tag));
      @(negedge clk_main); nl_i_std_mmu_rready = 0;
    end
    nl_i_std_mmu_armmuvalid = 0; nl_i_std_mmu_arburst = 1; nl_i_std_mmu_arcache = 4'b1111;
  end
endtask

task automatic ace_w(input [31:0] addr, input [7:0] len, input [1:0] dom, input [3:0] snp,
                     input [1:0] op, input [1:0] exp_resp, input [1:0] exp_tm, input string lbl);
  integer k;
  begin
    nl_i_s_ace_awaddr = addr; nl_i_s_ace_awlen = len; nl_i_s_ace_awsize = 3;
    nl_i_s_ace_awburst = 1; nl_i_s_ace_awcache = 4'b1111;
    nl_i_s_ace_awdomain = dom; nl_i_s_ace_awsnoop = snp; nl_i_s_ace_awtagop = op;
    nl_i_s_ace_awvalid = 1;
    @(posedge clk_main); while (!nl_i_s_ace_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_s_ace_awvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_s_ace_wdata = 64'h2 + k; nl_i_s_ace_wstrb = 8'hFF;
      nl_i_s_ace_wlast = (k == len); nl_i_s_ace_wvalid = 1;
      @(posedge clk_main); while (!nl_i_s_ace_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_s_ace_wvalid = 0;
    end
    nl_i_s_ace_bready = 1; @(posedge clk_main); while (!nl_i_s_ace_bvalid) @(posedge clk_main);
    check(nl_i_s_ace_bresp == exp_resp && nl_i_s_ace_bcomp == 1'b1 &&
          nl_i_s_ace_btagmatch == exp_tm,
          $sformatf("%0s bresp=%0d/%0d btm=%0d/%0d", lbl, nl_i_s_ace_bresp, exp_resp,
                    nl_i_s_ace_btagmatch, exp_tm));
    @(negedge clk_main); nl_i_s_ace_bready = 0;
  end
endtask

task automatic ace_r(input [31:0] addr, input [7:0] len, input [1:0] dom, input [3:0] snp,
                     input [1:0] op, input [1:0] exp_resp, input [3:0] exp_tag, input string lbl);
  integer k, beats;
  begin
    beats = (snp == 4'h8 && exp_resp == 2'd0) ? 0 : len;
    nl_i_s_ace_araddr = addr; nl_i_s_ace_arlen = len; nl_i_s_ace_arsize = 3;
    nl_i_s_ace_arburst = 1; nl_i_s_ace_arcache = 4'b1111;
    nl_i_s_ace_ardomain = dom; nl_i_s_ace_arsnoop = snp; nl_i_s_ace_artagop = op;
    nl_i_s_ace_arvalid = 1;
    @(posedge clk_main); while (!nl_i_s_ace_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_s_ace_arvalid = 0;
    if (snp == 4'h8) beats = 0; // read CMO completes in one beat even on local SLVERR
    for (k = 0; k <= beats; k = k + 1) begin
      nl_i_s_ace_rready = 1; @(posedge clk_main); while (!nl_i_s_ace_rvalid) @(posedge clk_main);
      check(nl_i_s_ace_rresp == exp_resp && nl_i_s_ace_rtag == exp_tag &&
            nl_i_s_ace_rlast == (k == beats),
            $sformatf("%0s k=%0d rresp=%0d/%0d rtag=%h/%h", lbl, k, nl_i_s_ace_rresp, exp_resp,
                      nl_i_s_ace_rtag, exp_tag));
      @(negedge clk_main); nl_i_s_ace_rready = 0;
    end
  end
endtask

initial begin
  {init_b}
  reset_n = 0; repeat (6) @(negedge clk_main); reset_n = 1; repeat (2) @(negedge clk_main);

  // --- Local SLVERR negative suite (zero accesses may reach tram!) ---
  // 1-2) A12.2.4: AxMMUVALID=1 with tagged write/read.
  mmu_w(32'h0, 8'd0, 3'd3, 2'd1, 4'b1111, 1'b0, 1'b1, 2'd3, 3'd2, 2'd2, "ERR_MMU_W");
  mmu_r(32'h0, 8'd0, 3'd3, 2'd1, 4'b1111, 1'b1, 2'd1, 3'd2, 4'h0, "ERR_MMU_R");
  // 3) Table A12.13 note 2: AWLOCK=1 + Match.
  mmu_w(32'h0, 8'd0, 3'd3, 2'd1, 4'b1111, 1'b1, 1'b0, 2'd3, 3'd2, 2'd2, "ERR_LOCK_MATCH");
  // 4) A12.2.4: FIXED burst + tagged op.
  mmu_w(32'h0, 8'd0, 3'd3, 2'd0, 4'b1111, 1'b0, 1'b0, 2'd2, 3'd2, 2'd0, "ERR_FIXED_W");
  // 5) Table A12.10: reserved ARTAGOP=2'b10, and sub-line / unaligned Fetch.
  mmu_r(32'h0, 8'd0, 3'd3, 2'd1, 4'b1111, 1'b0, 2'd2, 3'd2, 4'h0, "ERR_RES_ARTAGOP");
  mmu_r(32'h0, 8'd0, 3'd3, 2'd1, 4'b1111, 1'b0, 2'd3, 3'd2, 4'h0, "ERR_SUBLINE_FETCH");
  mmu_r(32'h8, 8'd7, 3'd3, 2'd1, 4'b1111, 1'b0, 2'd3, 3'd2, 4'h0, "ERR_UNALIGNED_FETCH");
  // 6) A12.2.4: >64B INCR, line-crossing INCR, >64B WRAP on tagged write and read.
  mmu_w(32'h0,  8'd8,  3'd3, 2'd1, 4'b1111, 1'b0, 1'b0, 2'd2, 3'd2, 2'd0, "ERR_OVER64_INCR_W");
  mmu_w(32'h38, 8'd1,  3'd3, 2'd1, 4'b1111, 1'b0, 1'b0, 2'd3, 3'd2, 2'd2, "ERR_CROSS64_INCR_W");
  mmu_w(32'h0,  8'd15, 3'd3, 2'd2, 4'b1111, 1'b0, 1'b0, 2'd1, 3'd2, 2'd0, "ERR_OVER64_WRAP_W");
  mmu_r(32'h0,  8'd8,  3'd3, 2'd1, 4'b1111, 1'b0, 2'd1, 3'd2, 4'h0, "ERR_OVER64_INCR_R");
  mmu_r(32'h38, 8'd1,  3'd3, 2'd1, 4'b1111, 1'b0, 2'd1, 3'd2, 4'h0, "ERR_CROSS64_INCR_R");
  // 7) A12.2.4: AxCACHE must be Normal Write-Back (Device, Non-cacheable, Write-Through rejected).
  mmu_w(32'h0, 8'd0, 3'd3, 2'd1, 4'b0000, 1'b0, 1'b0, 2'd3, 3'd2, 2'd2, "ERR_CACHE_DEV_W");
  mmu_w(32'h0, 8'd0, 3'd3, 2'd1, 4'b0011, 1'b0, 1'b0, 2'd2, 3'd2, 2'd0, "ERR_CACHE_NC_W");
  mmu_w(32'h0, 8'd0, 3'd3, 2'd1, 4'b0110, 1'b0, 1'b0, 2'd1, 3'd2, 2'd0, "ERR_CACHE_WT_W");
  mmu_r(32'h0, 8'd0, 3'd3, 2'd1, 4'b1110, 1'b0, 2'd1, 3'd2, 4'h0, "ERR_CACHE_WT_R");

  // 8) s_basic (Table A12.11, A12.13): 64B Fetch, WriteNoSnoop+Transfer, WriteNoSnoop+Match.
  begin
    integer k;
    nl_i_s_basic_araddr = 32'h0; nl_i_s_basic_arlen = 8'd7; nl_i_s_basic_arsize = 3;
    nl_i_s_basic_arburst = 1; nl_i_s_basic_arcache = 4'b1111; nl_i_s_basic_artagop = 2'd3;
    nl_i_s_basic_arvalid = 1;
    @(posedge clk_main); while (!nl_i_s_basic_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_s_basic_arvalid = 0;
    for (k = 0; k < 8; k = k + 1) begin
      nl_i_s_basic_rready = 1; @(posedge clk_main); while (!nl_i_s_basic_rvalid) @(posedge clk_main);
      check(nl_i_s_basic_rresp == 2'd2 && nl_i_s_basic_rtag == 4'h0, "ERR_BASIC_FETCH");
      @(negedge clk_main); nl_i_s_basic_rready = 0;
    end
  end
  begin
    integer t;
    for (t = 0; t < 2; t = t + 1) begin
      nl_i_s_basic_awaddr = 32'h0; nl_i_s_basic_awlen = 8'd0; nl_i_s_basic_awsize = 3;
      nl_i_s_basic_awburst = 1; nl_i_s_basic_awcache = 4'b1111;
      nl_i_s_basic_awtagop = (t == 0) ? 2'd1 : 2'd3; nl_i_s_basic_awvalid = 1;
      @(posedge clk_main); while (!nl_i_s_basic_awready) @(posedge clk_main);
      @(negedge clk_main); nl_i_s_basic_awvalid = 0;
      nl_i_s_basic_wstrb = 8'hFF; nl_i_s_basic_wlast = 1; nl_i_s_basic_wvalid = 1;
      @(posedge clk_main); while (!nl_i_s_basic_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_s_basic_wvalid = 0;
      nl_i_s_basic_bready = 1; @(posedge clk_main); while (!nl_i_s_basic_bvalid) @(posedge clk_main);
      check(nl_i_s_basic_bresp == 2'd2, (t == 0) ? "ERR_BASIC_TRANSFER" : "ERR_BASIC_MATCH");
      @(negedge clk_main); nl_i_s_basic_bready = 0;
    end
  end

  // 9) s_simp (Table A12.13): WriteNoSnoop+Transfer (sub-line and full-line) and Match.
  begin
    integer t, k, wlen;
    for (t = 0; t < 3; t = t + 1) begin
      wlen = (t == 1) ? 7 : 0;
      nl_i_s_simp_awaddr = 32'h0; nl_i_s_simp_awlen = wlen[7:0]; nl_i_s_simp_awsize = 3;
      nl_i_s_simp_awburst = 1; nl_i_s_simp_awcache = 4'b1111;
      nl_i_s_simp_awtagop = (t == 2) ? 2'd3 : 2'd1; nl_i_s_simp_awvalid = 1;
      @(posedge clk_main); while (!nl_i_s_simp_awready) @(posedge clk_main);
      @(negedge clk_main); nl_i_s_simp_awvalid = 0;
      for (k = 0; k <= wlen; k = k + 1) begin
        nl_i_s_simp_wstrb = 8'hFF; nl_i_s_simp_wlast = (k == wlen); nl_i_s_simp_wvalid = 1;
        @(posedge clk_main); while (!nl_i_s_simp_wready) @(posedge clk_main);
        @(negedge clk_main); nl_i_s_simp_wvalid = 0;
      end
      nl_i_s_simp_bready = 1; @(posedge clk_main); while (!nl_i_s_simp_bvalid) @(posedge clk_main);
      check(nl_i_s_simp_bresp == 2'd2,
            (t == 0) ? "ERR_SIMP_SUBLINE_TRANSFER" :
            (t == 1) ? "ERR_SIMP_LINE_TRANSFER" : "ERR_SIMP_MATCH");
      @(negedge clk_main); nl_i_s_simp_bready = 0;
    end
  end

  // 10) s_ace (Tables A12.11, A12.13): tagged CleanShared CMO, Shareable ReadOnce+Fetch,
  //     WriteUniquePtl+Transfer/Match, WriteUniqueFull+Transfer/Match.
  ace_r(32'h0, 8'd7, 2'd1, 4'h8, 2'd1, 2'd2, 4'h0, "ERR_ACE_TAGGED_CMO");
  ace_r(32'h0, 8'd7, 2'd1, 4'h0, 2'd3, 2'd2, 4'h0, "ERR_ACE_READONCE_FETCH");
  ace_w(32'h0, 8'd0, 2'd1, 4'h0, 2'd1, 2'd2, 2'd0, "ERR_ACE_WUPTL_TRANSFER");
  ace_w(32'h0, 8'd0, 2'd1, 4'h0, 2'd3, 2'd2, 2'd2, "ERR_ACE_WUPTL_MATCH");
  ace_w(32'h0, 8'd7, 2'd1, 4'h1, 2'd1, 2'd2, 2'd0, "ERR_ACE_WUFULL_TRANSFER");
  ace_w(32'h0, 8'd7, 2'd1, 4'h1, 2'd3, 2'd2, 2'd2, "ERR_ACE_WUFULL_MATCH");

  // Confirm ZERO accesses leaked to tram across every local SLVERR check!
  check(tram_aw == 0 && tram_ar == 0, "NO_TRAM_LEAK");

  // --- Positive controls (legal tagged operations reach tram and succeed) ---
  ace_r(32'h0, 8'd0, 2'd1, 4'h0, 2'd1, 2'd0, 4'h7, "OK_ACE_READONCE_TRANSFER");
  ace_r(32'h0, 8'd7, 2'd0, 4'h0, 2'd3, 2'd0, 4'h7, "OK_ACE_READNOSNOOP_FETCH");
  ace_w(32'h0, 8'd0, 2'd1, 4'h0, 2'd2, 2'd0, 2'd0, "OK_ACE_WUPTL_UPDATE");
  ace_w(32'h0, 8'd7, 2'd1, 4'h1, 2'd2, 2'd0, 2'd0, "OK_ACE_WUFULL_UPDATE");
  mmu_w(32'h0, 8'd7, 3'd3, 2'd1, 4'b1111, 1'b0, 1'b0, 2'd3, 3'd0, 2'd3, "OK_PHYS_LINE_MATCH");
  // s_basic legal Update + Transfer read; s_simp legal 64B Fetch + Update.
  nl_i_s_basic_awaddr = 32'h0; nl_i_s_basic_awlen = 8'd0; nl_i_s_basic_awsize = 3;
  nl_i_s_basic_awburst = 1; nl_i_s_basic_awcache = 4'b1111; nl_i_s_basic_awtagop = 2'd2;
  nl_i_s_basic_awvalid = 1;
  @(posedge clk_main); while (!nl_i_s_basic_awready) @(posedge clk_main);
  @(negedge clk_main); nl_i_s_basic_awvalid = 0;
  nl_i_s_basic_wstrb = 8'hFF; nl_i_s_basic_wlast = 1; nl_i_s_basic_wvalid = 1;
  @(posedge clk_main); while (!nl_i_s_basic_wready) @(posedge clk_main);
  @(negedge clk_main); nl_i_s_basic_wvalid = 0;
  nl_i_s_basic_bready = 1; @(posedge clk_main); while (!nl_i_s_basic_bvalid) @(posedge clk_main);
  check(nl_i_s_basic_bresp == 2'd0, "OK_BASIC_UPDATE");
  @(negedge clk_main); nl_i_s_basic_bready = 0;

  begin
    integer k;
    nl_i_s_simp_araddr = 32'h0; nl_i_s_simp_arlen = 8'd7; nl_i_s_simp_arsize = 3;
    nl_i_s_simp_arburst = 1; nl_i_s_simp_arcache = 4'b1111; nl_i_s_simp_artagop = 2'd3;
    nl_i_s_simp_arvalid = 1;
    @(posedge clk_main); while (!nl_i_s_simp_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_s_simp_arvalid = 0;
    for (k = 0; k < 8; k = k + 1) begin
      nl_i_s_simp_rready = 1; @(posedge clk_main); while (!nl_i_s_simp_rvalid) @(posedge clk_main);
      check(nl_i_s_simp_rresp == 2'd0 && nl_i_s_simp_rtag == 4'h7, "OK_SIMP_FETCH");
      @(negedge clk_main); nl_i_s_simp_rready = 0;
    end
  end
  check(tram_aw == 4 && tram_ar == 3, "CONTROL_HIT_TRAM");

  // --- Target timeout: hangt post-Completion Match hang -> SLVERR + Fail (target fails until
  //     reset so follow-up Fetch answers locally with RTAG=0); hangr 64B Fetch hang -> SLVERR
  //     + RTAG=0 after entering hangr! ---
  mmu_w(32'h10000, 8'd0, 3'd3, 2'd1, 4'b1111, 1'b0, 1'b0, 2'd3, 3'd2, 2'd2, "TIMEOUT_MATCH_FAIL");
  mmu_r(32'h10000, 8'd7, 3'd3, 2'd1, 4'b1111, 1'b0, 2'd3, 3'd2, 4'h0, "FAILED_TGT_READ_RTAG0");
  mmu_r(32'h20000, 8'd7, 3'd3, 2'd1, 4'b1111, 1'b0, 2'd3, 3'd2, 4'h0, "TIMEOUT_READ_RTAG0");
  check(hang_aw == 1 && hang_ar == 0 && hangr_ar == 1, "TIMEOUT_HIT_HANG");

  if (errors == 0) $display("CHECK_PASS AXI5_MTE_LOCAL_ERR");
  else $display("CHECK_FAIL AXI5_MTE_LOCAL_ERR errors=%0d", errors);
  $finish;
end
initial begin #4000000; $display("CHECK_FAIL TIMEOUT_LOCAL_ERR"); $finish; end
endmodule
'''
    (work_b / 'tb.sv').write_text(tb_b)
    if simulate(work_b, cache) != 0 or 'CHECK_FAIL' in (work_b / 'simulation.log').read_text():
        print((work_b / 'simulation.log').read_text()[-3000:])
        return 1
    print((work_b / 'simulation.log').read_text().splitlines()[0])
    return 0


# ---------------------------------------------------------------------------
# Mode check: interface_check: all parity generation & fault injection
# ---------------------------------------------------------------------------

def run_check(cli, work, cache):
    cfg = dict(
        schema_version=10, name='axi5_mte_chk', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[dict(name='cpu', clock_domain='main', protocol='axi5', data_width=256,
                         id_width=2, len_width=8,
                         axi5=dict(mte='standard', interface_check='all'))],
        targets=[dict(name='ram', clock_domain='main', protocol='axi5', data_width=256,
                      id_width=4, len_width=8, attributes='amba',
                      axi5=dict(mte='standard', interface_check='all'),
                      mappings=[dict(base='0x0', size='0x10000', local_address='0x0')])],
        transport=dict(data_width=64),
        connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))
    ports = generate_network(cli, work, 'axi5_mte_chk', cfg)
    # Derive clean odd-parity check inputs continuously, with fault-injection masks!
    port_names = {p['name'] for p in ports}
    derived = {
        'nl_i_cpu_awvalidchk': '~nl_i_cpu_awvalid',
        'nl_i_cpu_awidchk': '~^nl_i_cpu_awid',
        'nl_i_cpu_awaddrchk': '{ ~^nl_i_cpu_awaddr[31:24], ~^nl_i_cpu_awaddr[23:16], ~^nl_i_cpu_awaddr[15:8], ~^nl_i_cpu_awaddr[7:0] }',
        'nl_i_cpu_awlenchk': '~^nl_i_cpu_awlen',
        'nl_i_cpu_awctlchk0': '~^{nl_i_cpu_awprot, nl_i_cpu_awlock, nl_i_cpu_awburst, nl_i_cpu_awsize}',
        'nl_i_cpu_awctlchk1': '~^nl_i_cpu_awcache',
        'nl_i_cpu_awctlchk3': '(~^nl_i_cpu_awtagop) ^ inj_awctlchk3',
        'nl_i_cpu_wvalidchk': '~nl_i_cpu_wvalid',
        'nl_i_cpu_wdatachk': '{' + ', '.join(f'~^nl_i_cpu_wdata[{i*8+7}:{i*8}]' for i in range(31, -1, -1)) + '}',
        'nl_i_cpu_wstrbchk': '{ ~^nl_i_cpu_wstrb[31:24], ~^nl_i_cpu_wstrb[23:16], ~^nl_i_cpu_wstrb[15:8], ~^nl_i_cpu_wstrb[7:0] }',
        'nl_i_cpu_wlastchk': '~nl_i_cpu_wlast',
        'nl_i_cpu_wtagchk': '{ (~^{nl_i_cpu_wtagupdate[1], nl_i_cpu_wtag[7:4]}) ^ inj_wtagchk[1], (~^{nl_i_cpu_wtagupdate[0], nl_i_cpu_wtag[3:0]}) ^ inj_wtagchk[0] }',
        'nl_i_cpu_breadychk': '~nl_i_cpu_bready',
        'nl_i_cpu_arvalidchk': '~nl_i_cpu_arvalid',
        'nl_i_cpu_aridchk': '~^nl_i_cpu_arid',
        'nl_i_cpu_araddrchk': '{ ~^nl_i_cpu_araddr[31:24], ~^nl_i_cpu_araddr[23:16], ~^nl_i_cpu_araddr[15:8], ~^nl_i_cpu_araddr[7:0] }',
        'nl_i_cpu_arlenchk': '~^nl_i_cpu_arlen',
        'nl_i_cpu_arctlchk0': '~^{nl_i_cpu_arprot, nl_i_cpu_arlock, nl_i_cpu_arburst, nl_i_cpu_arsize}',
        'nl_i_cpu_arctlchk1': '~^nl_i_cpu_arcache',
        'nl_i_cpu_arctlchk3': '(~^nl_i_cpu_artagop) ^ inj_arctlchk3',
        'nl_i_cpu_rreadychk': '~nl_i_cpu_rready',
        'nl_t_ram_awreadychk': '~nl_t_ram_awready',
        'nl_t_ram_wreadychk': '~nl_t_ram_wready',
        'nl_t_ram_bvalidchk': '~nl_t_ram_bvalid',
        'nl_t_ram_bidchk': '~^nl_t_ram_bid',
        'nl_t_ram_brespchk': '(~^{nl_t_ram_btagmatch, nl_t_ram_bcomp, nl_t_ram_bresp}) ^ inj_brespchk',
        'nl_t_ram_arreadychk': '~nl_t_ram_arready',
        'nl_t_ram_rvalidchk': '~nl_t_ram_rvalid',
        'nl_t_ram_ridchk': '~^nl_t_ram_rid',
        'nl_t_ram_rdatachk': '{' + ', '.join(f'~^nl_t_ram_rdata[{i*8+7}:{i*8}]' for i in range(31, -1, -1)) + '}',
        'nl_t_ram_rrespchk': '~^nl_t_ram_rresp',
        'nl_t_ram_rlastchk': '~nl_t_ram_rlast',
        'nl_t_ram_rtagchk': '{ (~^nl_t_ram_rtag[7:4]) ^ inj_rtagchk[1], (~^nl_t_ram_rtag[3:0]) ^ inj_rtagchk[0] }',
    }
    decls, inits = [], []
    for p in ports:
        name = p['name']
        if name == 'clk_main':
            continue
        if name in derived:
            decls.append(f"wire [{p['width'] - 1}:0] {name} = {derived[name]};")
        elif p['direction'] == 'input':
            decls.append(f"reg [{p['width'] - 1}:0] {name};")
            if name != 'reset_n':
                inits.append(f"{name} = 0;")
        else:
            decls.append(f"wire [{p['width'] - 1}:0] {name};")
    conn = ', '.join(f".{p['name']}({p['name']})" for p in ports)
    tb = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
reg inj_awctlchk3 = 0, inj_arctlchk3 = 0, inj_brespchk = 0;
reg [1:0] inj_wtagchk = 2'b00, inj_rtagchk = 2'b00;
{chr(10).join(decls)}
nocloom_axi5_mte_chk dut({conn});
integer errors = 0;
reg expect_clean = 1'b1;
reg [4:0] seen_i_err = 5'b0, seen_t_err = 5'b0;

task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask

always @(posedge clk_main) if (reset_n) begin
  seen_i_err <= seen_i_err | nl_i_cpu_check_error;
  seen_t_err <= seen_t_err | nl_t_ram_check_error;
  if (expect_clean) begin
    check(nl_i_cpu_check_error == 5'b0, $sformatf("CLEAN_I_ERR=%b", nl_i_cpu_check_error));
    check(nl_t_ram_check_error == 5'b0, $sformatf("CLEAN_T_ERR=%b", nl_t_ram_check_error));
  end
  // Check outgoing parity generated by DUT whenever VALID is high!
  if (nl_t_ram_awvalid)
    check(nl_t_ram_awctlchk3 == (~^nl_t_ram_awtagop), "DUT_T_AWCTLCHK3");
  if (nl_t_ram_arvalid)
    check(nl_t_ram_arctlchk3 == (~^nl_t_ram_artagop), "DUT_T_ARCTLCHK3");
  if (nl_t_ram_wvalid) begin
    check(nl_t_ram_wtagchk[0] == (~^{{nl_t_ram_wtagupdate[0], nl_t_ram_wtag[3:0]}}), "DUT_T_WTAGCHK0");
    check(nl_t_ram_wtagchk[1] == (~^{{nl_t_ram_wtagupdate[1], nl_t_ram_wtag[7:4]}}), "DUT_T_WTAGCHK1");
  end
  if (nl_i_cpu_bvalid)
    check(nl_i_cpu_brespchk == (~^{{nl_i_cpu_btagmatch, nl_i_cpu_bcomp, nl_i_cpu_bresp}}), "DUT_I_BRESPCHK");
  if (nl_i_cpu_rvalid) begin
    check(nl_i_cpu_rtagchk[0] == (~^nl_i_cpu_rtag[3:0]), "DUT_I_RTAGCHK0");
    check(nl_i_cpu_rtagchk[1] == (~^nl_i_cpu_rtag[7:4]), "DUT_I_RTAGCHK1");
  end
end

// Target responder (two-part B on Match, RTAG on Fetch).
initial begin : tgt_w
  reg [3:0] id; reg [1:0] top;
  nl_t_ram_awready = 0; nl_t_ram_wready = 0; nl_t_ram_bvalid = 0;
  nl_t_ram_bid = 0; nl_t_ram_bresp = 0; nl_t_ram_bcomp = 1; nl_t_ram_btagmatch = 0;
  wait (reset_n);
  forever begin
    nl_t_ram_awready = 1; @(posedge clk_main); while (!nl_t_ram_awvalid) @(posedge clk_main);
    id = nl_t_ram_awid; top = nl_t_ram_awtagop;
    @(negedge clk_main); nl_t_ram_awready = 0;
    nl_t_ram_wready = 1; @(posedge clk_main); while (!nl_t_ram_wvalid) @(posedge clk_main);
    @(negedge clk_main); nl_t_ram_wready = 0;
    if (top == 2'd3) begin
      nl_t_ram_bid = id; nl_t_ram_bresp = 0; nl_t_ram_bcomp = 1; nl_t_ram_btagmatch = 2'd1;
      nl_t_ram_bvalid = 1; @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
      @(negedge clk_main); nl_t_ram_bvalid = 0;
      nl_t_ram_bid = id; nl_t_ram_bresp = 0; nl_t_ram_bcomp = 0; nl_t_ram_btagmatch = 2'd3;
      nl_t_ram_bvalid = 1; @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
      @(negedge clk_main); nl_t_ram_bvalid = 0;
    end else begin
      nl_t_ram_bid = id; nl_t_ram_bresp = 0; nl_t_ram_bcomp = 1; nl_t_ram_btagmatch = 2'd0;
      nl_t_ram_bvalid = 1; @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
      @(negedge clk_main); nl_t_ram_bvalid = 0;
    end
  end
end
initial begin : tgt_r
  integer k; reg [3:0] id; reg [7:0] len;
  nl_t_ram_arready = 0; nl_t_ram_rvalid = 0; nl_t_ram_rid = 0; nl_t_ram_rdata = 0;
  nl_t_ram_rresp = 0; nl_t_ram_rlast = 0; nl_t_ram_rtag = 0;
  wait (reset_n);
  forever begin
    nl_t_ram_arready = 1; @(posedge clk_main); while (!nl_t_ram_arvalid) @(posedge clk_main);
    id = nl_t_ram_arid; len = nl_t_ram_arlen;
    @(negedge clk_main); nl_t_ram_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_ram_rid = id; nl_t_ram_rdata = 256'h123456789ABCDEF0 + k; nl_t_ram_rtag = 8'hA5;
      nl_t_ram_rresp = 0; nl_t_ram_rlast = (k == len); nl_t_ram_rvalid = 1;
      @(posedge clk_main); while (!nl_t_ram_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_ram_rvalid = 0;
    end
  end
end

task automatic run_wr(input [1:0] op);
  begin
    nl_i_cpu_awaddr = 32'h0; nl_i_cpu_awlen = 0; nl_i_cpu_awsize = 5; nl_i_cpu_awburst = 1;
    nl_i_cpu_awcache = 4'b1111; nl_i_cpu_awtagop = op; nl_i_cpu_awvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_awvalid = 0;
    nl_i_cpu_wdata = 256'hCAFE; nl_i_cpu_wstrb = 32'hFFFFFFFF; nl_i_cpu_wtag = 8'h3C;
    nl_i_cpu_wtagupdate = 2'b10; nl_i_cpu_wlast = 1; nl_i_cpu_wvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_wvalid = 0;
    nl_i_cpu_bready = 1; @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_bready = 0;
  end
endtask

task automatic run_rd(input [1:0] op);
  integer k, rlen;
  begin
    rlen = (op == 2'd3) ? 1 : 0; // 256-bit port: 64B Regular Fetch is 2 beats
    nl_i_cpu_araddr = 32'h0; nl_i_cpu_arlen = rlen[7:0]; nl_i_cpu_arsize = 5; nl_i_cpu_arburst = 1;
    nl_i_cpu_arcache = 4'b1111; nl_i_cpu_artagop = op; nl_i_cpu_arvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_arvalid = 0;
    for (k = 0; k <= rlen; k = k + 1) begin
      nl_i_cpu_rready = 1; @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_rready = 0;
    end
  end
endtask

initial begin
  {' '.join(inits)}
  reset_n = 0; repeat (6) @(negedge clk_main); reset_n = 1; repeat (2) @(negedge clk_main);
  // Phase 1: clean Update, Match (two-part B), and Fetch -> zero check errors.
  run_wr(2'd2);
  run_wr(2'd3);
  run_rd(2'd3);
  repeat (3) @(negedge clk_main);
  // Phase 2: inject faults one at a time on AWCTLCHK3 (bit 0), WTAGCHK[1] (bit 1),
  // ARCTLCHK3 (bit 3) at initiator, and BRESPCHK (bit 2), RTAGCHK[0] (bit 4) at target!
  expect_clean = 1'b0;
  seen_i_err = 0; inj_awctlchk3 = 1; run_wr(2'd2); inj_awctlchk3 = 0;
  repeat (2) @(negedge clk_main); check(seen_i_err == 5'b00001, "INJ_AWCTLCHK3");

  seen_i_err = 0; inj_wtagchk = 2'b10; run_wr(2'd2); inj_wtagchk = 2'b00;
  repeat (2) @(negedge clk_main); check(seen_i_err == 5'b00010, "INJ_WTAGCHK");

  seen_i_err = 0; inj_arctlchk3 = 1; run_rd(2'd1); inj_arctlchk3 = 0;
  repeat (2) @(negedge clk_main); check(seen_i_err == 5'b01000, "INJ_ARCTLCHK3");

  seen_t_err = 0; inj_brespchk = 1; run_wr(2'd3); inj_brespchk = 0;
  repeat (2) @(negedge clk_main); check(seen_t_err == 5'b00100, "INJ_BRESPCHK");

  seen_t_err = 0; inj_rtagchk = 2'b01; run_rd(2'd3); inj_rtagchk = 2'b00;
  repeat (2) @(negedge clk_main); check(seen_t_err == 5'b10000, "INJ_RTAGCHK");

  if (errors == 0) $display("CHECK_PASS AXI5_MTE_CHECK");
  else $display("CHECK_FAIL AXI5_MTE_CHECK errors=%0d", errors);
  $finish;
end
initial begin #2000000; $display("CHECK_FAIL TIMEOUT_CHECK"); $finish; end
endmodule
'''
    (work / 'tb.sv').write_text(tb)
    code = simulate(work, cache)
    log = (work / 'simulation.log').read_text()
    passed = code == 0 and 'CHECK_PASS' in log and 'CHECK_FAIL' not in log
    print(log[-3000:] if not passed else log.splitlines()[0])
    return 0 if passed else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cli', required=True)
    ap.add_argument('--work', required=True)
    ap.add_argument('--mode', required=True,
                    choices=('widths32', 'widths64', 'twopart', 'stress', 'nontag_err', 'check'))
    ap.add_argument('--seed', type=int, default=802026)
    args = ap.parse_args()
    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f'mte-{args.mode}-', dir=base)).resolve()
    cache = base / 'cache'
    cache.mkdir(exist_ok=True)
    if args.mode == 'widths32':
        return run_widths(args.cli, work, cache, 32, args.seed)
    if args.mode == 'widths64':
        return run_widths(args.cli, work, cache, 64, args.seed + 17)
    if args.mode == 'twopart':
        return run_twopart(args.cli, work, cache)
    if args.mode == 'stress':
        return run_stress(args.cli, work, cache)
    if args.mode == 'nontag_err':
        return run_nontag_err(args.cli, work, cache)
    return run_check(args.cli, work, cache)


if __name__ == '__main__':
    raise SystemExit(main())
