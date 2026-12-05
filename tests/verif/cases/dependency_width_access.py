"""Multiple outstanding writes through a clamp and mixed traffic through a split upsize."""
from pathlib import Path

from nlverif import config as nlconfig


WRITE_ONLY = globals().get('PARAMS', {}).get('mode') == 'write_only'
WIDTH_IN, WIDTH_OUT = (64, 32) if WRITE_ONLY else (32, 64)
WINDOW = 4096
DATA = Path(__file__).resolve().parents[2] / 'data'
INPUT = (DATA / 'dependency_access/write_only_axi4.yaml' if WRITE_ONLY
         else DATA / 'dependency_cone/separate_upsize_contexts.yaml')
CONFIG = dict(
    schema_version=10,
    initiators=[dict(name=f's{i}', protocol='axi4', data_width=WIDTH_IN) for i in range(2)],
    targets=[dict(name=f't{i}', protocol='axi4', data_width=WIDTH_OUT,
                  mappings=[dict(base=i * WINDOW, size=WINDOW)]) for i in range(2)],
    connectivity='all',
)
CASE = dict(
    name='dependency_width_access',
    contracts=['AXI.ROUTE.LOCAL_OFFSET', 'AXI.W.UNSTROBED_ZERO'],
    dut=dict(source='cli', path=INPUT),
    bfms=[dict(name=f's{i}', kind='axi_master', endpoint=f'initiator:s{i}') for i in range(2)]
    + [dict(name=f't{i}', kind='axi_slave', endpoint=f'target:t{i}', salt=i + 1) for i in range(2)],
    clocks=dict(main=10.0),
    model=dict(routes=nlconfig.routes(CONFIG), keeps_decerr=True,
               targets=nlconfig.targets(CONFIG, cache='amba', prot=True)),
    max_cycles=10000,
)


def scenario(t, seed):
    t.reset(8)
    for i in range(2):
        t.set(f't{i}', 'r_lat', 5 + i)
        t.set(f't{i}', 'b_lat', 11 + i)
        t.ready(f't{i}', 'w', 'modulo', 3, 1)
    for i in range(2):
        t.ready(f's{i}', 'b', 'never')
        if not WRITE_ONLY:
            t.ready(f's{i}', 'r', 'never')
        for seq in range(2):
            base = (seq ^ i) * WINDOW + i * 512
            t.write(f's{i}', base, beats=16, id=seq, cache=3, strobe='sparse')
            if not WRITE_ONLY:
                t.read(f's{i}', base + 2048, beats=16, id=seq + 2, cache=3)
    if not WRITE_ONLY:
        t.wait('s0', 'rvalid', '==', 1, label='UPSIZED_READ_WAITING')
        t.delay(64)
        t.expect_now('s0', 'r', '==', 0, 'UPSIZED_READ_NOT_CONSUMED')
        t.ready('s0', 'r', 'random', 60)
        t.ready('s1', 'r', 'random', 55)
    t.wait('s0', 'bvalid', '==', 1, label='WIDTH_CONVERTED_WRITE_WAITING')
    t.delay(64)
    t.expect_now('s0', 'b', '==', 0, 'WIDTH_CONVERTED_WRITE_NOT_CONSUMED')
    t.ready('s0', 'b', 'random', 60)
    t.ready('s1', 'b', 'random', 55)
    t.drain(limit=6000, label='WIDTH_CONVERTED_TRANSACTIONS')
    t.end()
