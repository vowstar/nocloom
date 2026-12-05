"""AHB5 exclusive transfers and user signals through the public CLI.

Two AHB5 initiators (32 and 64 bits, HEXCL, HMASTER, HAUSER, HWUSER and HRUSER) and an AXI4
initiator reach four targets: a 32-bit AHB5 target with a network monitor, a 64-bit AHB5 target
with its own monitor (HEXCL, HEXOKAY and owner flags in HMASTER), a 32-bit AXI4 target with a
network monitor and a 16-bit APB5 target without exclusive support. Two user bits travel with each
data byte. The bench runs on one clock, with the initiators and targets in different clock
domains, and on one clock beside an idle AXI5 initiator and target whose poison and trace bits
widen every byte group.

An independent Python oracle predicts every response from docs/ahb.md and docs/exclusive-access.md:
OKAY, ERROR or EXOKAY per beat, whether a write reaches its target, and the HAUSER, PAUSER,
HMASTER and HEXCL each target sees. The target models keep byte and user memories and check that
HWUSER is zero outside a write transfer; they drive garbage outside a read transfer, which must
not reach HRUSER. The bench compares every read with a shadow memory and every target memory with
it at the end. Each case also runs negative benches with a single fault in the network outputs."""
import argparse
import json
import re
import subprocess
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from cross_hardware_sim import simulate
from sim_engine import generated_rtl

K = 2  # data user bits per byte
FLAGS = ['a2', 'a3', 'o0', 'o1']
SOURCES = {'h0': dict(bits=32, master=4, user=4), 'h1': dict(bits=64, master=2, user=2)}
# name: (protocol, bits, base)
TARGETS = {'tn': ('ahb5', 32, 0x1000), 'tt': ('ahb5', 64, 0x2000), 'tx': ('axi4', 32, 0x3000),
           'ta': ('apb5', 16, 0x4000)}
ERR = 0xF00  # every target fails local addresses from here on
TT_MASTER = 6  # owner flags o0, o1 above the widest source HMASTER (4 bits)


def definition(clocked, groups=False):
    domains = ['main', 'fast', 'slow'] if clocked else ['main']
    src = 'fast' if clocked else 'main'
    dst = 'slow' if clocked else 'main'
    d = {
        'schema_version': 10, 'name': 'ahb5_exclusive_user', 'address_width': 32, 'clock_gating': False,
        'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': n, 'clock_port': 'clk_' + n, 'reset_port': 'reset_n'}
                          for n in domains],
        'initiators': [
            {'name': 'h0', 'clock_domain': src, 'protocol': 'ahb5', 'data_width': 32,
             'user_width': 4, 'data_user_width': 4 * K,
             'ahb5': {'hprot_width': 7, 'hnonsec': True, 'hmaster_width': 4, 'exclusive': True},
             'user_flags': {'o0': 'user[0]', 'o1': 'user[1]', 'a2': 'user[2]', 'a3': '~user[3]'}},
            {'name': 'h1', 'clock_domain': src, 'protocol': 'ahb5', 'data_width': 64,
             'user_width': 2, 'data_user_width': 8 * K,
             'ahb5': {'hmaster_width': 2, 'exclusive': True},
             'user_flags': {'o0': 'user[0]', 'o1': '1', 'a2': 'user[1]', 'a3': '0'}},
            {'name': 'x0', 'clock_domain': src, 'protocol': 'axi4', 'data_width': 32,
             'id_width': 3, 'len_width': 4,
             'user_flags': {'o0': '1', 'o1': '1', 'a2': '0', 'a3': 'privileged'}},
            {'name': 'p0', 'clock_domain': src, 'protocol': 'apb5', 'data_width': 32,
             'user_width': 1, 'data_user_width': 4 * K,
             'user_flags': {'o0': '0', 'o1': '0', 'a2': 'user[0]', 'a3': '1'}}],
        'targets': [
            {'name': 'tn', 'clock_domain': dst, 'protocol': 'ahb5', 'data_width': 32,
             'attributes': 'amba', 'exclusive': 'network', 'data_user_width': 4 * K,
             'user': ['a2', 'o0', '~a3'], 'ahb5': {'hmaster_width': 4}, 'read_side_effects': True,
             'mappings': [{'base': '0x1000', 'size': '0x1000'}]},
            {'name': 'tt', 'clock_domain': dst, 'protocol': 'ahb5', 'data_width': 64,
             'attributes': 'amba', 'exclusive': 'target', 'exclusive_owner_flags': ['o0', 'o1'],
             'data_user_width': 8 * K, 'user': ['o1', 'a3'],
             'ahb5': {'hmaster_width': TT_MASTER},
             'mappings': [{'base': '0x2000', 'size': '0x1000'}]},
            {'name': 'tx', 'clock_domain': dst, 'protocol': 'axi4', 'data_width': 32,
             'attributes': 'amba', 'exclusive': 'network', 'id_width': 4, 'len_width': 4,
             'mappings': [{'base': '0x3000', 'size': '0x1000'}]},
            {'name': 'ta', 'clock_domain': dst, 'protocol': 'apb5', 'data_width': 16,
             'attributes': 'amba', 'data_user_width': 2 * K, 'user': ['a2'], 'read_side_effects': True,
             'mappings': [{'base': '0x4000', 'size': '0x1000'}]}],
        'transport': {'data_user_bits_per_byte': K, 'user_flags': FLAGS, 'data_width': 32},
        'connectivity': 'all',
        'output': {'backend': 'verilog', 'language': 'verilog_2001'}}
    if groups:
        # The poison and trace bits of these idle AXI5 endpoints follow the data user bits in
        # every byte group, so the AHB5 and APB5 ports keep only the low K bits of each group.
        side = {'poison': True, 'trace': True}
        d['initiators'].append(
            {'name': 'y0', 'clock_domain': src, 'protocol': 'axi5', 'data_width': 32,
             'id_width': 3, 'len_width': 4, 'axi5': dict(side),
             'user_flags': {'o0': '0', 'o1': '0', 'a2': '0', 'a3': '0'}})
        d['targets'].append(
            {'name': 'ty', 'clock_domain': dst, 'protocol': 'axi5', 'data_width': 32,
             'attributes': 'amba', 'id_width': 4, 'len_width': 4, 'axi5': dict(side),
             'mappings': [{'base': '0x5000', 'size': '0x1000'}]})
    if clocked:
        d['synchronizer_stages'] = 2
        nodes = [{'name': 'root', 'clock_domain': 'main'}, {'name': 'leaf', 'clock_domain': 'slow'}]
        exits = [{'endpoint': t, 'node': 'leaf'} for t in TARGETS]
        sources = [{'endpoint': s, 'node': 'root'} for s in ('h0', 'h1', 'x0', 'p0')]
        d['topology'] = {
            'request': {'nodes': nodes, 'links': [{'from': 'root', 'to': 'leaf'}],
                        'entries': sources, 'exits': exits},
            'response': {'nodes': [dict(n) for n in nodes], 'links': [{'from': 'leaf', 'to': 'root'}],
                         'entries': [dict(x) for x in exits], 'exits': [dict(s) for s in sources]}}
    return d


def target_of(addr):
    for name, (_, _, base) in TARGETS.items():
        if base <= addr < base + 0x1000:
            return name
    raise ValueError(hex(addr))


def flags(src, user, prot):
    """The network user flags a source drives (its user_flags)."""
    if src == 'h0':
        return dict(o0=user & 1, o1=user >> 1 & 1, a2=user >> 2 & 1, a3=1 - (user >> 3 & 1))
    if src == 'h1':
        return dict(o0=user & 1, o1=1, a2=user >> 1 & 1, a3=0)
    if src == 'p0':
        return dict(o0=0, o1=0, a2=user & 1, a3=1)
    return dict(o0=1, o1=1, a2=0, a3=prot & 1)


class Oracle:
    """Reservations of the two network monitors and of the target monitor of tt."""

    def __init__(self):
        self.reserved = {'tn': {}, 'tx': {}, 'tt': {}}

    @staticmethod
    def overlaps(a, b):
        return a[0] < b[1] and b[0] < a[1]

    def owner(self, src, target, master, axid, user, prot):
        if target == 'tt':
            f = flags(src, user, prot)
            return (f['o1'] << 5) | (f['o0'] << 4) | master
        return (src, axid | master)

    def access(self, t):
        """Updates the reservations for one transaction and returns (error, exokay, lands)."""
        target = target_of(t['addr'])
        local = t['addr'] % 0x1000
        nbytes = t['beats'] << t['size']
        span = (local, local + nbytes)
        error = local >= ERR or t.get('refused', False)
        if t.get('refused'):
            return True, False, False
        full = ((1 << (1 << t['size'])) - 1) << (t['addr'] % 4)
        if target == 'tt' and t['excl'] and t['write'] and t.get('strobes', full) != full:
            # Strobes that do not cover the beat fail before the target's own monitor.
            return False, False, False
        excl = t['excl'] and target in self.reserved
        table = self.reserved.get(target, {})
        owner = self.owner(t['src'], target, t.get('master', 0), t.get('id', 0), t.get('user', 0),
                           t.get('prot', 0))
        if not t['write']:
            if excl and not (error and target == 'tt'):
                table[owner] = span
            return error, excl and not error, False
        if excl and table.get(owner) != span:
            # A failed exclusive write never reaches the target and answers OKAY.
            return False, False, False
        if not error:
            for k in [k for k, v in table.items() if self.overlaps(v, span)]:
                del table[k]
        return error, excl and not error, not error


def sv_flags(t):
    f = flags(t['src'], t.get('user', 0), t.get('prot', 0))
    tn_user = f['a2'] | (f['o0'] << 1) | ((1 - f['a3']) << 2)
    tt_user = f['o1'] | (f['a3'] << 1)
    master = t.get('master', 0)
    tt_master = (f['o1'] << 5) | (f['o0'] << 4) | master
    return (f"exp_tn_hauser = {tn_user}; exp_tt_hauser = {tt_user}; exp_ta_pauser = {f['a2']}; "
            f"exp_tn_hmaster = {master}; exp_tt_hmaster = {tt_master}; "
            f"exp_hexcl = {int(t['excl'] and target_of(t['addr']) == 'tt')};")


def scenario():
    """Transactions in program order. Each has src, write, addr, size, beats, excl and the
    source fields; the oracle adds the expected outcome."""
    A, B, C, D = 0x1010, 0x2020, 0x3030, 0x4040
    out = []

    def h(src, write, addr, size=2, beats=1, excl=0, master=0, user=0, burst=None, **extra):
        out.append(dict(src=src, write=write, addr=addr, size=size, beats=beats, excl=excl,
                        master=master, user=user, burst=burst, **extra))

    def x(write, addr, excl=0, axid=0, size=2, beats=1, prot=2, **extra):
        out.append(dict(src='x0', write=write, addr=addr, size=size, beats=beats, excl=excl,
                        id=axid, prot=prot, **extra))
    # Data user groups: words, narrow beats and bursts to every target, read back.
    for addr in (0x1100, 0x2100, 0x4100, 0x3100):
        h('h0', 1, addr, beats=4, burst='INCR4', user=0b0101)
        h('h0', 0, addr, beats=4, burst='INCR4', user=0b1010)
        h('h0', 1, addr + 0x41, size=0, user=0b0011)
        h('h0', 1, addr + 0x46, size=1, user=0b1100)
        h('h0', 0, addr + 0x40, user=0b0110)
        h('h0', 0, addr + 0x46, size=1, user=0b1001)
        h('h1', 1, addr + 0x80, size=3, beats=4, burst='INCR4', user=0b01)
        h('h1', 0, addr + 0x80, size=3, beats=4, burst='INCR4', user=0b10)
        h('h0', 0, addr + 0x84, beats=4, burst='INCR4', user=0b0001)
        h('h1', 1, addr + 0xC2, size=1, user=0b11)
        h('h1', 0, addr + 0xC0, size=3, user=0b00)
        h('h1', 0, addr + 0xC2, size=1, user=0b01)
        h('h0', 0, addr + 0xC0, beats=2, burst='INCR', user=0b1111)
        # Modifiable bursts (HPROT[3]) that a wider target merges into its words, groups included.
        h('h0', 1, addr + 0x60, beats=4, burst='INCR4', user=0b0101, prot=0b0001011)
        h('h0', 0, addr + 0x60, beats=4, burst='INCR4', user=0b1010, prot=0b0001011)
        h('h1', 0, addr + 0x60, size=3, beats=2, burst='INCR', user=0b01, prot=0b0001011)
        x(1, addr + 0xE0, beats=2)
        h('h0', 0, addr + 0xE0, beats=2, burst='INCR', user=0b0111)
        h('h0', 0, (addr & ~0xFFF) + ERR + 0x10, user=0b0101)
        h('h1', 0, (addr & ~0xFFF) + ERR + 0x10, size=3, user=0b10)
    # APB5 PWUSER with sparse strobes to every target: a word split into several AHB transfers.
    for addr in (0x1200, 0x2200, 0x4200, 0x3200):
        for strobes, offset in ((0b0110, 0), (0b1001, 4), (0b0101, 8), (0b1111, 12)):
            out.append(dict(src='p0', write=1, addr=addr + offset, size=2, beats=1, excl=0,
                            strobes=strobes, user=offset >> 2 & 1))
        for offset in (0, 4, 8, 12):
            out.append(dict(src='p0', write=0, addr=addr + offset, size=2, beats=1, excl=0, user=1))
        h('h0', 0, addr, beats=4, burst='INCR4', user=0b0100)
    out.append(dict(src='p0', write=0, addr=0x1F20, size=2, beats=1, excl=0, user=0))
    # A pair, a reservation another write clears, owners of one initiator told apart by HMASTER,
    # AXI and AHB5 owners sharing one monitor, a write without a read, narrow pairs, errors.
    for addr, other in ((A, 0x1018), (C, 0x3038)):
        h('h0', 0, addr, excl=1, master=3)
        h('h0', 1, addr, excl=1, master=3)
        h('h0', 0, addr, excl=1, master=3)
        x(1, addr, axid=2)
        h('h0', 1, addr, excl=1, master=3)
        h('h0', 0, addr, excl=1, master=5)
        h('h0', 0, addr, excl=1, master=6)
        h('h0', 1, addr, excl=1, master=5)
        h('h0', 1, addr, excl=1, master=6)
        h('h0', 0, addr, excl=1, master=5)
        h('h0', 0, other, excl=1, master=6)
        h('h0', 1, addr, excl=1, master=5)
        h('h0', 1, other, excl=1, master=6)
        x(0, addr, excl=1, axid=1)
        h('h0', 0, addr, excl=1, master=1)
        x(1, addr, excl=1, axid=1)
        h('h0', 1, addr, excl=1, master=1)
        h('h0', 0, addr, excl=1, master=2)
        x(0, addr, excl=1, axid=4)
        h('h0', 1, addr, excl=1, master=2)
        x(1, addr, excl=1, axid=4)
        h('h0', 1, addr + 8, excl=1, master=7)
        h('h0', 0, addr + 3, size=0, excl=1, master=2)
        h('h0', 1, addr + 3, size=0, excl=1, master=2)
        h('h0', 0, addr + 6, size=1, excl=1, master=2)
        h('h0', 0, other, excl=1, master=2)
        h('h0', 1, addr + 6, size=1, excl=1, master=2)
        h('h0', 1, other, excl=1, master=2)
        h('h1', 0, addr - 0x10, size=3, excl=1, master=2)
        h('h1', 1, addr - 0x10, size=3, excl=1, master=2)
        h('h1', 1, addr - 0x10, size=3, excl=1, master=2)
        h('h0', 0, addr + ERR, excl=1, master=3)
        h('h0', 1, addr + ERR, excl=1, master=3)
        h('h0', 0, addr, excl=1, master=4)
        out.append(dict(src='p0', write=1, addr=addr, size=2, beats=1, excl=0, strobes=0b0001,
                        user=0))
        h('h0', 1, addr, excl=1, master=4)
        h('h0', 0, addr, user=0)
    # The target monitor of tt: owners in HMASTER from the owner flags and the source HMASTER.
    h('h0', 0, B, excl=1, master=4, user=0b0001)
    h('h0', 1, B, excl=1, master=4, user=0b0001)
    x(0, B, excl=1, axid=3)
    h('h0', 0, B, excl=1, master=4, user=0b0001)
    h('h0', 1, B, excl=1, master=4, user=0b0001)
    x(1, B, excl=1, axid=3)
    h('h0', 0, B, excl=1, master=4, user=0b0010)
    h('h0', 0, B, excl=1, master=4, user=0b0001)
    h('h0', 1, B, excl=1, master=4, user=0b0010)
    h('h0', 1, B, excl=1, master=4, user=0b0001)
    h('h1', 0, B + 8, size=3, excl=1, master=1, user=0b01)
    h('h1', 1, B + 8, size=3, excl=1, master=1, user=0b01)
    h('h0', 0, B + 0x14, excl=1, master=9, user=0b0011)
    h('h0', 1, B + 0x14, size=0, excl=1, master=9, user=0b0011)
    h('h0', 1, B + 0x14, excl=1, master=9, user=0b0011)
    x(0, B + 0x30, excl=1, axid=5)
    x(1, B + 0x30, excl=1, axid=5, strobes=0b0101)
    x(0, B + 0x40, excl=1, axid=5, beats=2, refused=True)
    # HEXCL follows each transfer's own packet, not the other direction's.
    h('h0', 0, B + 0x60, excl=1, master=4, user=0b0001)
    h('h0', 1, B + 0x68, master=4, user=0b0001)
    h('h0', 0, B + 0x68, master=4, user=0b0001)
    h('h0', 1, B + 0x60, excl=1, master=4, user=0b0001)
    h('h0', 0, B + ERR, excl=1, master=3)
    # No exclusive support: a normal access answered OKAY, the write still lands.
    h('h0', 0, D, excl=1, master=3)
    h('h0', 1, D, excl=1, master=3)
    # Protocol errors at the AHB5 face: HEXCL on INCR4, on a SEQ and with HMASTLOCK.
    h('h0', 0, A + 0x20, beats=4, burst='INCR4', excl=1, master=1, protocol_error=0)
    h('h0', 1, A + 0x20, beats=2, burst='INCR', master=1, seq_excl=1, protocol_error=1)
    h('h0', 1, A + 0x20, excl=1, master=1, lock=1, protocol_error=0)
    h('h0', 0, A + 0x21, size=1, excl=1, master=1, protocol_error=0)
    h('h0', 1, A + 0x40, beats=4, burst='INCR4', master=1, seq_excl=2, protocol_error=2)
    h('h0', 0, A + 0x40, beats=4, burst='INCR4', master=1, seq_excl=1, protocol_error=1)
    h('h0', 0, A + 0x40, beats=4, burst='INCR4', master=1)
    # A posted exclusive write still waits for its response.
    h('h0', 0, A + 0x30, excl=1, master=3, prot=0b0000111)
    h('h0', 1, A + 0x30, excl=1, master=3, prot=0b0000111)
    return out


def annotate(transactions):
    oracle = Oracle()
    for t in transactions:
        if 'protocol_error' in t:
            # The beats before the refused one are ordinary.
            t['error_beat'] = t['protocol_error']
            t['exokay'] = 0
            t['lands'] = int(t['protocol_error'] > 0 and t['write'])
            continue
        error, exokay, lands = oracle.access(t)
        t['error_beat'] = 0 if error else -1
        t['exokay'] = int(exokay)
        t['lands'] = int(lands)
    return transactions


HBURST = {None: 0, 'SINGLE': 0, 'INCR': 1, 'INCR4': 3}


def ahb_driver(src, clock):
    s = SOURCES[src]
    nb = s['bits'] // 8
    p = f'nl_i_{src}_'
    return f'''
// AHB5 manager {src}: one burst at a time, pipelined address and data phases.
task automatic {src}_xfer(input [31:0] a, input wr, input [2:0] size, input [2:0] hb, input integer beats,
  input excl, input integer seq_excl, input [3:0] master, input [3:0] user, input [6:0] prot, input lock,
  input integer error_beat, input exokay, input lands, input integer target_delta);
 integer cb, dp, nx, done_, guard, lane, start_count;
 reg [31:0] ba;
 reg halted;
 begin
 start_count = target_count;
 @(negedge {clock});
 {p}hsel = 1; {p}htrans = 2; {p}haddr = a; {p}hsize = size; {p}hburst = hb; {p}hwrite = wr;
 {p}hprot = prot; {p}hmastlock = lock; {p}hmaster = master; {p}hauser = user; {p}hexcl = excl;
 {f"{p}hnonsec = 1;" if src == 'h0' else ''}
 cb = 0; dp = -1; nx = 1; done_ = 0; guard = 0; halted = 0;
 while (done_ < beats && !halted) begin
  @(posedge {clock}); guard = guard + 1; check(guard < 4000, "{src.upper()}_HANG");
  if (!{p}hreadyout && {p}hresp) begin
   // First ERROR cycle: cancel the rest of the burst.
   @(negedge {clock}); {p}htrans = 0; nx = beats; cb = -1;
  end else if ({p}hreadyout) begin
   if (dp >= 0) begin
    ba = a + (dp << size);
    check({p}hresp == (dp == error_beat), "{src.upper()}_HRESP");
    check({p}hexokay == (exokay && dp != error_beat), "{src.upper()}_HEXOKAY");
    if (!wr && dp != error_beat)
     for (lane = 0; lane < {nb}; lane = lane + 1)
      if (lane >= ba % {nb} && lane < ba % {nb} + (1 << size)) begin
       check({p}hrdata[8 * lane +: 8] == shadow[ba / {nb} * {nb} + lane - 'h1000], "{src.upper()}_HRDATA");
       check({p}hruser[{K} * lane +: {K}] == ushadow[ba / {nb} * {nb} + lane - 'h1000], "{src.upper()}_HRUSER");
      end else
       check({p}hruser[{K} * lane +: {K}] == 0, "{src.upper()}_HRUSER_LANE");
    if (!wr && dp == error_beat)
     check({p}hruser == 0, "{src.upper()}_HRUSER_ERROR");
    if (wr && lands && dp != error_beat)
     for (lane = 0; lane < (1 << size); lane = lane + 1) begin
      shadow[ba + lane - 'h1000] = wbyte(ba + lane);
      ushadow[ba + lane - 'h1000] = target_of(ba) == 2 ? 0 : wgroup(ba + lane);
     end
    if (dp == error_beat) halted = 1;
    done_ = done_ + 1;
   end
   dp = cb;
   @(negedge {clock});
   if (dp >= 0 && wr) begin
    ba = a + (dp << size);
    {p}hwdata = 0; {p}hwuser = ~0;
    for (lane = 0; lane < {nb}; lane = lane + 1)
     if (lane >= ba % {nb} && lane < ba % {nb} + (1 << size)) begin
      {p}hwdata[8 * lane +: 8] = wbyte(ba / {nb} * {nb} + lane);
      {p}hwuser[{K} * lane +: {K}] = wgroup(ba / {nb} * {nb} + lane);
     end
   end
   if (nx < beats && !halted) begin
    {p}htrans = 3; {p}haddr = a + (nx << size); {p}hexcl = nx == seq_excl; cb = nx; nx = nx + 1;
    // A fixed-length burst keeps the HAUSER of its first transfer.
    if (hb != 1) {p}hauser = ~user;
   end else begin {p}htrans = 0; {p}hexcl = 0; cb = -1; end
  end
 end
 @(negedge {clock}); {p}hsel = 0; {p}htrans = 0; {p}hexcl = 0; {p}hmastlock = 0;
 repeat (3) @(posedge {clock});
 if (target_delta >= 0) check(target_count == start_count + target_delta, "{src.upper()}_TARGET_ACCESS");
 end
endtask
'''


def axi_driver(clock):
    p = 'nl_i_x0_'
    return f'''
// AXI4 manager x0: one burst at a time.
task automatic x0_xfer(input [31:0] a, input wr, input [2:0] size, input integer beats, input lock,
  input [2:0] id, input [2:0] prot, input [3:0] strobes, input [1:0] resp, input lands,
  input integer target_delta);
 integer guard, beat, lane, start_count;
 reg [31:0] ba;
 begin
 start_count = target_count;
 @(negedge {clock});
 if (wr) begin
  {p}awid = id; {p}awaddr = a; {p}awlen = beats - 1; {p}awsize = size; {p}awburst = 1;
  {p}awlock = lock; {p}awcache = 0; {p}awprot = prot; {p}awvalid = 1;
  @(posedge {clock}); while (!{p}awready) @(posedge {clock});
  @(negedge {clock}); {p}awvalid = 0;
  for (beat = 0; beat < beats; beat = beat + 1) begin
   ba = a + (beat << size);
   for (lane = 0; lane < 4; lane = lane + 1) {p}wdata[8 * lane +: 8] = wbyte(ba / 4 * 4 + lane);
   {p}wstrb = strobes; {p}wlast = beat == beats - 1; {p}wvalid = 1;
   @(posedge {clock}); while (!{p}wready) @(posedge {clock});
   @(negedge {clock}); {p}wvalid = 0;
   if (lands)
    for (lane = 0; lane < 4; lane = lane + 1)
     if (strobes[lane]) begin
      shadow[ba / 4 * 4 + lane - 'h1000] = wbyte(ba / 4 * 4 + lane);
      ushadow[ba / 4 * 4 + lane - 'h1000] = 0;
     end
  end
  guard = 0;
  while (!{p}bvalid) begin @(posedge {clock}); guard = guard + 1; check(guard < 4000, "X0_B_HANG"); end
  check({p}bid == id && {p}bresp == resp, "X0_BRESP");
  @(negedge {clock}); {p}bready = 1;
  @(negedge {clock}); {p}bready = 0;
 end else begin
  {p}arid = id; {p}araddr = a; {p}arlen = beats - 1; {p}arsize = size; {p}arburst = 1;
  {p}arlock = lock; {p}arcache = 0; {p}arprot = prot; {p}arvalid = 1;
  @(posedge {clock}); while (!{p}arready) @(posedge {clock});
  @(negedge {clock}); {p}arvalid = 0;
  for (beat = 0; beat < beats; beat = beat + 1) begin
   guard = 0;
   while (!{p}rvalid) begin @(posedge {clock}); guard = guard + 1; check(guard < 4000, "X0_R_HANG"); end
   ba = a + (beat << size);
   check({p}rid == id && {p}rresp == resp && {p}rlast == (beat == beats - 1), "X0_RRESP");
   if (resp < 2)
    for (lane = ba % 4; lane < ba % 4 + (1 << size); lane = lane + 1)
     check({p}rdata[8 * lane +: 8] == shadow[ba / 4 * 4 + lane - 'h1000], "X0_RDATA");
   @(negedge {clock}); {p}rready = 1;
   @(negedge {clock}); {p}rready = 0;
  end
 end
 repeat (3) @(posedge {clock});
 if (target_delta >= 0) check(target_count == start_count + target_delta, "X0_TARGET_ACCESS");
 end
endtask
'''


def apb_driver(clock):
    p = 'nl_i_p0_'
    return f'''
// APB5 manager p0: SETUP and ACCESS, PWUSER garbage in the lanes PSTRB leaves off.
task automatic p0_xfer(input [31:0] a, input wr, input [3:0] strobes, input user, input err, input lands);
 integer guard, lane;
 begin
 @(negedge {clock});
 {p}psel = 1; {p}penable = 0; {p}pwrite = wr; {p}paddr = a; {p}pprot = 0; {p}pauser = user;
 {p}pstrb = wr ? strobes : 0; {p}pwdata = 0; {p}pwuser = ~0;
 for (lane = 0; lane < 4; lane = lane + 1) begin
  {p}pwdata[8 * lane +: 8] = wbyte(a / 4 * 4 + lane);
  if (strobes[lane]) {p}pwuser[{K} * lane +: {K}] = wgroup(a / 4 * 4 + lane);
 end
 @(negedge {clock}); {p}penable = 1;
 guard = 0;
 @(posedge {clock});
 while (!{p}pready) begin guard = guard + 1; check(guard < 4000, "P0_HANG"); @(posedge {clock}); end
 check({p}pslverr == err, "P0_PSLVERR");
 if (!wr && !err)
  for (lane = 0; lane < 4; lane = lane + 1) begin
   check({p}prdata[8 * lane +: 8] == shadow[a / 4 * 4 + lane - 'h1000], "P0_PRDATA");
   check({p}pruser[{K} * lane +: {K}] == ushadow[a / 4 * 4 + lane - 'h1000], "P0_PRUSER");
  end
 if (!wr && err) check({p}pruser == 0, "P0_PRUSER_ERROR");
 if (wr && lands && !err)
  for (lane = 0; lane < 4; lane = lane + 1)
   if (strobes[lane]) begin
    shadow[a / 4 * 4 + lane - 'h1000] = wbyte(a / 4 * 4 + lane);
    ushadow[a / 4 * 4 + lane - 'h1000] = target_of(a) == 2 ? 0 : wgroup(a / 4 * 4 + lane);
   end
 @(negedge {clock}); {p}psel = 0; {p}penable = 0;
 repeat (3) @(posedge {clock});
 end
endtask
'''


def ahb_target(name, bits, clock, own_monitor):
    nb = bits // 8
    p = f'nl_t_{name}_'
    hexcl = f'{p}hexcl' if own_monitor else "1'b0"
    master_bits = TT_MASTER if own_monitor else 4
    user_bits = 2 if own_monitor else 3
    monitor = f'''
// The target's own monitor: one reservation per HMASTER value.
reg {name}_rv [0:63]; reg [11:0] {name}_ra [0:63]; reg [2:0] {name}_rs [0:63];
wire {name}_match = {name}_rv[{name}_dm] && {name}_ra[{name}_dm] == {name}_da % 4096 && {name}_rs[{name}_dm] == {name}_ds;
assign {p}hexokay = {name}_dp && {name}_wait == 0 && !{name}_derr && {name}_dx && (!{name}_dw || {name}_match);
''' if own_monitor else ''
    return f'''
// AHB5 target {name}: byte and user memories, waits, two-cycle ERROR from local 'h{ERR:x}.
reg [7:0] {name}_mem [0:4095]; reg [{K - 1}:0] {name}_umem [0:4095];
reg {name}_dp = 0, {name}_dw = 0, {name}_dx = 0, {name}_errph = 0;
reg [31:0] {name}_da = 0; reg [2:0] {name}_ds = 0; reg [1:0] {name}_wait = 0; reg [5:0] {name}_dm = 0;
reg [7:0] {name}_lfsr = 8'h5b;
wire {name}_derr = {name}_da % 4096 >= 'h{ERR:x};
wire [{nb - 1}:0] {name}_lanes = (({nb}'d1 << (1 << {name}_ds)) - 1) << ({name}_da % {nb});
assign {p}hreadyout = !{name}_dp || ({name}_wait == 0 && (!{name}_derr || {name}_errph));
assign {p}hresp = {name}_dp && {name}_wait == 0 && {name}_derr;
genvar {name}_g;
generate for ({name}_g = 0; {name}_g < {nb}; {name}_g = {name}_g + 1) begin : {name}_read
 assign {p}hrdata[8 * {name}_g +: 8] = {name}_lanes[{name}_g] ? {name}_mem[{name}_da % 4096 / {nb} * {nb} + {name}_g] : 8'ha5;
 assign {p}hruser[{K} * {name}_g +: {K}] = {name}_lanes[{name}_g] && !{name}_derr ? {name}_umem[{name}_da % 4096 / {nb} * {nb} + {name}_g] : ~{K}'d0;
end endgenerate
{monitor}
always @(posedge {clock}) if (!reset_n) begin
 {name}_dp <= 0; {name}_errph <= 0; {name}_wait <= 0;
end else begin : {name}_step
 integer i, m;
 {name}_lfsr <= {{{name}_lfsr[6:0], {name}_lfsr[7] ^ {name}_lfsr[5] ^ {name}_lfsr[4] ^ {name}_lfsr[3]}};
 if ({name}_dp && {p}hreadyout) begin
  if ({name}_dw && !{name}_derr) begin
   for (i = 0; i < {nb}; i = i + 1)
    if (!{name}_lanes[i]) check({p}hwuser[{K} * i +: {K}] == 0, "{name.upper()}_HWUSER_LANE");
   if (!{name}_dx || {('{0}_match'.format(name)) if own_monitor else "1'b1"}) begin
    for (i = 0; i < {nb}; i = i + 1)
     if ({name}_lanes[i]) begin
      {name}_mem[{name}_da % 4096 / {nb} * {nb} + i] = {p}hwdata[8 * i +: 8];
      {name}_umem[{name}_da % 4096 / {nb} * {nb} + i] = {p}hwuser[{K} * i +: {K}];
     end
    {f"""for (m = 0; m < 64; m = m + 1)
     if ({name}_rv[m] && {name}_ra[m] < {name}_da % 4096 + (1 << {name}_ds) && {name}_da % 4096 < {name}_ra[m] + (1 << {name}_rs[m]))
      {name}_rv[m] = 0;""" if own_monitor else ''}
   end
  end
  {f"if (!{name}_dw && !{name}_derr && {name}_dx) begin {name}_rv[{name}_dm] = 1; {name}_ra[{name}_dm] = {name}_da % 4096; {name}_rs[{name}_dm] = {name}_ds; end" if own_monitor else ''}
  {name}_dp <= 0;
 end else if ({name}_dp) begin
  if ({name}_wait != 0) {name}_wait <= {name}_wait - 1;
  else if ({name}_derr) {name}_errph <= 1;
 end
 if ({p}hsel && {p}htrans[1] && {p}hready) begin
  check({p}hmastlock == 0, "{name.upper()}_HMASTLOCK");
  check({p}hauser == exp_{name}_hauser[{user_bits - 1}:0], "{name.upper()}_HAUSER");
  check({p}hmaster == exp_{name}_hmaster[{master_bits - 1}:0], "{name.upper()}_HMASTER");
  check({hexcl} == exp_hexcl, "{name.upper()}_HEXCL");
  {name}_dp <= 1; {name}_da <= {p}haddr; {name}_dw <= {p}hwrite; {name}_ds <= {p}hsize;
  {name}_dx <= {hexcl}; {name}_dm <= {p}hmaster; {name}_errph <= 0; {name}_wait <= {name}_lfsr[1:0] == 3 ? 2 : {name}_lfsr[0];
  target_count = target_count + 1;
 end
end
'''


def axi_target(clock):
    p = 'nl_t_tx_'
    return f'''
// AXI4 target tx: one burst per direction, SLVERR from local 'h{ERR:x}.
reg [7:0] tx_mem [0:4095];
reg tx_ract = 0, tx_wact = 0, tx_bpend = 0, tx_werr = 0;
reg [31:0] tx_ra = 0, tx_wa = 0; reg [7:0] tx_rn = 0, tx_rk = 0, tx_wn = 0, tx_wk = 0; reg [2:0] tx_rs = 0, tx_ws = 0;
reg [3:0] tx_rid = 0, tx_wid = 0;
wire [31:0] tx_rbeat = tx_ra + (tx_rk << tx_rs), tx_wbeat = tx_wa + (tx_wk << tx_ws);
assign {p}arready = !tx_ract;
assign {p}rvalid = tx_ract;
genvar tx_g;
generate for (tx_g = 0; tx_g < 4; tx_g = tx_g + 1) begin : tx_read
 assign {p}rdata[8 * tx_g +: 8] = tx_mem[tx_rbeat % 4096 / 4 * 4 + tx_g];
end endgenerate
assign {p}rresp = tx_rbeat % 4096 >= 'h{ERR:x} ? 2 : 0;
assign {p}rid = tx_rid;
assign {p}rlast = tx_rk == tx_rn;
assign {p}awready = !tx_wact && !tx_bpend;
assign {p}wready = tx_wact;
assign {p}bvalid = tx_bpend;
assign {p}bresp = tx_werr ? 2 : 0;
assign {p}bid = tx_wid;
always @(posedge {clock}) if (!reset_n) begin
 tx_ract <= 0; tx_wact <= 0; tx_bpend <= 0;
end else begin : tx_step
 integer j;
 if ({p}arvalid && {p}arready) begin
  tx_ra <= {p}araddr; tx_rn <= {p}arlen; tx_rs <= {p}arsize; tx_rid <= {p}arid; tx_rk <= 0; tx_ract <= 1;
 end
 if ({p}rvalid && {p}rready) begin
  if (tx_rk == tx_rn) tx_ract <= 0; else tx_rk <= tx_rk + 1;
 end
 if ({p}awvalid && {p}awready) begin
  tx_wa <= {p}awaddr; tx_wn <= {p}awlen; tx_ws <= {p}awsize; tx_wid <= {p}awid; tx_wk <= 0;
  tx_wact <= 1; tx_werr <= 0;
 end
 if ({p}wvalid && {p}wready) begin
  if (tx_wbeat % 4096 >= 'h{ERR:x}) tx_werr <= 1;
  else for (j = 0; j < 4; j = j + 1)
   if ({p}wstrb[j]) tx_mem[tx_wbeat % 4096 / 4 * 4 + j] = {p}wdata[8 * j +: 8];
  if (tx_wk == tx_wn) begin tx_wact <= 0; tx_bpend <= 1; end else tx_wk <= tx_wk + 1;
 end
 if ({p}bvalid && {p}bready) tx_bpend <= 0;
end
'''


def apb_target(clock):
    p = 'nl_t_ta_'
    return f'''
// APB5 target ta, 16 bits: one wait state on every other access, PSLVERR from local 'h{ERR:x}.
reg [7:0] ta_mem [0:4095]; reg [{K - 1}:0] ta_umem [0:4095];
reg ta_wait = 0;
wire [11:0] ta_word = {p}paddr % 4096 / 2 * 2;
assign {p}pready = ta_wait;
assign {p}pslverr = {p}psel && {p}penable && {p}paddr % 4096 >= 'h{ERR:x};
assign {p}prdata = {{ta_mem[ta_word + 1], ta_mem[ta_word]}};
assign {p}pruser = {{ta_umem[ta_word + 1], ta_umem[ta_word]}};
always @(posedge {clock}) if (!reset_n) ta_wait <= 0; else begin : ta_step
 integer j;
 ta_wait <= {p}psel && {p}penable && !ta_wait;
 if ({p}psel && !{p}penable)
  check({p}pauser == exp_ta_pauser, "TA_PAUSER");
 if ({p}psel && {p}penable && ta_wait) begin
  target_count = target_count + 1;
  if ({p}pwrite && {p}paddr % 4096 < 'h{ERR:x})
   for (j = 0; j < 2; j = j + 1)
    if ({p}pstrb[j]) begin
     ta_mem[ta_word + j] = {p}pwdata[8 * j +: 8];
     ta_umem[ta_word + j] = {p}pwuser[{K} * j +: {K}];
    end else
     check({p}pwuser[{K} * j +: {K}] == 0, "TA_PWUSER_LANE");
 end
end
'''


def call(t, clocks):
    sv = sv_flags(t)
    if t['src'] == 'p0':
        return (f"generation = generation + 1; {sv}\np0_xfer(32'h{t['addr']:x}, {t['write']}, "
                f"4'b{t.get('strobes', 15):04b}, {t['user']}, {int(t['error_beat'] == 0)}, {t['lands']});")
    if t['src'] == 'x0':
        resp = 2 if t['error_beat'] == 0 else 1 if t['exokay'] else 0
        strobes = t.get('strobes', ((1 << (1 << t['size'])) - 1) << (t['addr'] % 4))
        # A refused shape and strobes that do not cover an exclusive beat reach no target.
        delta = 0 if t.get('refused') or 'strobes' in t else -1
        return (f"generation = generation + 1; {sv}\nx0_xfer(32'h{t['addr']:x}, {t['write']}, {t['size']}, {t['beats']}, {t['excl']}, "
                f"{t['id']}, {t['prot']}, 4'b{strobes:04b}, {resp}, {t['lands']}, {delta});")
    hb = HBURST[t['burst']]
    prot = t.get('prot', 0b0000011)
    # Target transfers: none for a face error or an exclusive write the network monitor fails,
    # one for a single beat no wider than an AHB5 target (the target's own monitor decides at the
    # target), unchecked otherwise.
    target = target_of(t['addr'])
    if t.get('protocol_error') == 0:
        delta = 0
    elif target == 'tn' and t['excl'] and t['write'] and not t['lands'] and t['error_beat'] < 0:
        delta = 0
    elif t['beats'] == 1 and target in ('tn', 'tt') and SOURCES[t['src']]['bits'] <= TARGETS[target][1]:
        delta = 1
    else:
        delta = -1
    return (f"generation = generation + 1; {sv}\n{t['src']}_xfer(32'h{t['addr']:x}, {t['write']}, {t['size']}, {hb}, {t['beats']}, "
            f"{t['excl']}, {t.get('seq_excl', -1)}, {t['master']}, {t['user']}, 7'b{prot:07b}, "
            f"{t.get('lock', 0)}, {t['error_beat']}, {t['exokay']}, {t['lands']}, {delta});")


def bench(mapping, clocked, transactions):
    ports = {p['name']: p for p in mapping['ports']}
    # The inputs of the modelled targets; those of an idle target stay zero.
    driven = {n for n, p in ports.items()
              if p['endpoint'] in {'target:' + t for t in TARGETS} and p['direction'] == 'input'}
    decl, init, conns = [], [], []
    for name, p in ports.items():
        if name in ('nl_i_h0_hready', 'nl_i_h1_hready'):
            decl.append(f'wire {name};')
        elif p['direction'] == 'input' and name not in driven:
            decl.append(f'reg [{p["width"] - 1}:0] {name};')
            if p.get('signal') != 'clock':
                init.append(f'{name} = 0;')
        else:
            decl.append(f'wire [{p["width"] - 1}:0] {name};')
        conns.append(f'.{name}({name})')
    clocks = ''.join(f'initial {n} = 0; always #{3 if n == "clk_fast" else 7 if n == "clk_slow" else 5} {n} = ~{n};\n'
                     for n, p in ports.items() if p.get('signal') == 'clock')
    sc = 'clk_fast' if clocked else 'clk_main'
    tc = 'clk_slow' if clocked else 'clk_main'
    calls = '\n'.join(f'$display("CASE {k}");\n' + call(t, clocked) for k, t in enumerate(transactions))
    final = []
    for name, (protocol, bits, base) in TARGETS.items():
        user = f'{name}_umem[a]' if name != 'tx' else '0'
        final.append(f'''for (a = 0; a < 4096; a = a + 1) begin
  check({name}_mem[a] == shadow[a + 'h{base - 0x1000:x}], "{name.upper()}_FINAL_DATA");
  check({user} == ushadow[a + 'h{base - 0x1000:x}], "{name.upper()}_FINAL_USER");
 end''')
    loads = []
    for name, (protocol, bits, base) in TARGETS.items():
        user = f'{name}_umem[a] = igroup(a + \'h{base:x});' if name != 'tx' else ''
        loads.append(f"{name}_mem[a] = ibyte(a + 'h{base:x}); {user}")
    return f'''`timescale 1ns/1ps
module tb;
{chr(10).join(decl)}
assign nl_i_h0_hready = nl_i_h0_hreadyout;
assign nl_i_h1_hready = nl_i_h1_hreadyout;
{mapping['module']} dut({', '.join(conns)});
{clocks}
integer target_count = 0;
reg [7:0] shadow [0:16383]; reg [{K - 1}:0] ushadow [0:16383];
reg [3:0] exp_tn_hauser = 0, exp_tt_hauser = 0, exp_tn_hmaster = 0;
reg [7:0] exp_tt_hmaster = 0;
reg exp_ta_pauser = 0, exp_hexcl = 0;
task automatic check(input condition, input [255:0] label_);
 if (condition !== 1'b1) begin $display("ASSERT_FAIL:AHB5X.%0s", label_); $fatal(1); end
endtask
function [7:0] ibyte(input [31:0] a); ibyte = a[7:0] * 8'd7 + a[11:8] * 8'd13 + a[15:12] * 8'd3 + 8'h40; endfunction
function [{K - 1}:0] igroup(input [31:0] a); igroup = a[1:0] ^ a[5:4] ^ a[12]; endfunction
reg [7:0] generation = 1;
function [7:0] wbyte(input [31:0] a); wbyte = (a[7:0] * 8'd13) ^ (generation * 8'd29) ^ 8'h5a; endfunction
function [{K - 1}:0] wgroup(input [31:0] a); wgroup = a[1:0] + generation[1:0] + a[5:4] + 2'd1; endfunction
function integer target_of(input [31:0] a); target_of = a / 4096 - 1; endfunction
// HEXOKAY only with HREADYOUT, never with HRESP; HRESP only in a data phase's ERROR.
always @(posedge {sc}) if (reset_n) begin
 if (nl_i_h0_hexokay) check(nl_i_h0_hreadyout && !nl_i_h0_hresp, "H0_HEXOKAY_TIMING");
 if (nl_i_h1_hexokay) check(nl_i_h1_hreadyout && !nl_i_h1_hresp, "H1_HEXOKAY_TIMING");
end
{ahb_target('tn', 32, tc, False)}
{ahb_target('tt', 64, tc, True)}
{axi_target(tc)}
{apb_target(tc)}
{ahb_driver('h0', sc)}
{ahb_driver('h1', sc)}
{axi_driver(sc)}
{apb_driver(sc)}
initial begin : run
 integer a;
 {chr(10).join(init)}
 for (a = 0; a < 16384; a = a + 1) begin
  shadow[a] = ibyte(a + 'h1000);
  ushadow[a] = a >= 'h2000 && a < 'h3000 ? 0 : igroup(a + 'h1000);
 end
 for (a = 0; a < 4096; a = a + 1) begin
  {chr(10).join(loads)}
 end
 for (a = 0; a < 64; a = a + 1) tt_rv[a] = 0;
 repeat (12) @(posedge {sc});
 @(negedge {sc}); reset_n = 1;
 repeat (40) @(posedge {sc});
 {calls}
 repeat (200) @(posedge {sc});
 {chr(10).join(final)}
 $display("NOCLOOM_PASS ahb5 exclusive user transactions={len(transactions)}"); $finish;
end
initial begin #40000000; $display("ASSERT_FAIL:AHB5X.TIMEOUT"); $fatal(1); end
endmodule
'''


def fault_bench(tb, negatives):
    """The bench with every negative's fault on its network output, chosen at run time by
    +fault=<n> (n counts the negatives from 1; none without the option). One compiled bench
    serves the clean run and every negative."""
    head = ['integer fault_choice;',
            'initial if (!$value$plusargs("fault=%d", fault_choice)) fault_choice = 0;']
    tail = []
    for n, (label, port, width, expression, _) in enumerate(negatives, 1):
        connection = f'.{port}({port})'
        assert tb.count(connection) == 1, port
        raw = f'fault_raw_{label}'
        tb = tb.replace(connection, f'.{port}({raw})')
        head.append(f'wire [{width - 1}:0] {raw};')
        faulty = re.sub(r'\bfault_value\b', raw, expression)
        tail.append(f'assign {port} = fault_choice == {n} ? {faulty} : {raw};')
    return tb.replace('module tb;', 'module tb;\n' + '\n'.join(head), 1).replace(
        '\nendmodule', '\n' + '\n'.join(tail) + '\nendmodule', 1)


# Single faults in the network's outputs and the checks that must catch them.
NEGATIVES = [
    ('hexokay', 'nl_i_h0_hexokay', 1, "1'b0", ('H0_HEXOKAY',)),
    ('hruser', 'nl_i_h0_hruser', 4 * K, f"fault_value ^ {4 * K}'h4", ('H0_HRUSER',)),
    ('hruser_lane', 'nl_i_h1_hruser', 8 * K, f"fault_value | {8 * K}'hc000",
     ('H1_HRUSER_LANE', 'H1_HRUSER')),
    ('hwuser', 'nl_t_tn_hwuser', 4 * K, f"fault_value ^ {4 * K}'h10", ('TN_HWUSER_LANE', 'H0_HRUSER', 'H1_HRUSER', 'TN_FINAL_USER')),
    ('pwuser', 'nl_t_ta_pwuser', 2 * K, f"fault_value ^ {2 * K}'h1", ('TA_PWUSER_LANE', 'H0_HRUSER', 'H1_HRUSER', 'TA_FINAL_USER')),
    ('hexcl', 'nl_t_tt_hexcl', 1, "1'b0", ('TT_HEXCL',)),
    ('hmaster', 'nl_t_tt_hmaster', TT_MASTER, f"fault_value ^ {TT_MASTER}'h20", ('TT_HMASTER',)),
    ('hauser', 'nl_t_tn_hauser', 3, "fault_value ^ 3'h2", ('TN_HAUSER',)),
    ('hwdata', 'nl_t_tn_hwdata', 32, "fault_value ^ (nl_t_tn_hwuser != 0 ? 32'h100 : 0)", ('H0_HRDATA', 'H1_HRDATA', 'TN_FINAL_DATA')),
]


def run_case(cli, work, clocked, negatives, groups=False):
    work.mkdir()
    config = work / 'input.yaml'
    config.write_text(json.dumps(definition(clocked, groups), indent=1) + '\n')
    dest = work / 'generated'
    p = subprocess.run([cli, 'generate', config, '--out-dir', dest, '--address-table'],
                       capture_output=True, text=True, timeout=600)
    assert p.returncode == 0, p.stderr
    # The address table names the exclusive support each exclusive-capable initiator sees.
    table = json.loads((dest / 'nocloom_ahb5_exclusive_user.address_table.json').read_text())
    modes = {i['name']: {w['target']: w['exclusive'] for w in i['windows'] if w['target'] in TARGETS}
             for i in table['initiators']}
    assert modes['h0'] == modes['x0'] == dict(tn='network', tt='target', tx='network', ta='none'), modes
    assert set(modes['p0'].values()) == {'none'}, modes
    mapping = json.loads((dest / 'nocloom_ahb5_exclusive_user.map.json').read_text())
    ports = {p['name']: p for p in mapping['ports']}
    assert mapping['definition']['data_user']['bits_per_byte'] == K + (2 if groups else 0), groups
    for name, direction, width in [('nl_i_h0_hexcl', 'input', 1), ('nl_i_h0_hexokay', 'output', 1),
                                   ('nl_i_h0_hauser', 'input', 4), ('nl_i_h0_hwuser', 'input', 4 * K),
                                   ('nl_i_h0_hruser', 'output', 4 * K), ('nl_i_h1_hwuser', 'input', 8 * K),
                                   ('nl_t_tt_hexcl', 'output', 1), ('nl_t_tt_hexokay', 'input', 1),
                                   ('nl_t_tt_hmaster', 'output', TT_MASTER), ('nl_t_tt_hauser', 'output', 2),
                                   ('nl_t_tn_hauser', 'output', 3), ('nl_t_tn_hwuser', 'output', 4 * K),
                                   ('nl_t_tt_hruser', 'input', 8 * K), ('nl_t_ta_pwuser', 'output', 2 * K)]:
        assert ports[name]['direction'] == direction and ports[name]['width'] == width, name
    for absent in ('nl_t_tn_hexcl', 'nl_t_tn_hexokay', 'nl_i_h0_hbuser', 'nl_t_tx_wuser', 'nl_i_x0_wuser'):
        assert absent not in ports, absent
    contract = mapping['definition']['contract']
    assert 'HMASTER' in contract['exclusive_access']['key'], contract['exclusive_access']
    assert 'ahb5_target' in contract['exclusive_access'], contract['exclusive_access']
    assert mapping['definition']['ahb5_properties']['initiators']['h0']['exclusive'] is True
    transactions = annotate(scenario())
    case = work / 'simulation'
    case.mkdir()
    rtl = generated_rtl(dest / 'nocloom_ahb5_exclusive_user.v')
    tb = bench(mapping, clocked, transactions)
    if negatives:
        tb = fault_bench(tb, NEGATIVES)
    (case / 'network.v').write_text(rtl)
    (case / 'tb.sv').write_text(tb)
    rc = simulate(case, work / 'compiled')
    log = (case / 'simulation.log').read_text()
    assert rc == 0 and 'NOCLOOM_PASS ahb5 exclusive user' in log and 'ASSERT_FAIL' not in log, log[-3000:]
    for n, (label, port, width, expression, expected) in enumerate(NEGATIVES if negatives else [], 1):
        bad = work / ('negative-' + label)
        bad.mkdir()
        (bad / 'network.v').write_text(rtl)
        (bad / 'tb.sv').write_text(tb)
        nrc = simulate(bad, work / 'compiled', (f'+fault={n}',))
        nlog = (bad / 'simulation.log').read_text()
        caught = [e for e in expected if 'ASSERT_FAIL:AHB5X.' + e in nlog]
        assert nrc != 0 and caught and 'NOCLOOM_PASS' not in nlog, (label, nlog[-3000:])
    (work / 'results.json').write_text(json.dumps(dict(
        status='PASS', clocked=clocked, groups=groups, transactions=len(transactions),
        exclusive=sum(t['excl'] for t in transactions),
        negatives=[n[0] for n in NEGATIVES] if negatives else []), indent=1) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cli', required=True)
    parser.add_argument('--work', required=True)
    parser.add_argument('--modes', default='single,clocked,groups')
    parser.add_argument('--no-negatives', action='store_true')
    parser.add_argument('--jobs', type=int, default=2)
    args = parser.parse_args()
    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=base))
    (base / 'latest.txt').write_text(str(work) + '\n')
    modes = args.modes.split(',')
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        # The groups case repeats the single clock transactions; the negative benches run in the
        # other two.
        runs = [pool.submit(run_case, args.cli, work / mode, mode == 'clocked',
                            not args.no_negatives and mode != 'groups', mode == 'groups')
                for mode in modes]
        for r in runs:
            r.result()
    print(f'NOCLOOM_PASS ahb5 exclusive user modes={len(modes)}')


if __name__ == '__main__':
    main()
