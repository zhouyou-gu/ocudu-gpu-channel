"""Paths shared by the host and the warehouse suite's RTX container."""

import os
from pathlib import Path

BASE = Path(__file__).resolve().parent
WORKSPACE = Path(os.environ.get("WAREHOUSE_WORKSPACE", Path.home() / "ocudu-work")).expanduser().resolve()
ROBOT_PY = str(WORKSPACE / "venvs/robot/bin/python")


def docker_workspace_args() -> list[str]:
    """Keep script, dependency and output paths identical inside Docker."""
    native = WORKSPACE / "ocudu-native-workspace"
    target = os.environ.get("WAREHOUSE_NATIVE_MOUNT", "/opt/ocudu-native-workspace")
    conda = Path.home() / "miniconda3"
    args = ["-e", f"WAREHOUSE_WORKSPACE={WORKSPACE}", "-v", f"{WORKSPACE}:{WORKSPACE}"]
    if not BASE.is_relative_to(WORKSPACE):
        args.extend(["-v", f"{BASE}:{BASE}"])
    if native != Path(target):
        args.extend(["-v", f"{native}:{target}"])
    args.extend(["-v", f"{conda}:{conda}:ro"])
    return args
