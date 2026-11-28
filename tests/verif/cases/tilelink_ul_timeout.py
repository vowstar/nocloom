"""A single TileLink initiator and a target with a short watchdog."""

from pathlib import Path
import runpy

CASE = dict(contracts=["TL.ACCESS"])


def configuration(capacity):
    cfg = runpy.run_path(str(Path(__file__).with_name("config_tilelink.py")))["BASE"]
    cfg["targets"][0].update(max_outstanding=capacity, timeout={"cycles": 16})
    cfg["initiators"][0]["max_outstanding"] = 1
    return cfg
