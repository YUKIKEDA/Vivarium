"""Automatic 2-stage connection discovery (environment variables -> live session JSON files)."""

from __future__ import annotations

import ctypes
import getpass
import json
import os
import tempfile
from dataclasses import dataclass
from pathlib import Path

from ._errors import VivariumDiscoveryError


@dataclass(frozen=True, slots=True)
class SessionRecord:
    """Metadata describing a running Vivarium host instance discovered on the local machine."""

    pid: int
    instance_id: str
    package_name: str
    transport: str
    endpoint: str
    token: str
    window_title: str | None
    started_at_utc: str


def is_pid_alive(pid: int) -> bool:
    """Checks whether an OS process with ``pid`` is currently alive without sending signals."""
    if pid <= 0:
        return False

    if os.name == "nt":
        kernel32 = ctypes.windll.kernel32  # type: ignore[attr-defined]
        process_query_limited_info = 0x1000
        still_active = 259
        handle = kernel32.OpenProcess(process_query_limited_info, False, pid)
        if not handle:
            return False
        try:
            exit_code = ctypes.c_ulong(0)
            ok = kernel32.GetExitCodeProcess(handle, ctypes.byref(exit_code))
            return bool(ok and exit_code.value == still_active)
        finally:
            kernel32.CloseHandle(handle)

    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def get_session_directory(
    app_folder_name: str,
    *,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> Path:
    """Resolves the per-user session discovery directory matching ``VivariumSessionRegistry``."""
    if session_base_dir is not None:
        return Path(session_base_dir) / app_folder_name / "sessions"

    if os.name == "nt":
        local_app_data = os.environ.get("LOCALAPPDATA") or str(Path.home() / "AppData" / "Local")
        return Path(local_app_data) / app_folder_name / "sessions"

    xdg = os.environ.get("XDG_RUNTIME_DIR")
    if xdg:
        return Path(xdg) / app_folder_name / "sessions"

    user = os.environ.get("USER") or getpass.getuser()
    return Path(tempfile.gettempdir()) / f"vivarium-{user}" / app_folder_name / "sessions"


def discover_sessions(
    app_folder_name: str,
    *,
    pid: int | None = None,
    window_title: str | None = None,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> list[SessionRecord]:
    """Returns live host sessions sorted from most recently started to oldest."""
    session_dir = get_session_directory(app_folder_name, session_base_dir=session_base_dir)
    if not session_dir.is_dir():
        return []

    records: list[SessionRecord] = []
    for file_path in session_dir.glob("*.json"):
        try:
            raw = json.loads(file_path.read_text(encoding="utf-8"))
            if not isinstance(raw, dict):
                continue
            rec_pid = int(raw["pid"])
            if not is_pid_alive(rec_pid):
                continue
            if pid is not None and rec_pid != pid:
                continue
            rec_title = raw.get("windowTitle")
            if window_title is not None and (
                rec_title is None or window_title not in str(rec_title)
            ):
                continue
            records.append(
                SessionRecord(
                    pid=rec_pid,
                    instance_id=str(raw.get("instanceId", "")),
                    package_name=str(raw.get("packageName", "")),
                    transport=str(raw.get("transport", "")),
                    endpoint=str(raw["endpoint"]),
                    token=str(raw["token"]),
                    window_title=str(rec_title) if rec_title is not None else None,
                    started_at_utc=str(raw.get("startedAtUtc", "")),
                )
            )
        except (OSError, ValueError, KeyError):
            continue

    records.sort(key=lambda r: r.started_at_utc, reverse=True)
    return records


def resolve_connection(
    env_prefix: str,
    app_folder_name: str,
    *,
    endpoint: str | None = None,
    token: str | None = None,
    pid: int | None = None,
    window_title: str | None = None,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> tuple[str, str]:
    """
    Resolves ``(mode_or_endpoint, token)`` using explicit arguments, injected environment variables,
    or live session discovery files.

    Returns ``("stdio", token)`` when ``<ENV_PREFIX>_STDIO=1`` is active.
    """
    if endpoint is not None and token is not None:
        return endpoint, token

    if pid is None and window_title is None and session_base_dir is None:
        env_token = token or os.environ.get(f"{env_prefix}_TOKEN", "")
        if os.environ.get(f"{env_prefix}_STDIO") == "1":
            return "stdio", env_token
        env_pipe = endpoint or os.environ.get(f"{env_prefix}_PIPE")
        if env_pipe and env_token:
            return env_pipe, env_token

    sessions = discover_sessions(
        app_folder_name,
        pid=pid,
        window_title=window_title,
        session_base_dir=session_base_dir,
    )
    if not sessions:
        filters: list[str] = []
        if pid is not None:
            filters.append(f"pid={pid}")
        if window_title is not None:
            filters.append(f"window_title={window_title!r}")
        filter_desc = f" matching ({', '.join(filters)})" if filters else ""
        raise VivariumDiscoveryError(
            f"No running '{app_folder_name}' Vivarium host session found{filter_desc}."
        )

    chosen = sessions[0]
    return chosen.endpoint, chosen.token
