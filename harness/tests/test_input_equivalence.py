"""Only B skips corrections. A sends small stick changes, then presses outside the dead zone.
Check every confirmed frame against A, which still rolls back as before."""

from __future__ import annotations

from typing import Callable

import pytest

from ppharness import crossplay
from ppharness.client import PadInput
from ppharness.instance import DolphinInstance
from ppharness.netsim import LinkProfile
from test_online_game import (_confirmed_checksums, _connected_direct, _p2p_through_netsim,
                              backend, online_set)  # noqa: F401

pytestmark = [pytest.mark.dolphin, pytest.mark.server, pytest.mark.gpu]


def _play(backend, dolphin: Callable[..., DolphinInstance], gpu_backend: str, name: str,
          *, history: bool = False) -> None:
    sims, inis = _p2p_through_netsim(LinkProfile(latency_ms=32, jitter_ms=2))
    try:
        key = "PPR_GPRB_INPUT_EQUIVALENCE"
        repair = "PPR_GPRB_CONTROLLER_HISTORY"
        env = ({key: "0", repair: "0"}, {key: "1", repair: "1" if history else "0"})
        a, b, _, _ = _connected_direct(backend, dolphin, gpu_backend, name, ("exact", "trim"),
                                       inst_names=(f"{name}-a", f"{name}-b"), stocks=99,
                                       dolphin_ini=inis, env=env)
        online_set.wait(lambda: all(online_set.gstatus(g.c)["phase"] == "running" for g in (a, b)),
                        240, "both players in the match")
        # Keep switching between neutral values, with occasional left and right inputs
        # followed by a return to neutral. Those corrections must still run.
        script = [PadInput(main=(x, 128), hold=2) for x in (110, 146, 112, 144, 40, 128, 216, 128)]
        if history:
            # Vary Y beyond the dead zone but below tap jump, then force a real correction.
            script += [PadInput(main=(128, y), hold=2) for y in (160, 165, 160, 165, 128, 40, 128)]
        a.c.pad_script(a.pad, script * 100)
        start = online_set.gstatus(b.c)["current_frame"]
        online_set.wait(lambda: online_set.gstatus(b.c)["current_frame"] >= start + 900,
                        120, "900 more frames")
        control, checked = (online_set.gstatus(g.c) for g in (a, b))
        compared = _confirmed_checksums(a, b)
        assert control["resimulations_skipped"] == 0
        assert checked["resimulations_skipped"] > 0, checked
        assert (checked["extra_resimulations_skipped"] > 0) == history, checked
        assert checked["frames_resimulated"] > 0, checked
        assert compared["compared"] > 800 and compared["mismatches"] == 0, compared
        for g in (a, b):
            g.c.mm_cancel()
    finally:
        for sim in sims:
            sim.stop()


def test_equivalent_inputs(backend, dolphin, gpu_backend) -> None:
    _play(backend, dolphin, gpu_backend, "equivalent")


def test_controller_history(backend, dolphin, gpu_backend) -> None:
    _play(backend, dolphin, gpu_backend, "controller-history", history=True)


@crossplay.VARIANTS
def test_equivalent_inputs_crossplay(variant, backend, dolphin, gpu_backend, monkeypatch) -> None:
    crossplay.run(variant, "b$", "[ab]$", monkeypatch, backend, dolphin,
                  lambda factory: _play(backend, factory, gpu_backend, f"equivalent-{variant}"),
                  game_reports=False)
