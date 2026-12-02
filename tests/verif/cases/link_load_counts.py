"""Link load report against handshake counts of the generated network.

The scenario issues every start address of every flow of a traffic matrix the
same number of times. Probes on the acquire and release nets of every link
stage count the transfers at each link position. The count at a position must
equal the transfers that the report gives for the issued transactions. With
gaps=1 the target pauses read data and fails one beat, and each count must lie
in the bounds of the report.

Parameters: generated (the directory of the generated network with its path
report), definition and traffic (the YAML files), report (the link load JSON
with every contributor) and gaps.
"""
from fractions import Fraction
import json
from pathlib import Path

import block_yaml
from nlverif import config as nlconfig

PARAMS = globals().get('PARAMS', {})
GAPS = PARAMS.get('gaps', '0') == '1'
REPEAT = int(PARAMS.get('repeat', '1'))
CONFIG = block_yaml.load(PARAMS['definition']) if 'definition' in PARAMS else None
TRAFFIC = block_yaml.load(PARAMS['traffic']) if 'traffic' in PARAMS else None
PAGE = 4096


def whole(value):
    return int(str(value).replace('_', ''), 0)


def starts_of(flow):
    """Every start address of a flow: independent of the generator's expansion."""
    assert len(flow['addresses']) == 1, 'ONE_RANGE'
    base, size = whole(flow['addresses'][0]['base']), whole(flow['addresses'][0]['size'])
    step, length = whole(flow['alignment']), whole(flow['bytes'])
    return [a for a in range(base, base + size - length + 1, step) if a % PAGE + length <= PAGE]


def stage_nets(mapping):
    """The acquire and release nets of every link stage, one probe group per clock domain."""
    ports = {d['clock_port']: d['name'] for d in CONFIG['clock_domains']}
    groups = {}
    for store in mapping['network']['storage']:
        name = store['resource']
        if not name.startswith(('pipeline/', 'adapter/', 'cut/')):
            continue
        for kind in ('acquire', 'release'):
            if store[kind] != 'value/0':
                groups.setdefault(ports[store['clock']], []).append(
                    [f'{name}:{kind}', 'nl_internal_v' + store[kind].removeprefix('value/'), 1])
    return [dict(name=domain, kind='storage', clock=domain, nets=nets)
            for domain, nets in sorted(groups.items())]


def net_counts(checker, events):
    """How many clock edges each probed net was high."""
    fields = {g['port']: [f for f, _ in g['fields']] for g in checker.bench['probes']}
    counts = {}
    for event in events:
        if event.get('k') != 'pr':
            continue
        value, names = int(event['x'], 16), fields[event['p']]
        for bit, name in enumerate(reversed(names)):
            counts[name] = counts.get(name, 0) + (value >> bit & 1)
    return counts


def position_counts(link, counts):
    """The counts that the stages next to each position of a link give, by (side, index)."""
    out, at = {}, ('sender', 0)
    crossed = False

    def note(place, value, trusted=True):
        if trusted:
            out.setdefault(place, set()).add(value)

    for stage in link['stages']:
        name, kind = stage['name'], stage['kind']
        if stage['side'] == 'receiver' and at[0] == 'sender':
            if kind == 'crossing':
                note(at, counts[name + ':acquire'])
                at = ('receiver', 0)
                note(at, counts[name + '/receive:release'])
                crossed = True
                continue
            # Without a crossing the last sender position and the first receiver position are
            # one wire.
            out[('receiver', 0)] = out.setdefault(at, set())
            at = ('receiver', 0)
        if kind == 'pipe':
            note(at, counts[name + ':acquire'])
            note(at, counts[name + ':release'])
            continue
        after = (at[0], at[1] + 1)
        if kind == 'serializer':
            note(at, counts[name + ':release'])
            note(after, counts[name + ':acquire'])
        else:
            # A gathering stage stores the words that do not end a transfer. A flush sends the
            # stored words without taking one, so the sum counts its input only without gaps.
            note(at, counts[name + ':acquire'] + counts[name + ':release'],
                 not (GAPS and link['graph'] == 'response'))
            note(after, counts[name + ':release'])
        at = after
    if at[0] == 'sender' and not crossed:
        out[('receiver', 0)] = out.setdefault(at, set())
    return out


def fraction(value):
    return Fraction(value)


def oracle(checker, events, sources, targets):
    report = json.loads(Path(PARAMS['report']).read_text())
    stages = {link['link']: link for link in json.loads(
        next(Path(PARAMS['generated']).glob('*.path_report.json')).read_text())['links']}
    counts = net_counts(checker, events)
    rates = {f['name']: fraction(f['transactions']['value']) for f in report['flows']}
    issued = {f['name']: REPEAT * len(starts_of(f)) for f in TRAFFIC['flows']}
    failures, checked, bounded = [], 0, 0
    for link in report['links']:
        seen = position_counts(stages[link['link']], counts)
        for position in link['positions']:
            place = (position['side'], position['index'])
            assert position['contributors_total'] == len(position['contributors'])
            low = high = Fraction(0)
            for c in position['contributors']:
                t = c['transfers']
                scale = issued[c['name']] / rates[c['name']]
                low += fraction(t['value'] if t['status'] == 'exact' else t['low']) * scale
                high += fraction(t['value'] if t['status'] == 'exact' else t['high']) * scale
            values = seen.get(place, set())
            where = f"{link['link']} {place[0]}/{place[1]}"
            if not values:
                failures.append(dict(what='UNCOVERED', where=where))
            for value in values:
                if not low <= value <= high:
                    failures.append(dict(what='COUNT', where=where, counted=value,
                                         low=str(low), high=str(high)))
            checked += 1
            bounded += low != high
    if GAPS != (bounded > 0):
        failures.append(dict(what='BOUNDS', bounded=bounded))
    Path(PARAMS['summary']).write_text(json.dumps(
        dict(positions=checked, bounded=bounded, failures=failures,
             transactions=sum(issued.values())), indent=1) + '\n')
    return failures


def clock_periods():
    """Bench clock periods in ns. The counts do not depend on them."""
    known = [d['period_ps'] for d in CONFIG['clock_domains'] if 'period_ps' in d]
    scale = min(known) if known else 1000
    return {d['name']: 10.0 * d.get('period_ps', scale) / scale for d in CONFIG['clock_domains']}


CASE = dict(name='link_load_counts', contracts=['AXI.ROUTE.LOCAL_OFFSET'])
if CONFIG is not None:
    CASE.update(
        name='link_load_counts_' + CONFIG['name'] + ('_gaps' if GAPS else ''),
        dut=dict(source='generated', dir=PARAMS.get('generated')),
        bfms=[dict(name=i['name'], kind='axi_master', endpoint='initiator:' + i['name'],
                   clock=i['clock_domain']) for i in CONFIG['initiators']]
        + [dict(name=t['name'], kind='axi_slave', endpoint='target:' + t['name'], salt=k + 1,
                clock=t['clock_domain']) for k, t in enumerate(CONFIG['targets'])],
        clocks=clock_periods(),
        model=dict(routes=nlconfig.routes(CONFIG), keeps_decerr=nlconfig.keeps_decerr(CONFIG),
                   targets=nlconfig.targets(CONFIG, cache='amba', prot=True)),
        map_probes=dict(groups=stage_nets), oracle=oracle, max_cycles=400000, faults=[])


def scenario(t, seed):
    t.reset(4)
    t.delay(2)
    if GAPS:
        for target in CONFIG['targets']:
            t.set(target['name'], 'r_rate', 55)
            t.set(target['name'], 'err_addr', 0x148)
            t.set(target['name'], 'err_on', 1)
    beat = {i['name']: i['data_width'] // 8 for i in CONFIG['initiators']}
    ids = {i['name']: 1 << i.get('id_width', 0) for i in CONFIG['initiators']}
    queue = []
    for flow in TRAFFIC['flows']:
        queue.append([(flow, a) for a in starts_of(flow)] * REPEAT)
    sent = 0
    while any(queue):
        for pending in queue:
            for flow, address in pending[:8]:
                source = flow['initiator']
                issue = t.read if flow['direction'] == 'read' else t.write
                issue(source, address, beats=whole(flow['bytes']) // beat[source],
                      id=sent % ids[source], cache=3)
                sent += 1
            del pending[:8]
        t.drain(limit=20000, label='LOAD_BATCH')
    t.end()
