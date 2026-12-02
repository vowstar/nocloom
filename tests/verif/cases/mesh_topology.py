"""Four corner AXI4 sources and nine AXI4 targets in a 3 by 3 mesh.

Every admitted pair runs writes and reads, including four diagonal directions
and local routes. All four sources queue bursts before any completion wait.
Then every corner sends long bursts to the opposite corner and to the two
cells beside it, all at once, under random ready stalls at both ends. These
routes turn, and in each graph they cross each other in both directions.
The checker judges target bytes, addresses, IDs, response data and completion.

Parameters: order, the route orders of the helper (REQUEST,RESPONSE, each xy
or yx), and cdc=1 when column 2 runs in clock domain side.
"""
from pathlib import Path
import sys

from nlverif import config as nlconfig

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from run_mesh_topology import order_suffix  # noqa: E402

PARAMS = globals().get('PARAMS', {})
ORDER = PARAMS.get('order', 'xy,xy')
CDC = PARAMS.get('cdc', '0') == '1'
SOURCES = ('i00', 'i02', 'i20', 'i22')
TARGETS = tuple(f't{r}{c}' for r in range(3) for c in range(3))
# Opposite corner and the two cells next to it: each route turns once.
DIAGONAL = {s: (f't{2 - int(s[1])}{2 - int(s[2])}', f't1{2 - int(s[2])}', f't{2 - int(s[1])}1')
            for s in SOURCES}
# Independent address and connectivity oracle. The DUT comes from the C++ helper.
CONFIG = dict(
    schema_version=10,
    initiators=[dict(name=n, protocol='axi4', data_width=32, id_width=2) for n in SOURCES],
    targets=[dict(name=n, protocol='axi4', data_width=32, id_width=4,
                  attributes='amba', mappings=[dict(base=str(k * 4096), size='4096')])
             for k, n in enumerate(TARGETS)],
    connectivity='all')


def wrong_read_data(rtl, mapping):
    return [(r'^(\s*assign nl_i_i00_rdata = )[^;]+;', r"\g<1>32'd0;", 1)]


def clock(name):
    return 'side' if CDC and name[2] == '2' else 'main'


SUFFIX = order_suffix(ORDER)
CASE = dict(
    name='mesh_topology' + SUFFIX + ('_cdc' if CDC else ''),
    contracts=['AXI.ROUTE.LOCAL_OFFSET', 'AXI.W.UNSTROBED_ZERO'],
    dut=dict(source='generated', dir=PARAMS.get('generated')),
    bfms=[dict(name=n, kind='axi_master', endpoint=f'initiator:{n}', clock=clock(n))
          for n in SOURCES]
    + [dict(name=n, kind='axi_slave', endpoint=f'target:{n}', salt=k + 1, clock=clock(n))
       for k, n in enumerate(TARGETS)],
    clocks=dict(main=10.0, side=7.0) if CDC else dict(main=10.0),
    model=dict(routes=nlconfig.routes(CONFIG), keeps_decerr=nlconfig.keeps_decerr(CONFIG),
               targets=nlconfig.targets(CONFIG, cache='amba', prot=True)),
    max_cycles=80000,
    faults=[dict(id='zero_read_data', op='text', subs=wrong_read_data,
                 contract='AXI.ROUTE.LOCAL_OFFSET', expect=['SOURCE_R_DATA'])])


def scenario(t, seed):
    t.reset(4)
    t.delay(2)
    for n in TARGETS:
        t.ready(n, 'w', 'modulo', 3, 1)
        t.set(n, 'b_lat', 5)
        t.set(n, 'r_lat', 5)
    for k, target in enumerate(TARGETS):
        t.set(target, 'gate_b', 0)
        for s, source in enumerate(SOURCES):
            # Disjoint bytes keep concurrent writes independent.
            t.write(source, k * 4096 + s * 256, beats=4, id=(s + k) % 4,
                    cache=3, prot=0, strobe='sparse')
        for source in SOURCES:
            t.wait(source, 'aw', '==', k + 1, limit=4000, label='MESH_CONCURRENT_AW')
            t.expect_now(source, 'b', '==', k, 'MESH_RESPONSES_HELD')
        t.set(target, 'gate_b', 1)
        t.drain(limit=4000, label='MESH_WRITES')
        for s, source in enumerate(SOURCES):
            t.read(source, k * 4096 + s * 256, beats=4, id=(s + k) % 4, cache=3)
        t.drain(limit=4000, label='MESH_READS')
    # Crossing diagonal bursts: all queued before any wait, random stalls at both ends.
    for n in SOURCES:
        t.ready(n, 'b', 'random', 55)
        t.ready(n, 'r', 'random', 55)
    for n in TARGETS:
        for channel in ('aw', 'w', 'ar'):
            t.ready(n, channel, 'random', 60)
    for s, source in enumerate(SOURCES):
        for j, target in enumerate(DIAGONAL[source]):
            t.write(source, TARGETS.index(target) * 4096 + 2048 + s * 256, beats=16,
                    id=(s + j) % 4, cache=3, prot=0, strobe='sparse')
    t.drain(limit=20000, label='MESH_DIAGONAL_WRITES')
    for s, source in enumerate(SOURCES):
        for j, target in enumerate(DIAGONAL[source]):
            t.read(source, TARGETS.index(target) * 4096 + 2048 + s * 256, beats=16,
                   id=(s + j) % 4, cache=3)
    t.drain(limit=20000, label='MESH_DIAGONAL_READS')
    t.end()
