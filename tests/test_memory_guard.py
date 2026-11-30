"""A glitched memory reading must neither kill a search nor make the server refuse the release."""

import subprocess
import sys
import time
from types import SimpleNamespace

import psutil
import pytest

from tilingvol.client import memory_guard
from tilingvol.client.api import ApiClient
from tilingvol.shared.protocol import (
    MAX_PEAK_RAM_MB,
    RELEASE_MEMORY,
    Job,
    ResultSubmission,
    Stage,
)

GLITCH_BYTES = (
    117449263 * memory_guard.MB
)  # what a volunteer's Windows machine reported


class FakeProcess:
    pid = 0  # the kernel: macOS never lets a user read its footprint, so the fake numbers count

    def __init__(self, private: int, rss: int) -> None:
        self.info = SimpleNamespace(private=private, rss=rss)

    def memory_info(self) -> SimpleNamespace:
        return self.info


def test_impossible_private_reading_falls_back_to_resident():
    process = FakeProcess(GLITCH_BYTES, 500 * memory_guard.MB)
    assert memory_guard.process_memory_mb(process) == 500


def test_impossible_reading_never_kills():
    verdict = memory_guard.check(FakeProcess(GLITCH_BYTES, GLITCH_BYTES), cap_mb=9216)
    assert verdict.used_mb is None
    assert not verdict.kill or "free" in verdict.reason


def test_real_reading_over_the_cap_kills(monkeypatch):
    # 9000 MB must count as believable even on a runner with less RAM plus swap than that
    monkeypatch.setattr(memory_guard, "possible_memory_mb", lambda: 64 * 1024)
    verdict = memory_guard.check(FakeProcess(9000 * memory_guard.MB, 0), cap_mb=9216)
    assert verdict.kill and verdict.used_mb == 9000


def test_real_process_reading_is_believable():
    used = memory_guard.process_memory_mb(psutil.Process())
    assert used is not None and 0 < used <= memory_guard.possible_memory_mb()


@pytest.mark.skipif(sys.platform != "darwin", reason="macOS footprint")
def test_macos_reads_the_footprint_of_a_child(monkeypatch):
    """psutil's USS needs task_for_pid, which macOS denies for the solver; the footprint must really be
    read, without falling back to resident memory."""
    monkeypatch.setattr(
        psutil.Process, "memory_info", lambda self: pytest.fail("fell back to rss")
    )
    code = "x = b'a' * (300 << 20); print('ready', flush=True); input()"
    child = subprocess.Popen(
        [sys.executable, "-c", code], stdin=subprocess.PIPE, stdout=subprocess.PIPE
    )
    try:
        assert child.stdout.readline().strip() == b"ready"
        process = psutil.Process(child.pid)
        assert 300 <= memory_guard.process_memory_mb(process) < 400
        verdict = memory_guard.check(process, cap_mb=256)
        assert verdict.kill and verdict.used_mb >= 300
    finally:
        child.kill()
        child.communicate()


@pytest.mark.skipif(sys.platform != "darwin", reason="macOS footprint")
def test_macos_footprint_beyond_ram_and_swap_still_kills(monkeypatch):
    huge = (memory_guard.possible_memory_mb() + 1) * memory_guard.MB
    monkeypatch.setattr(memory_guard, "phys_footprint_bytes", lambda pid: huge)
    verdict = memory_guard.check(FakeProcess(0, 10 * memory_guard.MB), cap_mb=9216)
    assert verdict.kill and "close to" in verdict.reason


def test_a_process_that_is_gone_is_reported_as_gone():
    child = subprocess.Popen([sys.executable, "-c", "pass"])
    process = psutil.Process(child.pid)
    child.wait()
    time.sleep(0.1)
    with pytest.raises(psutil.NoSuchProcess):
        memory_guard.process_memory_mb(process)


def test_submission_clamps_peak_ram():
    submission = ResultSubmission(
        "0" * 32, "1" * 32, "n", "impossible", 0, 1.0, 117449263, "s", "t", "0"
    )
    assert submission.to_dict()["peak_ram_mb"] == MAX_PEAK_RAM_MB


def test_release_clamps_peak_ram(monkeypatch):
    sent = []
    client = ApiClient("http://127.0.0.1:1")
    monkeypatch.setattr(client, "_post", lambda path, body: sent.append(body))
    job = Job(
        "0" * 32, "1" * 32, "gun", 200, 220, (Stage(0, False, 600.0),), 1, 0, "t", 60.0
    )
    client.release(job, RELEASE_MEMORY, 117449263)
    assert sent[0]["peak_ram_mb"] == MAX_PEAK_RAM_MB
