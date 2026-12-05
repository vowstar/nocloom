"""Concurrent AXI4 bursts through the dependency matrix networks."""
from pathlib import Path

from nlverif import config as nlconfig


CELLS = tuple(f'{r}{c}' for r in range(4) for c in range(4))
SOURCES = tuple('s' + cell for cell in CELLS)
TARGETS = tuple('t' + cell for cell in CELLS)
WINDOW = 4096
MESH = globals().get('PARAMS', {}).get('mesh', 'mesh_xy_all')
COMBINED = MESH == 'mesh_xy_all'
BEATS = 128 if COMBINED else 32
CONFIG = dict(
    schema_version=10,
    initiators=[dict(name=name, protocol='axi4', data_width=32) for name in SOURCES],
    targets=[dict(name=name, protocol='axi4', data_width=32,
                  mappings=[dict(base=index * WINDOW, size=WINDOW)])
             for index, name in enumerate(TARGETS)],
    connectivity='all',
)

CASE = dict(
    name='dependency_matrix_transactions',
    contracts=['AXI.ROUTE.LOCAL_OFFSET', 'AXI.W.UNSTROBED_ZERO'],
    dut=dict(source='cli', path=Path(__file__).resolve().parents[2]
             / 'data/dependency_matrix' / f'{MESH}.yaml'),
    bfms=[dict(name=name, kind='axi_master', endpoint=f'initiator:{name}') for name in SOURCES]
    + [dict(name=name, kind='axi_slave', endpoint=f'target:{name}', salt=index + 1)
       for index, name in enumerate(TARGETS)],
    clocks=dict(main=10.0, other=7.0) if COMBINED else dict(main=10.0),
    model=dict(routes=nlconfig.routes(CONFIG), keeps_decerr=True,
               targets=nlconfig.targets(CONFIG, cache='amba', prot=True)),
    max_cycles=40000,
)


def scenario(t, seed):
    t.reset(8)
    for k, name in enumerate(TARGETS):
        t.set(name, 'r_lat', 5 + k)
        t.set(name, 'b_lat', 11 + k)
        t.ready(name, 'ar', 'modulo', 5, 2)
        t.ready(name, 'w', 'modulo', 3, 1)
    for name in SOURCES:
        t.ready(name, 'r', 'random', 55)
        t.ready(name, 'b', 'random', 60)
    t.ready('s00', 'r', 'never')
    t.ready('s00', 'b', 'never')
    for k, name in enumerate(SOURCES):
        # A permutation with two-axis routes, including the 16-byte pair s00 -> t11.
        base = (k ^ 5) * WINDOW
        t.write(name, base, beats=BEATS, id=k % 4, cache=3, strobe='sparse')
        t.read(name, base + 2048, beats=BEATS, id=(k + 1) % 4, cache=3)
    t.wait('s00', 'rvalid', '==', 1, limit=12000, label='MATRIX_READ_VALID_STALLED')
    t.delay(64)
    t.expect_now('s00', 'r', '==', 0, 'MATRIX_READ_NOT_CONSUMED')
    t.ready('s00', 'r', 'random', 55)
    t.wait('s00', 'bvalid', '==', 1, limit=12000, label='MATRIX_WRITE_VALID_STALLED')
    t.delay(64)
    t.expect_now('s00', 'b', '==', 0, 'MATRIX_WRITE_NOT_CONSUMED')
    t.ready('s00', 'b', 'random', 60)
    t.drain(limit=12000, label='MATRIX_CONCURRENT_BURSTS')
    if COMBINED:
        for channel in ('aw', 'ar'):
            t.expect_now('t11', channel, '==', BEATS * 4 // 16, 'MATRIX_PACKET_CUTS')

    # Multiple routes contend for one target. Keep each burst in its own byte range.
    for k, name in enumerate(('s00', 's03', 's12', 's33')):
        base = TARGETS.index('t11') * WINDOW + k * BEATS * 4
        t.write(name, base, beats=BEATS, id=2, cache=3, strobe='sparse')
        t.read(name, base + 2048, beats=BEATS, id=3, cache=3)
    t.drain(limit=16000, label='MATRIX_SHARED_TARGET')
    t.end()
