"""Writes a 2D wave interference heatmap directly into OS shared memory (zero-copy)."""

from __future__ import annotations

import importlib
import math

import vivarium_studio

WIDTH = 128
HEIGHT = 128


def main() -> None:
    """Allocates a shared-memory tensor, fills wave samples, and commits them to the canvas."""
    with vivarium_studio.connect() as app:
        ref = app.heatmap.allocate(width=WIDTH, height=HEIGHT)
        with app.open_tensor(ref) as tensor:
            try:
                np = importlib.import_module("numpy")
            except ModuleNotFoundError:
                # Fall back to stdlib memoryview so the demo runs even without NumPy installed.
                mv = tensor.as_memoryview()
                for y in range(HEIGHT):
                    ny = (y / HEIGHT) * 2.0 - 1.0
                    for x in range(WIDTH):
                        nx = (x / WIDTH) * 2.0 - 1.0
                        r1 = math.hypot(nx + 0.35, ny)
                        r2 = math.hypot(nx - 0.35, ny)
                        val = 0.5 + 0.25 * math.sin(r1 * 18.0) + 0.25 * math.cos(r2 * 18.0)
                        mv[y, x] = val
                del mv
                backend = "stdlib-memoryview"
            else:
                arr = tensor.as_numpy()
                ys = np.linspace(-1.0, 1.0, HEIGHT, dtype=np.float32)[:, None]
                xs = np.linspace(-1.0, 1.0, WIDTH, dtype=np.float32)[None, :]
                r1 = np.hypot(xs + 0.35, ys)
                r2 = np.hypot(xs - 0.35, ys)
                arr[:] = 0.5 + 0.25 * np.sin(r1 * 18.0) + 0.25 * np.cos(r2 * 18.0)
                del arr
                backend = "numpy"

            # Flush mapped writes before notifying the host to read the tensor lease.
            tensor.flush()
            app.heatmap.commit(tensor=ref)

        print(f"Committed {WIDTH}x{HEIGHT} heatmap via {backend}.")


if __name__ == "__main__":
    main()
