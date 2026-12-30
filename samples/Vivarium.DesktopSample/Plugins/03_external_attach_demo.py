"""Demonstrates attaching from an external VS Code / Jupyter process via session discovery."""

from __future__ import annotations

import argparse
from pathlib import Path

import vivarium_studio


def main() -> None:
    """Discovers a running Vivarium Studio window and adds a sensor probe item."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--session-dir",
        type=Path,
        default=None,
        help="Optional override base directory for isolated session discovery tests.",
    )
    args = parser.parse_args()

    # Query live discovery JSON files without relying on injected _PIPE / _TOKEN env vars.
    sessions = vivarium_studio.list_sessions(
        window_title="Vivarium Studio",
        session_base_dir=args.session_dir,
    )
    if not sessions:
        raise SystemExit("No running 'Vivarium Studio' host session found.")

    with (
        vivarium_studio.connect(
            window_title="Vivarium Studio",
            session_base_dir=args.session_dir,
        ) as app,
        app.transaction("External Attach Probe", interactive=True),
    ):
        existing = app.canvas.list_items()
        probe = app.canvas.add_item(
            name="ExternalProbe",
            kind=vivarium_studio.ShapeKind.Sensor,
            x=400.0,
            y=260.0,
            size=42.0,
            color_hex="#22C55E",
        )
        print(f"Attached to PID={sessions[0]['pid']}; existing={len(existing)}, added=#{probe.id}")


if __name__ == "__main__":
    main()
