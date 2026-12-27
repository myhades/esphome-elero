"""Check release grouping without calling GitHub."""

import runpy
from pathlib import Path

import pytest

release = runpy.run_path(str(Path(__file__).resolve().parents[1] / ".github/scripts/release_notes.py"))


def test_sections():
    assert release["sections"](
        ["fix(radio): tune reception", "feat: check status", "ci: publish", "build: bump component version to 0.1.1"],
        "0.1.1",
    ) == [
        "## New\n\n- feat: check status",
        "## Fixes\n\n- fix(radio): tune reception",
        "## Maintenance\n\n- ci: publish",
    ]


@pytest.mark.parametrize("target", ["0.1.0", "0.0.9", "0.1.1-rc.1", "v0.1.1"])
def test_reject_invalid_target(target):
    with pytest.raises(SystemExit):
        release["notes"]("v0.1.0", target)
