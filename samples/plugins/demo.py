"""Minimal Python guest demo using only the Python standard library."""

from __future__ import annotations

import struct

import studio


def main() -> None:
    """Connects to the Studio host and exercises transactions, errors, and zero-copy SHM."""
    with studio.connect() as app:
        # Queue both note additions inside a single atomic batch transaction.
        with app.transaction("SeedNotes"):
            app.note.add(text="Hello from Vivarium")
            app.note.add(text="Batch transaction committed")

        notes = app.note.list()
        assert len(notes) == 2, f"expected 2 notes, got {len(notes)}"

        # Verify typed domain errors declared via `throws StudioError` round-trip cleanly.
        try:
            app.note.add(text="   ")
            raise AssertionError("expected StudioErrorError")
        except studio.StudioErrorError as exc:
            assert isinstance(exc.detail, studio.StudioErrorInvalidText)

        # Pure-stdlib zero-copy f32 doubling (no NumPy required).
        tref = app.tensor.alloc_f32(count=4, fill=2.5)
        with app.open_blob(tref.blob) as blob:
            with blob.as_memoryview() as mv:
                vals = struct.unpack("<4f", mv)
                struct.pack_into("<4f", mv, 0, *(v * 2.0 for v in vals))
            # Flush writes before asking the host to read back the same shared-memory lease.
            blob.flush()
            total = app.tensor.sum_f32(tensor=tref)

        assert abs(total - 20.0) < 1e-5, f"expected 20.0, got {total}"
        print(f"STUDIO_DEMO_OK notes={len(notes)} sum={total:.1f}", flush=True)


if __name__ == "__main__":
    main()
