"""An independent model of the link load report, written from its manual.

The model reads a definition, the path report and the map of its generated network, and a traffic
matrix. It shares no code with the generator. For each of --count generated matrices the JSON of
`nocloom loads` must equal the model in every field. CSV must list the same positions and bounds.

The model covers the networks of the listed definitions: full AXI endpoints with one route class
and one target flow, mappings of whole pages and default packet limits. Fixed cache cases cover
single-packet, split-packet and cross-target bursts.
"""
import argparse
from concurrent.futures import ProcessPoolExecutor
import csv
from fractions import Fraction
import itertools
import json
import multiprocessing
from pathlib import Path
import random
import subprocess
import sys
import tempfile

import block_yaml

PAGE = 4096
GAPS = 'A read response can arrive with gaps or code changes, which end a transfer early'
BYPASS = 'The half-rate pipe has a bypass port'
CREDITS = 'The rate depends on when the crossing returns credits'
SCOPE = ('Demand and capacity limits per second. No queueing delay, stability, fairness or '
         'sustained throughput is stated.')


def decimal(value):
    """Nine significant digits, half rounded up, no exponent."""
    if value == 0:
        return '0'
    exponent = 0
    while value >= Fraction(10) ** (exponent + 1):
        exponent += 1
    while value < Fraction(10) ** exponent:
        exponent -= 1
    digits = int(value * Fraction(10) ** (8 - exponent) + Fraction(1, 2))
    if digits == 10 ** 9:
        digits, exponent = 10 ** 8, exponent + 1
    if exponent >= 8:
        return str(digits * 10 ** (exponent - 8))
    text = str(digits).rjust(8 - exponent + 1, '0')
    whole, part = text[:len(text) - (8 - exponent)], text[len(text) - (8 - exponent):].rstrip('0')
    return whole + ('.' + part if part else '')


def exact(value):
    return dict(status='exact', value=str(Fraction(value)), decimal=decimal(Fraction(value)))


def unknown(reason):
    return dict(status='unknown', value=None, reason=reason)


def bounded(low, high, reason):
    if low is not None and low == high:
        return exact(low)
    side = lambda v: (None, None) if v is None else (str(Fraction(v)), decimal(Fraction(v)))
    return dict(status='bounded', reason=reason, low=side(low)[0], low_decimal=side(low)[1],
                high=side(high)[0], high_decimal=side(high)[1])


def whole(value):
    return int(str(value).replace('_', ''), 0)


def number(value):
    return Fraction(str(value).strip())


RATE_UNITS = {'/s': ('t', 1), 'k/s': ('t', 10 ** 3), 'M/s': ('t', 10 ** 6), 'G/s': ('t', 10 ** 9),
              'B/s': ('b', 1), 'kB/s': ('b', 10 ** 3), 'MB/s': ('b', 10 ** 6),
              'GB/s': ('b', 10 ** 9), 'TB/s': ('b', 10 ** 12)}


def transactions(flow):
    text = str(flow['rate']).strip()
    split = len(text) - len(text.lstrip('0123456789.'))
    kind, scale = RATE_UNITS[text[split:].strip()]
    rate = Fraction(text[:split]) * scale
    return rate / whole(flow['bytes']) if kind == 'b' else rate


def ceil_div(a, b):
    return -(-a // b)


class Network:
    """What the model needs of one generated network."""

    def __init__(self, definition, path_report, mapping):
        d = self.d = definition
        self.initiators = {i['name']: i for i in d['initiators']}
        self.targets = {t['name']: t for t in d['targets']}
        widths = [e['data_width'] for e in d['initiators'] + d['targets']]
        transport = d.get('transport') or {}
        # The network data width, and whether a target width differs from it.
        self.network_bits = transport.get('data_width', min(min(widths), 64))
        self.per_target = any(t['data_width'] != self.network_bits for t in d['targets'])
        default_word = transport.get('transport_word_bytes', self.network_bits // 8)
        self.node_word = {}
        for graph in ('request', 'response'):
            for node in d['topology'][graph]['nodes']:
                self.node_word[(graph, node['name'])] = node.get('transport_word_bytes',
                                                                 default_word)
        self.periods = {c['name']: Fraction(c['period_ps']) if 'period_ps' in c else None
                        for c in d['clock_domains']}
        self.cuts = {c['name']: c for c in mapping['network'].get('cdc', {}).get('cuts', [])}
        self.links = [self.link(row) for row in path_report['links']]
        self.by_name = {link['link']: link for link in self.links}
        self.paths = path_report['paths']

    def merges_writes(self, initiator, target):
        """Whether the whole write beats of an initiator join into words of the target: the beats
        are as wide as the target word, the target merges narrow bursts, or it has 4 bytes."""
        beat = self.initiators[initiator]['data_width'] // 8
        word = self.targets[target]['data_width'] // 8
        if beat >= word or word <= 4 or self.per_target:
            return True
        longest = min(beat << self.initiators[initiator].get('len_width', 8),
                      packet_limit(self.targets[target], beat))
        return longest // beat > 1 << self.targets[target].get('len_width', 4)

    def end_word(self, graph, name, kind):
        if kind == 'switch':
            return self.node_word[(graph, name)]
        return (self.initiators if kind == 'initiator' else self.targets)[name]['data_width'] // 8

    def link(self, row):
        """The positions of a link: a side starts at a word, and each adapter gives the next."""
        word = self.end_word(row['graph'], row['from'], row['from_kind'])
        sender, receiver, side = [dict(word=word, half=False, pipes=[])], [], 'sender'
        crossing = None
        for stage in row['stages']:
            if stage['side'] == 'receiver' and side == 'sender':
                side = 'receiver'
                receiver.append(dict(word=sender[-1]['word'], half=False, pipes=[]))
            positions = sender if side == 'sender' else receiver
            if stage['kind'] == 'crossing':
                crossing = stage['name']
            elif stage['kind'] == 'pipe':
                positions[-1]['pipes'].append(stage)
                positions[-1]['half'] |= stage['slice'] == 'half'
            else:
                out = stage['narrow_bytes'] if stage['kind'] == 'serializer' else stage['wide_bytes']
                positions.append(dict(word=out, half=False, pipes=[]))
        if not receiver:
            receiver.append(dict(word=sender[-1]['word'], half=False, pipes=[]))
        return dict(row, sender=sender, receiver=receiver, crossing=crossing,
                    kind='switch_link' if row['from_kind'] == row['to_kind'] == 'switch'
                    else 'attachment')

    def route(self, graph, initiator, target, read):
        for path in self.paths:
            if path['graph'] == graph and path['carries'] in ('both', 'reads' if read else 'writes') \
                    and any(f['initiator'] == initiator and f['target'] == target
                            for f in path['flows']):
                return [self.by_name[name] for name in path['links']]
        raise KeyError((graph, initiator, target))

    def target_of(self, address):
        for t in self.d['targets']:
            for m in t['mappings']:
                if whole(m['base']) <= address < whole(m['base']) + whole(m['size']):
                    return t
        raise KeyError(address)


def packet_limit(target, source):
    """The default packet limit of a target for a source beat of `source` bytes."""
    word = target['data_width'] // 8
    return max(min((1 << target.get('len_width', 4)) * word, PAGE), max(source, word))


def packets_of(network, flow, start):
    """The packets of one burst: (start, bytes, target). A packet ends at its limit from the
    alignment word start, at the 4 KiB boundary or at the burst end."""
    out, left = [], whole(flow['bytes'])
    source = network.initiators[flow['initiator']]['data_width'] // 8
    while left:
        target = network.target_of(start)
        word = target['data_width'] // 8
        align = max(source, word)
        limit = packet_limit(target, source)
        end = min(start // align * align + limit, (start // PAGE + 1) * PAGE, start + left)
        out.append((start, end - start, target['name']))
        left -= end - start
        start = end
    return out


def transfers(offset, size, word):
    return ceil_div(offset % word + size, word)


class Variant:
    """The packets of one flow to one target."""

    def __init__(self, network, flow, target, traffic):
        self.flow, self.target = flow, target
        self.read = flow['direction'] == 'read'
        self.packets = {}
        self.starts = Fraction(0)
        self.request = network.route('request', flow['initiator'], target, self.read)
        self.response = network.route('response', flow['initiator'], target, self.read)
        self.source_word = network.initiators[flow['initiator']]['data_width'] // 8
        self.target_word = network.targets[target]['data_width'] // 8
        self.writes_join = self.read or network.merges_writes(flow['initiator'], target)
        declared = [t for t in traffic.get('targets', []) if t['name'] == target]
        self.contiguous = bool(declared) and declared[0].get('responses', 'gaps') == 'contiguous'
        self.occupancy = (number(declared[0]['occupancy_ns']) / 10 ** 9
                          if declared and 'occupancy_ns' in declared[0] else None)

    def demand(self, response, word):
        """(low, high, useful bytes) per second at a position of this word."""
        low = high = useful = Fraction(0)
        for (offset, size), rate in self.packets.items():
            if self.read != response:
                low, high = low + rate, high + rate
                continue
            useful += rate * size
            if (self.source_word < self.target_word) if response else not self.writes_join:
                # A wider target answers each initiator beat alone, and write beats that the target
                # does not merge travel alone. No link gathers these beats.
                count = size // min(self.source_word, word)
                low, high = low + rate * count, high + rate * count
                continue
            count = transfers(offset, size, word)
            low += rate * count
            gathers = response and not self.contiguous and self.target_word < word
            high += rate * (transfers(offset, size, self.target_word) if gathers else count)
        return low, high, useful


def expand(network, traffic):
    """The variants, and the transactions per second by the variants that their packets take."""
    variants, bursts = {}, {}
    for flow in traffic['flows']:
        rate = transactions(flow)
        weights = sum(whole(r.get('weight', 1)) for r in flow['addresses'])
        size, step = whole(flow['bytes']), whole(flow['alignment'])
        source = network.initiators[flow['initiator']]
        axi5 = source.get('axi5', {})
        boundary = whole(axi5.get('max_transaction_bytes', PAGE))
        regular = axi5.get('regular_only', False)
        beat = source['data_width'] // 8
        if size > boundary:
            raise ValueError('NCL_TRAFFIC_RANGE')
        if regular and (size % beat or size // beat not in (1, 2, 4, 8, 16)):
            raise ValueError('NCL_TRAFFIC_UNSUPPORTED')
        for r in flow['addresses']:
            base, span = whole(r['base']), whole(r['size'])
            starts = [a for a in range(base, base + span - size + 1, step)
                      if a // boundary == (a + size - 1) // boundary and (not regular or a % size == 0)]
            if not starts:
                raise ValueError('NCL_TRAFFIC_ADDRESS')
            share = rate * whole(r.get('weight', 1)) / weights / len(starts)
            for start in starts:
                taken = set()
                for k, (at, length, target) in enumerate(packets_of(network, flow, start)):
                    v = variants.setdefault((flow['name'], target),
                                            Variant(network, flow, target, traffic))
                    v.packets[(at % 128, length)] = v.packets.get((at % 128, length), 0) + share
                    taken.add((flow['name'], target))
                    if k == 0:
                        v.starts += share
                key = frozenset(taken)
                bursts[key] = bursts.get(key, 0) + share
    return ([variants[key] for key in sorted(variants)],
            [([variants[k] for k in sorted(key)], rate) for key, rate in bursts.items()])


def capacity(periods, domain, position):
    if periods[domain] is None:
        return None, None, ''
    full = Fraction(10 ** 12) / periods[domain]
    pipes = [p for p in position['pipes'] if p['slice'] == 'half']
    if not pipes:
        return full, full, ''
    half = full / 2
    return ((half, half, '') if any('bypass_port' not in p for p in pipes)
            else (half, full, BYPASS))


def crossing_capacity(periods, link):
    """Each side can transfer only one word per cycle."""
    a, b = periods[link['sender_domain']], periods[link['receiver_domain']]
    if a is None or b is None:
        return None, None, ''
    return None, Fraction(10 ** 12) / max(a, b), CREDITS


def ordered(by_name):
    rows = sorted(by_name.items(), key=lambda kv: (-kv[1][1], -kv[1][0], kv[0]))
    return [dict(name=name, transfers=bounded(low, high, GAPS)) for name, (low, high) in rows]


def capacity_value(limits, missing, factor=1):
    low, high, note = limits
    if high is None:
        return unknown(missing)
    return bounded(None if low is None else low * factor, high * factor, note)


def ratio(demand, limits, missing):
    low, high, note = limits
    if not demand[1]:
        return exact(0)
    if high is None:
        return unknown(missing)
    return bounded(demand[0] / high, None if low is None else demand[1] / low, note or GAPS)


def link_capacity(periods, link):
    values = [capacity(periods, link[side + '_domain'], p)
              for side in ('sender', 'receiver') for p in link[side]]
    if link['crossing']:
        values.append(crossing_capacity(periods, link))
    if any(high is None for _, high, _ in values):
        return None, None, ''
    low, _, low_note = min(values, key=lambda v: v[0] or 0)
    _, high, high_note = min(values, key=lambda v: v[1])
    return low, high, low_note or high_note


def bounds(load):
    if load['status'] == 'exact':
        return (Fraction(load['value']),) * 2
    return tuple(Fraction(load[k]) if load.get(k) is not None else None for k in ('low', 'high'))


def rank(load):
    low, high = bounds(load)
    return high is None, high or 0, low


def greatest_load(loads):
    lows, highs = zip(*(bounds(load) for load in loads))
    known = [lo for lo in lows if lo is not None]
    unknown_loads = [load for load in loads if load['status'] == 'unknown']
    if not known:
        return unknown_loads[0]
    reason = next((load for load in loads if bounds(load)[1] is None), None)
    if reason is None:
        reason = max(loads, key=rank)
    return bounded(max(known), None if None in highs else max(highs), reason.get('reason', ''))


def report(network, traffic, module):
    periods = dict(network.periods)
    for clock in traffic.get('clocks', []):
        periods[clock['clock_domain']] = Fraction(whole(clock['period_ps']))
    variants, bursts = expand(network, traffic)
    acc = {link['link']: dict(sender=[dict(r=[0, 0], w=[0, 0], u=0, f={}) for _ in link['sender']],
                              receiver=[dict(r=[0, 0], w=[0, 0], u=0, f={})
                                        for _ in link['receiver']], inputs={})
           for link in network.links}
    for v in variants:
        for response in (False, True):
            route = v.response if response else v.request
            for k, link in enumerate(route):
                for side in ('sender', 'receiver'):
                    for p, position in enumerate(link[side]):
                        low, high, useful = v.demand(response, position['word'])
                        cell = acc[link['link']][side][p]
                        kind = cell['r' if v.read else 'w']
                        kind[0] += low
                        kind[1] += high
                        cell['u'] += useful
                        if high:  # A flow of rate zero is no contributor.
                            old = cell['f'].get(v.flow['name'], (0, 0))
                            cell['f'][v.flow['name']] = (old[0] + low, old[1] + high)
                low, high, _ = v.demand(response, link['sender'][0]['word'])
                if k and high:
                    old = acc[link['link']]['inputs'].get(route[k - 1]['link'], (0, 0))
                    acc[link['link']]['inputs'][route[k - 1]['link']] = (old[0] + low, old[1] + high)
    out = dict(format='nocloom.link_loads', format_version=1, module=module, scope=SCOPE,
               flows=[], links=[], outputs=[], cuts=[], initiators=[], targets=[], caches=[],
               cache_backs=[])
    for flow in sorted(traffic['flows'], key=lambda f: f['name']):
        mine = [v for v in variants if v.flow['name'] == flow['name']]
        starts = sum(v.starts for v in mine)
        out['flows'].append(dict(name=flow['name'], initiator=flow['initiator'],
                                 direction=flow['direction'], transactions=exact(starts),
                                 bytes=exact(starts * whole(flow['bytes'])),
                                 packets=exact(sum(sum(v.packets.values()) for v in mine))))
    peaks = []
    for link in network.links:
        row = dict(link=link['link'], graph=link['graph'], carries=link['carries'],
                   kind=link['kind'], to=link['to'], to_kind=link['to_kind'], positions=[])
        row['from'], row['from_kind'] = link['from'], link['from_kind']
        loads = []
        for side in ('sender', 'receiver'):
            domain = link[side + '_domain']
            for p, position in enumerate(link[side]):
                cell, word = acc[link['link']][side][p], position['word']
                total = (cell['r'][0] + cell['w'][0], cell['r'][1] + cell['w'][1])
                cap = capacity(periods, domain, position)
                missing = f'The period of clock domain {domain} is not known'
                load = ratio(total, cap, missing)
                row['positions'].append(dict(
                    side=side, index=p, word_bytes=word, clock_domain=domain,
                    half_rate=position['half'], transfers=bounded(*total, GAPS),
                    read_transfers=bounded(*cell['r'], GAPS),
                    write_transfers=bounded(*cell['w'], GAPS), useful_bytes=exact(cell['u']),
                    wasted_bytes=bounded(total[0] * word - cell['u'], total[1] * word - cell['u'],
                                         GAPS),
                    capacity=capacity_value(cap, missing),
                    byte_capacity=capacity_value(cap, missing, word),
                    load=load, contributors=ordered(cell['f']),
                    contributors_total=len(cell['f'])))
                loads.append((load, f'{side}/{p}', total))
            if side == 'sender' and link['crossing']:
                cap = crossing_capacity(periods, link)
                first = periods[link['sender_domain']] is not None
                missing = ('The period of clock domain '
                           + link['receiver_domain' if first else 'sender_domain']
                           + ' is not known')
                load = ratio(loads[-1][2], cap, missing)
                row['crossing'] = dict(kind='async', depth=network.cuts[link['crossing']]['depth'],
                                       capacity=capacity_value(cap, missing),
                                       load=load)
                loads.append((load, 'crossing', loads[-1][2]))
        ranked = [place for place in loads if place[0]['status'] != 'unknown']
        row['peak_load'], row['peak'] = (max(ranked, key=lambda p: rank(p[0]))[:2]
                                         if ranked else (None, None))
        row['load'] = greatest_load([place[0] for place in loads])
        if ranked:
            peaks.append(row)
        out['links'].append(row)
        if link['from_kind'] == 'switch':
            inputs = acc[link['link']]['inputs']
            total = (sum(v[0] for v in inputs.values()), sum(v[1] for v in inputs.values()))
            out['outputs'].append(dict(graph=link['graph'], node=link['from'], link=link['link'],
                                       shared=len(inputs) > 1, transfers=bounded(*total, GAPS),
                                       inputs=ordered(inputs), inputs_total=len(inputs)))
    pick = max(peaks, key=lambda row: rank(row['load'])) if peaks else {}
    out['peak'] = dict(link=pick.get('link'), link_load=pick.get('load'),
                       position=pick.get('peak'), position_load=pick.get('peak_load'),
                       load=greatest_load([row['load'] for row in out['links']]) if peaks
                       else unknown('No link has a known capacity'))
    for cut in traffic.get('cuts', []):
        inside = set(cut['nodes'])
        response = cut['graph'] == 'response'
        leaving = [l for l in network.links if l['graph'] == cut['graph']
                   and l['from_kind'] == l['to_kind'] == 'switch'
                   and l['from'] in inside and l['to'] not in inside]
        # Reads and writes apart when a leaving link carries only one of them.
        apart = any(l['carries'] != 'both' for l in leaving)
        for carries in ('reads', 'writes') if apart else ('both',):
            mine = [l for l in leaving if l['carries'] in ('both', carries)]
            kinds = [v for v in variants
                     if carries == 'both' or v.read == (carries == 'reads')]
            widest = lambda l: max(p['word'] for p in l['sender'] + l['receiver'])
            word = max([widest(l) for l in mine], default=0)
            caps = [link_capacity(periods, l) for l in mine]
            low = None if any(c[0] is None for c in caps) else sum(c[0] for c in caps)
            high = None if any(c[1] is None for c in caps) else sum(c[1] for c in caps)
            notes = '. '.join(dict.fromkeys(c[2] for c in caps if c[2]))
            cap = low, high, notes
            demand, routed, useful = [0, 0], [0, 0], 0
            for v in kinds:
                route = v.response if response else v.request
                if route[0]['to'] in inside and route[-1]['from'] not in inside and word:
                    low, high, bytes_ = v.demand(response, word)
                    demand = [demand[0] + low, demand[1] + high]
                    useful += bytes_
                for l in route:
                    if l in mine:
                        low, high, _ = v.demand(response, widest(l))
                        routed = [routed[0] + low, routed[1] + high]
            missing = 'The period of a clock domain is not known'
            out['cuts'].append(dict(
                name=cut['name'], graph=cut['graph'], carries=carries, nodes=sorted(inside),
                links=[l['link'] for l in mine], word_bytes=word,
                demand=bounded(*demand, GAPS), useful_bytes=exact(useful),
                routed=bounded(*routed, GAPS),
                capacity=capacity_value(cap, missing),
                load=ratio(demand, cap, missing) if mine else unknown('No link leaves the set')))

    def pipe_seconds(route):
        total = Fraction(0)
        for link in route:
            for stage in link['stages']:
                # A pipe with a bypass port adds no time to the lower bound.
                if stage['kind'] == 'pipe' and stage['slice'] in ('forward', 'full', 'half') \
                        and 'bypass_port' not in stage:
                    if periods[stage['clock_domain']] is None:
                        return None
                    total += periods[stage['clock_domain']] / 10 ** 12
        return total

    def byte_limit(entries, limit, rate_bytes, is_exact):
        if entries is None:
            return unknown('The entries in use are not known')
        if entries == 0:
            return unknown('No entry is in use')
        value = limit * rate_bytes / entries
        return exact(value) if is_exact else bounded(None, value,
                                                     'The entries in use are a lower bound')

    transport = network.d.get('transport') or {}
    for name in sorted(network.initiators):
        mine = [v for v in variants if v.flow['initiator'] == name]
        if not mine:
            continue
        rate = sum(v.starts for v in mine)
        size = sum(v.starts * whole(v.flow['bytes']) for v in mine)
        # A burst holds its entry until the last response of the targets that it reaches.
        def held(v):
            parts = (pipe_seconds(v.request), v.occupancy, pipe_seconds(v.response))
            return None if None in parts else sum(parts)
        times = [(rate, [held(v) for v in taken]) for taken, rate in bursts
                 if rate and taken[0].flow['initiator'] == name]
        entries = (None if any(None in t for _, t in times)
                   else sum(rate * max(t) for rate, t in times))
        limit = network.initiators[name].get('max_outstanding', transport.get('max_outstanding', 1))
        out['initiators'].append(dict(
            name=name, bursts=exact(rate), bytes=exact(size), limit=limit,
            entries=exact(0) if not rate else (
                unknown('A target occupancy or a clock period is not known') if entries is None
                else bounded(entries, None, 'Only the declared target occupancy and the pipe cycles '
                                            'of the routes are counted')),
            byte_limit=byte_limit(entries, limit, size, False)))
    for name in sorted(network.targets):
        mine = [v for v in variants if v.target == name]
        if not mine:
            continue
        rate = sum(sum(v.packets.values()) for v in mine)
        size = sum(r * k[1] for v in mine for k, r in v.packets.items())
        active = [(sum(v.packets.values()), v.occupancy) for v in mine
                  if any(v.packets.values())]
        entries = (None if any(held is None for _, held in active)
                   else sum(packets * held for packets, held in active))
        limit = network.targets[name].get('max_outstanding', 1)
        out['targets'].append(dict(
            name=name, packets=exact(rate), bytes=exact(size), limit=limit,
            entries=unknown('The matrix gives no occupancy_ns for the target') if entries is None
            else exact(entries), byte_limit=byte_limit(entries, limit, size, True),
            response_storage=unknown(
                'The matrix states no time for which an initiator holds a response')))
    return out


def random_matrix(rng, definition):
    """A valid matrix for a definition: every address range lies in whole pages of a mapping."""
    flows = []
    for k in range(rng.randint(1, 3)):
        i = rng.choice(definition['initiators'])
        beat = i['data_width'] // 8
        beats = rng.choice([1, 2, 3, 4, 8, 16, 32, 64, 256])
        beats = min(beats, 1 << i.get('len_width', 8), PAGE // beat)
        align = rng.choice([a for a in (4, 8, 16, 32, 64, 128, 1024, 4096) if a >= beat])
        ranges = []
        for _ in range(rng.randint(1, 2)):
            t = rng.choice(definition['targets'])
            m = rng.choice(t['mappings'])
            pages = whole(m['size']) // PAGE
            first = rng.randrange(pages)
            ranges.append(dict(base=whole(m['base']) + first * PAGE,
                               size=rng.randint(1, min(3, pages - first)) * PAGE,
                               weight=rng.randint(1, 5)))
        rate = rng.choice(['{} /s', '{} k/s', '{} M/s', '0.{} G/s', '{} MB/s', '{}.5 GB/s',
                           '{} kB/s']).format(rng.randint(1, 900))
        flow = dict(name=f'flow{k}', initiator=i['name'], direction=rng.choice(['read', 'write']),
                    rate=rate, bytes=beats * beat, alignment=align, addresses=ranges)
        if rng.random() < 0.3:
            flow['ids'] = dict(first=0, last=rng.randrange(1 << i.get('id_width', 0)))
        flows.append(flow)
    matrix = dict(traffic_version=1, flows=flows)
    targets = []
    for t in definition['targets']:
        if rng.random() < 0.8:
            entry = dict(name=t['name'], responses=rng.choice(['gaps', 'contiguous']))
            if rng.random() < 0.7:
                entry['occupancy_ns'] = rng.choice(['120', '7/2', '0.5', '0', '33.25'])
            targets.append(entry)
    if targets:
        matrix['targets'] = targets
    clocks = [dict(clock_domain=c['name'], period_ps=rng.choice([400, 625, 1000, 1500, 3333]))
              for c in definition['clock_domains'] if rng.random() < 0.7]
    if clocks:
        matrix['clocks'] = clocks
    cuts = []
    for graph in ('request', 'response'):
        nodes = [n['name'] for n in definition['topology'][graph]['nodes']]
        if rng.random() < 0.6:
            cuts.append(dict(name='cut_' + graph, graph=graph,
                             nodes=rng.sample(nodes, rng.randint(1, len(nodes)))))
    if cuts:
        matrix['cuts'] = cuts
    return matrix


def run(argv):
    result = subprocess.run([str(a) for a in argv], capture_output=True, text=True, timeout=300)
    assert result.returncode == 0, (argv, result.stdout[-2000:], result.stderr[-2000:])
    return result.stdout


def check_csv(path, report):
    """Check every cell, including crossing placement and blank bounded cells."""
    def decimal_cells(value):
        if value['status'] == 'exact':
            return [value['decimal']] * 2
        return [value.get(f'{field}_decimal') or '' for field in ('low', 'high')]

    def row(link, place, capacity, byte_capacity, load):
        return ([link[k] for k in ('link', 'graph', 'carries', 'kind')]
                + [str(place[k]) for k in ('side', 'index', 'word_bytes', 'clock_domain')]
                + [str(place['half_rate']).lower()]
                + [cell for key in ('transfers', 'read_transfers', 'write_transfers')
                   for cell in decimal_cells(place[key])]
                + [place['useful_bytes']['decimal']]
                + decimal_cells(place['wasted_bytes'])
                + [capacity.get('decimal', ''), byte_capacity.get('decimal', '')]
                + decimal_cells(load) + [load['status']])

    lines = path.read_text().splitlines()
    assert lines[0].startswith('#'), lines[0]
    actual = list(csv.reader(line for line in lines if not line.startswith('#')))
    expected = [('link graph carries kind side index word_bytes clock_domain half_rate '
                 'transfers_low transfers_high read_transfers_low read_transfers_high '
                 'write_transfers_low write_transfers_high useful_bytes wasted_bytes_low '
                 'wasted_bytes_high capacity byte_capacity load_low load_high status').split()]
    for link in report['links']:
        positions = link['positions']
        for i, place in enumerate(positions):
            expected.append(row(link, place, place['capacity'], place['byte_capacity'],
                                place['load']))
            crossing = link.get('crossing')
            if (crossing and place['side'] == 'sender'
                    and (i + 1 == len(positions) or positions[i + 1]['side'] == 'receiver')):
                cap = crossing['capacity']
                byte_cap = (exact(Fraction(cap['value']) * place['word_bytes'])
                            if cap['status'] == 'exact' else {})
                expected.append(row(link, dict(place, side='crossing', index=0, clock_domain='',
                                               half_rate=False), cap, byte_cap, crossing['load']))
    assert len(actual) == len(expected), (path, len(actual), len(expected))
    for i, (got, want) in enumerate(zip(actual, expected)):
        assert got == want, (path, i, got, want)


def cache_cases(cli, work):
    """Compare a burst's front port transactions and bytes to the known packet splits."""
    setup = Path(__file__).resolve().parents[1] / 'examples' / 'external_bridge.yaml'
    definition = block_yaml.load(setup)
    front = next(t for t in definition['targets'] if t['name'] == 'bridge_in')
    definition['connectivity']['bridge_out'].append('ram')
    source = work / 'cache.yaml'
    matrix = work / 'cache.traffic.yaml'

    def flow(name, port, direction, rate, size, base):
        return dict(name=name, initiator=port, direction=direction, rate=rate,
                    bytes=size, alignment=size, addresses=[dict(base=hex(base), size=hex(size))])

    def load(label, flows, fronts, expected, back_rate=None, expect=0, unknown_fronts=(),
             writes_rate='128 MB/s', required_in_error='128000000'):
        flows = list(flows)
        if back_rate:
            flows.append(flow('fills', 'bridge_out', 'read', back_rate, 64, 0))
            flows.append(flow('through', 'bridge_out', 'write', writes_rate, 128, 0))
        caches = [dict(name=port, front=port, back='bridge_out', read_hit=0, fill_bytes=64,
                       write='through', miss_occupancy_ns=150) for port in fronts]
        for cache in caches:
            if cache['front'] in unknown_fronts:
                del cache['write']
        occupancy = [dict(name=port, occupancy_ns=20) for port in fronts]
        matrix.write_text(json.dumps(dict(traffic_version=1, flows=flows, caches=caches,
                                          targets=occupancy)))
        source.write_text(json.dumps(definition))
        out = work / label
        argv = [cli, 'loads', str(source), '--traffic', str(matrix), '--format', 'json',
                '--out-dir', str(out)]
        result = subprocess.run(argv, capture_output=True, text=True, timeout=60)
        assert result.returncode == expect, (label, result.stdout, result.stderr)
        check = subprocess.run([cli, 'validate', str(source), '--traffic', str(matrix)],
                               capture_output=True, text=True, timeout=60)
        assert check.returncode == expect, (label, check.stdout, check.stderr)
        if expect:
            assert result.stderr.count('NCL_TRAFFIC_CACHE') == 1, result.stderr
            assert required_in_error in result.stderr and result.stderr == check.stderr
            return
        report = json.loads((out / 'nocloom_external_bridge.link_loads.json').read_text())
        rows = {row['front']: row for row in report['caches']}
        targets = {row['name']: row for row in report['targets']}
        assert set(rows) == set(fronts), rows
        for port, (packets, write_bytes) in zip(fronts, expected):
            reads = packets * 10**6
            row = rows[port]
            values = dict(front_reads=reads, fills=reads, read_bytes=64 * reads,
                          entries=Fraction(3 * packets, 20))
            for field, value in values.items():
                assert row[field] == exact(value), (label, port, field, row[field], value)
            write = (unknown('The cache stage states no write rule') if port in unknown_fronts
                     else exact(write_bytes * 10**6))
            assert row['write_bytes'] == write, (port, row, write)
            assert row['listed'] == bool(back_rate), row
            target = targets[port]
            assert target['packets'] == exact(2 * reads), target
            assert target['bytes'] == exact(2 * write_bytes * 10**6), target
            assert target['entries'] == exact(Fraction(packets, 25)), target
        write = sum(n for p, (_, n) in zip(fronts, expected) if p not in unknown_fronts) * 10**6
        note = 'Some cache stages of the initiator state no write rule'
        required_writes = (exact(write) if not unknown_fronts else unknown(note)
                           if len(unknown_fronts) == len(fronts) else bounded(write, None, note))
        assert report['cache_backs'] == [dict(initiator='bridge_out',
                                             read_bytes=exact(sum(n for n, _ in expected) * 64_000_000),
                                             write_bytes=required_writes, listed=bool(back_rate))]

    incoming = [flow('demand', 'cpu', 'read', '1 M/s', 128, 0x10000),
                flow('stores', 'cpu', 'write', '1 M/s', 128, 0x10000)]
    load('cache_single', incoming, ['bridge_in'], [(1, 128)], '64 MB/s')
    front['len_width'] = 4
    load('cache_split', incoming, ['bridge_in'], [(2, 128)], '128 MB/s')
    load('cache_split_short_fill', incoming, ['bridge_in'], [], '64 MB/s', expect=1)

    front['mappings'] = [dict(base='0x10000', size='0x40')]
    definition['targets'].append(dict(front, name='bridge_in2',
                                      mappings=[dict(base='0x10040', size='0x40')]))
    definition['connectivity']['cpu'].append('bridge_in2')
    definition['external_components'][0]['targets'].append('bridge_in2')
    fronts, counts = ['bridge_in', 'bridge_in2'], [(1, 64), (1, 64)]
    load('cache_cross', incoming, fronts, counts)
    load('cache_shared_back', incoming, fronts, counts, '128 MB/s')
    load('cache_shared_half', incoming, fronts, counts, '64 MB/s', expect=1)
    load('cache_shared_partial', incoming, fronts, counts, '128 MB/s', unknown_fronts=fronts[1:])
    load('cache_shared_partial_short', incoming, fronts, counts, '128 MB/s', expect=1,
         unknown_fronts=fronts[1:], writes_rate='32 MB/s', required_in_error='at least 64000000')
    load('cache_shared_unknown', incoming, fronts, counts, unknown_fronts=fronts)
    print('PASS cache port packet counts, write bytes and fill rates')


def regular_cases(cli, work):
    """Check the permitted lengths and enumerate the aligned starts independently."""
    fixture = Path(__file__).resolve().parents[1] / 'examples/link_loads/wide.yaml'
    definition = block_yaml.load(fixture)
    source_port, = definition['initiators']
    source_port.update(protocol='axi5', axi5={'regular_only': True})
    source = work / 'regular.yaml'
    source.write_text(json.dumps(definition))
    generated = work / 'regular_network'
    run([cli, 'generate', source, '--out-dir', generated, '--path-report'])
    top = 'nocloom_' + definition['name']
    network = Network(definition, json.loads((generated / f'{top}.path_report.json').read_text()),
                      json.loads((generated / f'{top}.map.json').read_text()))

    reports = {}
    for label, size, step, base, span, diagnostic in (
            ('three_beats', 24, 8, 0, 256, 'NCL_TRAFFIC_UNSUPPORTED'),
            ('thirty_two_beats', 256, 8, 0, 256, 'NCL_TRAFFIC_UNSUPPORTED'),
            ('no_regular_start', 64, 8, 8, 64, 'NCL_TRAFFIC_ADDRESS'),
            ('aligned', 64, 64, 0, 256, None),
            ('filter_starts', 64, 8, 0, 256, None),
            ('sixteen_beats', 128, 8, 0, 256, None)):
        matrix = dict(traffic_version=1, flows=[
            dict(name='stores', initiator='cpu', direction='write', rate='100 M/s',
                 bytes=size, alignment=step, addresses=[dict(base=base, size=span)])],
            clocks=[dict(clock_domain='main', period_ps=1000)])
        path = work / f'{label}.traffic.yaml'
        path.write_text(json.dumps(matrix))
        output = work / label
        loads = [cli, 'loads', str(source), '--traffic', str(path), '--out-dir', str(output),
                 '--contributor-limit', '0']
        validate = [cli, 'validate', str(source), '--traffic', str(path)]
        if diagnostic:
            try:
                report(network, matrix, top)
            except ValueError as error:
                assert str(error) == diagnostic
            else:
                raise AssertionError(f'the model accepted {label}')
            rejected = [subprocess.run(command, capture_output=True, text=True, timeout=60)
                        for command in (loads, validate)]
            assert all(item.returncode == 1 and diagnostic in item.stderr for item in rejected)
            assert rejected[0].stderr == rejected[1].stderr and not list(output.glob('*'))
        else:
            run(loads)
            run(validate)
            actual = json.loads((output / f'{top}.link_loads.json').read_text())
            del actual['_license']
            expected = json.loads(json.dumps(report(network, matrix, top)))
            assert actual == expected, label
            check_csv(output / f'{top}.link_loads.csv', expected)
            reports[label] = actual
    assert reports['filter_starts'] == reports['aligned']
    print('PASS regular AXI5 beat counts, aligned starts and load values')


def check_matrix(item):
    index, work, cli, path, top, network, matrix = item
    stem = work / f'matrix{index}'
    stem.with_suffix('.traffic.yaml').write_text(json.dumps(matrix, indent=1) + '\n')
    run([cli, 'loads', path, '--traffic', stem.with_suffix('.traffic.yaml'), '--out-dir',
         stem, '--contributor-limit', '0'])
    actual = json.loads((stem / f'{top}.link_loads.json').read_text())
    del actual['_license']
    expected = json.loads(json.dumps(report(network, matrix, top)))
    if actual != expected:
        (stem / 'expected.json').write_text(json.dumps(expected, indent=1, sort_keys=True))
        (stem / 'actual.json').write_text(json.dumps(actual, indent=1, sort_keys=True))
        return 0, 0, f'MISMATCH matrix {index} of {path}: see {stem}/expected.json and actual.json'
    check_csv(stem / f'{top}.link_loads.csv', expected)
    serialized = json.dumps(expected)
    return serialized.count('"bounded"'), serialized.count('"unknown"'), None


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--cli', required=True)
    p.add_argument('--work', required=True)
    p.add_argument('--jobs', type=int, default=1)
    p.add_argument('--count', type=int, default=200)
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('definitions', nargs='+')
    args = p.parse_args()
    if args.jobs < 1:
        p.error('--jobs must be positive')
    root = Path(args.work)
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=root))
    cache_cases(args.cli, work)
    regular_cases(args.cli, work)
    rng = random.Random(args.seed)
    networks = []
    for k, path in enumerate(args.definitions):
        generated = work / f'generated{k}'
        run([args.cli, 'generate', path, '--out-dir', generated, '--path-report'])
        definition = block_yaml.load(path)
        top = 'nocloom_' + definition['name']
        networks.append((path, definition, top, Network(
            definition, json.loads((generated / f'{top}.path_report.json').read_text()),
            json.loads((generated / f'{top}.map.json').read_text()))))
    matrices = ((index, work, args.cli, path, top, network, random_matrix(rng, definition))
                for index, (path, definition, top, network) in
                enumerate(itertools.islice(itertools.cycle(networks), args.count)))
    bounded_values = unknown_values = 0
    if args.jobs == 1:
        results = list(map(check_matrix, matrices))
    else:
        # spawn needs no socket under TMPDIR, so a long TMPDIR stays valid.
        with ProcessPoolExecutor(max_workers=args.jobs,
                                 mp_context=multiprocessing.get_context('spawn')) as workers:
            results = list(workers.map(check_matrix, matrices))
    for bounded, unknown_count, mismatch in results:
        if mismatch:
            print(mismatch)
            return 1
        bounded_values += bounded
        unknown_values += unknown_count
    assert bounded_values and unknown_values, (bounded_values, unknown_values)
    print(f'PASS {args.count} matrices on {len(networks)} definitions, {bounded_values} bounded '
          f'and {unknown_values} unknown values')
    return 0


if __name__ == '__main__':
    sys.exit(main())
