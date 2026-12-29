"""Automatic 2-stage connection discovery (environment variables -> live session JSON files)."""

from __future__ import annotations

import ctypes
import getpass
import json
import os
import sys
import tempfile
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path

from ._errors import VivariumDiscoveryError

_PID_REUSE_GRACE_SECONDS = 5.0
_WINDOWS_EPOCH_DIFF_100NS = 116444736000000000


@dataclass(frozen=True, slots=True)
class SessionRecord:
    """Metadata describing a running Vivarium host instance discovered on the local machine.

    Attributes:
        pid: Operating system process ID of the host.
        instance_id: Unique session instance identifier.
        package_name: Generated Python SDK package name exposed by the host.
        transport: Transport mechanism name (``"named_pipe"`` or ``"unix_socket"``).
        endpoint: IPC endpoint path or Named Pipe name.
        token: Per-session authentication token.
        window_title: Optional host window title for disambiguating multiple instances.
        started_at_utc: ISO-8601 UTC timestamp when the host session started.
    """

    pid: int
    instance_id: str
    package_name: str
    transport: str
    endpoint: str
    token: str
    window_title: str | None
    started_at_utc: str


if sys.platform == "win32":

    class _FileTime(ctypes.Structure):
        _fields_ = [
            ("dwLowDateTime", ctypes.c_uint32),
            ("dwHighDateTime", ctypes.c_uint32),
        ]

    _KERNEL32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _KERNEL32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
    _KERNEL32.OpenProcess.restype = ctypes.c_void_p
    _KERNEL32.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ulong)]
    _KERNEL32.GetExitCodeProcess.restype = ctypes.c_int
    _KERNEL32.GetProcessTimes.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(_FileTime),
        ctypes.POINTER(_FileTime),
        ctypes.POINTER(_FileTime),
        ctypes.POINTER(_FileTime),
    ]
    _KERNEL32.GetProcessTimes.restype = ctypes.c_int
    _KERNEL32.CloseHandle.argtypes = [ctypes.c_void_p]
    _KERNEL32.CloseHandle.restype = ctypes.c_int

if sys.platform == "darwin":
    _PROC_PIDTBSDINFO = 3

    class _ProcBsdInfo(ctypes.Structure):
        _fields_ = [
            ("_pad0", ctypes.c_ubyte * 120),
            ("pbi_start_tvsec", ctypes.c_uint64),
            ("pbi_start_tvusec", ctypes.c_uint64),
        ]

    _LIBPROC = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)
    _LIBPROC.proc_pidinfo.argtypes = [
        ctypes.c_int,
        ctypes.c_int,
        ctypes.c_uint64,
        ctypes.POINTER(_ProcBsdInfo),
        ctypes.c_int,
    ]
    _LIBPROC.proc_pidinfo.restype = ctypes.c_int


def is_pid_alive(pid: int) -> bool:
    """Checks whether an OS process with ``pid`` is currently alive without sending signals.

    Args:
        pid: Process identifier to probe.

    Returns:
        ``True`` if the process appears alive, ``False`` otherwise.
    """
    if pid <= 0:
        return False

    if sys.platform == "win32":
        process_query_limited_info = 0x1000
        still_active = 259
        handle = _KERNEL32.OpenProcess(process_query_limited_info, False, pid)
        if not handle:
            return False
        try:
            exit_code = ctypes.c_ulong(0)
            ok = _KERNEL32.GetExitCodeProcess(handle, ctypes.byref(exit_code))
            return bool(ok and exit_code.value == still_active)
        finally:
            _KERNEL32.CloseHandle(handle)

    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def get_process_start_time_utc(pid: int) -> float | None:
    """Returns process start time as a UTC Unix timestamp, or ``None`` if unavailable.

    Args:
        pid: Process identifier to inspect.

    Returns:
        Unix timestamp in seconds since the epoch, or ``None`` if inaccessible.
    """
    if pid <= 0:
        return None

    if sys.platform == "win32":
        process_query_limited_info = 0x1000
        handle = _KERNEL32.OpenProcess(process_query_limited_info, False, pid)
        if not handle:
            return None
        try:
            creation = _FileTime()
            exit_ft = _FileTime()
            kernel_ft = _FileTime()
            user_ft = _FileTime()
            ok = _KERNEL32.GetProcessTimes(
                handle,
                ctypes.byref(creation),
                ctypes.byref(exit_ft),
                ctypes.byref(kernel_ft),
                ctypes.byref(user_ft),
            )
            if not ok:
                return None
            ticks = (creation.dwHighDateTime << 32) | creation.dwLowDateTime
            return (ticks - _WINDOWS_EPOCH_DIFF_100NS) / 10_000_000.0
        finally:
            _KERNEL32.CloseHandle(handle)

    if sys.platform.startswith("linux"):
        try:
            stat_text = Path(f"/proc/{pid}/stat").read_text(encoding="ascii")
            rparen = stat_text.rfind(")")
            if rparen < 0:
                return None
            fields = stat_text[rparen + 2 :].split()
            start_ticks = int(fields[19])
            clk_tck = os.sysconf("SC_CLK_TCK")
            boot_time = None
            for line in Path("/proc/stat").read_text(encoding="ascii").splitlines():
                if line.startswith("btime "):
                    boot_time = int(line.split()[1])
                    break
            if boot_time is None or clk_tck <= 0:
                return None
            return boot_time + (start_ticks / float(clk_tck))
        except (OSError, ValueError, IndexError):
            return None

    if sys.platform == "darwin":
        try:
            info = _ProcBsdInfo()
            info_size = ctypes.sizeof(info)
            ret = int(
                _LIBPROC.proc_pidinfo(pid, _PROC_PIDTBSDINFO, 0, ctypes.byref(info), info_size)
            )
            if ret != info_size or info.pbi_start_tvsec == 0:
                return None
            return float(info.pbi_start_tvsec) + (float(info.pbi_start_tvusec) / 1_000_000.0)
        except OSError:
            return None

    return None


def _parse_iso_utc(text: str) -> float | None:
    stripped = text.strip()
    if not stripped:
        return None
    try:
        dt = datetime.fromisoformat(stripped)
    except ValueError:
        return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=UTC)
    return dt.timestamp()


def get_session_directory(
    app_folder_name: str,
    *,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> Path:
    """Resolves the per-user session discovery directory matching ``VivariumSessionRegistry``.

    Args:
        app_folder_name: Application subdirectory name used for session discovery.
        session_base_dir: Optional root directory overriding the OS default location.

    Returns:
        Filesystem path to the ``sessions`` directory.
    """
    if session_base_dir is not None:
        return Path(session_base_dir) / app_folder_name / "sessions"

    if os.name == "nt":
        local_app_data = os.environ.get("LOCALAPPDATA") or str(Path.home() / "AppData" / "Local")
        return Path(local_app_data) / app_folder_name / "sessions"

    xdg = os.environ.get("XDG_RUNTIME_DIR")
    if xdg and Path(xdg).is_dir():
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
    """Returns live host sessions sorted from most recently started to oldest.

    Args:
        app_folder_name: Application subdirectory name used for session discovery.
        pid: Optional host process ID filter.
        window_title: Optional substring filter matched against the host window title.
        session_base_dir: Optional root directory overriding the OS default location.

    Returns:
        List of live :class:`SessionRecord` entries matching the given filters.
    """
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

            transport = str(raw.get("transport", ""))
            endpoint = str(raw["endpoint"])
            if (
                sys.platform != "win32"
                and transport == "unix_socket"
                and not Path(endpoint).exists()
            ):
                continue

            started_at_utc = str(raw.get("startedAtUtc", ""))
            started_ts = _parse_iso_utc(started_at_utc)
            if started_ts is not None:
                proc_start = get_process_start_time_utc(rec_pid)
                if proc_start is not None and proc_start > started_ts + _PID_REUSE_GRACE_SECONDS:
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
                    transport=transport,
                    endpoint=endpoint,
                    token=str(raw["token"]),
                    window_title=str(rec_title) if rec_title is not None else None,
                    started_at_utc=started_at_utc,
                )
            )
        except (OSError, ValueError, KeyError):
            continue

    records.sort(
        key=lambda r: (_parse_iso_utc(r.started_at_utc) or 0.0, r.pid, r.instance_id),
        reverse=True,
    )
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
    """Resolves ``(mode_or_endpoint, token)`` for connecting to a Vivarium host.

    Resolution follows three stages: explicit ``endpoint`` and ``token`` arguments,
    environment variables (``<ENV_PREFIX>_STDIO=1``, ``<ENV_PREFIX>_PIPE``, and
    ``<ENV_PREFIX>_TOKEN``) when no discovery filter is specified, and live session
    discovery files on disk.

    Args:
        env_prefix: Environment variable prefix for the target application.
        app_folder_name: Application subdirectory name used for session discovery.
        endpoint: Optional explicit IPC endpoint path or Named Pipe name.
        token: Optional explicit authentication token.
        pid: Optional host process ID filter for session discovery.
        window_title: Optional window title substring filter for session discovery.
        session_base_dir: Optional root directory overriding the OS default location.

    Returns:
        Tuple of ``(mode_or_endpoint, token)``, where the first element is ``"stdio"``
        when ``<ENV_PREFIX>_STDIO=1`` is active.

    Raises:
        VivariumDiscoveryError: If no live matching host session can be found.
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
