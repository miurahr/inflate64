import gc
import random
import subprocess
import sys
import tracemalloc
import zlib

import pytest

import inflate64


def compress(data):
    deflater = inflate64.Deflater()
    return deflater.deflate(data) + deflater.flush()


@pytest.mark.parametrize("run", range(250, 270))
def test_match_length_259_to_261(run):
    """Match lengths 259..261 used to index past length_code[] in l_code()
    and silently corrupt the stream (256..519 bytes lost on inflate)."""
    data = b"head-" + b"a" * run + b"-tail" + bytes(range(256))
    assert inflate64.Inflater().inflate(compress(data)) == data


def test_long_runs_roundtrip():
    rnd = random.Random(1)
    chunks = []
    for _ in range(300):
        if rnd.random() < 0.5:
            chunks.append(bytes([rnd.getrandbits(8)]) * rnd.randint(1, 1200))
        else:
            chunks.append(bytes(rnd.getrandbits(8) for _ in range(rnd.randint(1, 50))))
    data = b"".join(chunks)
    assert inflate64.Inflater().inflate(compress(data)) == data


def test_deflate_releases_input_buffer():
    """deflate() never called PyBuffer_Release(), so the input stayed exported."""
    data = bytearray(b"abc" * 100)
    deflater = inflate64.Deflater()
    deflater.deflate(data)
    data.append(1)  # raises BufferError while an export is still held
    deflater.flush()


def test_inflate_releases_input_buffer():
    """inflate() never called PyBuffer_Release(), so the input stayed exported."""
    data = bytearray(compress(b"abc" * 100))
    inflater = inflate64.Inflater()
    assert inflater.inflate(data) == b"abc" * 100
    data.append(1)  # raises BufferError while an export is still held


def _run_isolated(code):
    # A pending exception left behind by a destructor surfaces at an
    # unpredictable later point, so check each scenario in a fresh interpreter.
    # Calling a type afterwards is a call CPython checks for a pending exception.
    script = "import inflate64\n" + code + "\ninflate64.Deflater()\nprint('ok')\n"
    proc = subprocess.run([sys.executable, "-c", script], capture_output=True, text=True)
    assert proc.returncode == 0 and proc.stdout.strip() == "ok", proc.stderr


def test_dealloc_without_flush_sets_no_exception():
    """Deflater_dealloc set OSError when dropped without flush(); the error
    then surfaced in unrelated code."""
    _run_isolated("d = inflate64.Deflater()\nd.deflate(b'x' * 1000)\ndel d")


@pytest.mark.parametrize("cls", ["Inflater", "Deflater"])
def test_dealloc_uninitialised_sets_no_exception(cls):
    """Inflater_dealloc called inflate9End() on a stream that was never
    initialised and set SystemError from the destructor."""
    _run_isolated(f"o = inflate64.{cls}.__new__(inflate64.{cls})\ndel o")


@pytest.mark.parametrize("data", [b"y", b""])
def test_deflate_after_flush_raises(data):
    """deflate() returned NULL without setting an exception (SystemError).
    It now fails in the same way as zlib."""
    deflater = inflate64.Deflater()
    deflater.deflate(b"x")
    deflater.flush()
    reference = zlib.compressobj(wbits=-15)
    reference.compress(b"x")
    reference.flush()
    with pytest.raises(zlib.error) as expected:
        reference.compress(data)
    with pytest.raises(inflate64.error) as actual:
        deflater.deflate(data)
    assert str(actual.value) == str(expected.value)


def test_flush_after_flush_raises():
    deflater = inflate64.Deflater()
    deflater.flush()
    reference = zlib.compressobj(wbits=-15)
    reference.flush()
    with pytest.raises(zlib.error) as expected:
        reference.flush()
    with pytest.raises(inflate64.error) as actual:
        deflater.flush()
    assert str(actual.value) == str(expected.value)
    # flushing with Z_NO_FLUSH is a no-op, even on a finished stream
    assert deflater.flush(zlib.Z_NO_FLUSH) == reference.flush(zlib.Z_NO_FLUSH) == b""


def test_error_type():
    """Existing code that catches RuntimeError must keep working."""
    assert issubclass(inflate64.error, RuntimeError)
    assert f"{inflate64.error.__module__}.{inflate64.error.__qualname__}" == "inflate64.error"


def test_unused_data_is_freed():
    """tp_dealloc did not release unused_data / unconsumed_tail."""
    payload = compress(b"hello" * 100) + b"T" * 100_000  # trailing data -> unused_data
    tracemalloc.start()
    try:
        for _ in range(100):
            inflater = inflate64.Inflater()
            inflater.inflate(payload)
            del inflater
        gc.collect()
        current, _ = tracemalloc.get_traced_memory()
    finally:
        tracemalloc.stop()
    assert current < 2_000_000  # the leak was ~10 MB here
