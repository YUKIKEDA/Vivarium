"""Demo Python plugin executed by ``samples/Vivarium.CppSample``."""

from __future__ import annotations

import math

import cpp_sample_app


def main() -> None:
    """Connects to the sample C++ host and exercises zero-copy shared memory and events."""
    with cpp_sample_app.connect(default_timeout=10.0) as app:
        ref = app.waveform.generate(sample_count=64, kind=cpp_sample_app.WaveformKind.Sine)
        ev = app.wait_for_event("waveform.generated", timeout=5.0)
        assert ev.payload["sampleCount"] == 64

        with app.open_tensor(ref) as tensor:
            mv = tensor.as_memoryview()
            try:
                assert len(mv) == 64
                peak_mv = max(abs(float(v)) for v in mv)
                assert math.isclose(peak_mv, 1.0, rel_tol=0.05)
            finally:
                mv.release()

            stats = app.waveform.measure_peak(lease_id=ref.lease_id)
            assert stats.count == 64
            assert math.isclose(stats.peak, 1.0, rel_tol=0.05)
        print(f"OK count={stats.count} peak={stats.peak:.4f}")


if __name__ == "__main__":
    main()
