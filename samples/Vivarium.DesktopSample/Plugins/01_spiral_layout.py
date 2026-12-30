"""Draws a 24-node spiral layout inside a single interactive Undo transaction."""

from __future__ import annotations

import math

import vivarium_studio

PALETTE = ["#38BDF8", "#818CF8", "#C084FC", "#F472B6", "#FB923C", "#FACC15"]


def main() -> None:
    """Connects to Vivarium Studio and creates 24 spiral nodes atomically."""
    with vivarium_studio.connect() as app:
        count = 24
        # interactive=True executes each RPC live on the host while folding all
        # mutations into a single Undo stack entry on transaction exit.
        with app.transaction("Generate Spiral Layout", interactive=True):
            center_x, center_y = 400.0, 260.0
            for i in range(count):
                angle = i * 0.48
                radius = 22.0 + i * 7.5
                x = center_x + math.cos(angle) * radius
                y = center_y + math.sin(angle) * radius
                kind = (
                    vivarium_studio.ShapeKind.Rectangle
                    if i % 3 == 0
                    else vivarium_studio.ShapeKind.Circle
                )
                app.canvas.add_item(
                    name=f"Node-{i:02d}",
                    kind=kind,
                    x=x,
                    y=y,
                    size=18.0 + (i % 4) * 6.0,
                    color_hex=PALETTE[i % len(PALETTE)],
                )
        print(f"Created {count} items in 1 interactive Undo step.")


if __name__ == "__main__":
    main()
