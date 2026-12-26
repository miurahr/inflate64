import concurrent.futures
import gc
import os
import pathlib
import subprocess
import sys
import sysconfig
import zipfile

import pytest

import inflate64
import inflate64._inflate64 as _inflate64_mod

testdata_path = pathlib.Path(os.path.dirname(__file__)).joinpath("data")
srcdata = testdata_path.joinpath("src.zip")


@pytest.mark.skipif(
    sysconfig.get_config_var("Py_GIL_DISABLED") != 1,
    reason="Not a free-threaded Python build",
)
def test_freethreading_gil_remains_disabled_on_import():
    pkg_root = str(pathlib.Path(inflate64.__file__).resolve().parent.parent)
    env = os.environ.copy()
    env.pop("PYTHON_GIL", None)
    code = (
        "import sys\n"
        f"sys.path.insert(0, {pkg_root!r})\n"
        "before = sys._is_gil_enabled()\n"
        "import inflate64\n"
        "after = sys._is_gil_enabled()\n"
        "if before is not False:\n"
        "    raise RuntimeError(f'GIL was already enabled: {before}')\n"
        "if after is not False:\n"
        "    raise RuntimeError(f'import inflate64 re-enabled GIL: {after}')\n"
    )
    proc = subprocess.run(
        [sys.executable, "-W", "error", "-c", code],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    msg = f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
    assert proc.returncode == 0, msg


def test_buffer_released_after_deflate_and_inflate():
    raw = bytearray(b"hello deflate64 world " * 64)
    compressor = inflate64.Deflater()
    compressed = bytearray(compressor.deflate(raw) + compressor.flush())
    # Mutating the input bytearray raises BufferError if Py_buffer was leaked.
    raw.append(0)

    decompressor = inflate64.Inflater()
    extracted = decompressor.inflate(compressed)
    compressed.append(0)
    assert extracted == bytes(raw[:-1])


def test_unflushed_deflater_dealloc_does_not_raise():
    def create_and_discard() -> int:
        compressor = inflate64.Deflater()
        _ = compressor.deflate(b"partial stream without flush")
        return 42

    assert create_and_discard() == 42
    gc.collect()


def test_module_instance_cycle_is_collected():
    # Run in a fresh single-threaded subprocess so CPython 3.13t's
    # post-thread-start module immortalization does not affect test ordering.
    code = (
        "import gc, importlib.machinery, importlib.util, weakref\n"
        f"path = {_inflate64_mod.__file__!r}\n"
        "loader = importlib.machinery.ExtensionFileLoader(\n"
        "    '_inflate64', path\n"
        ")\n"
        "spec = importlib.util.spec_from_file_location(\n"
        "    '_inflate64', path, loader=loader\n"
        ")\n"
        "mod = importlib.util.module_from_spec(spec)\n"
        "spec.loader.exec_module(mod)\n"
        "mod._held_deflater = mod.Deflater()\n"
        "mod._held_inflater = mod.Inflater()\n"
        "mod_ref = weakref.ref(mod)\n"
        "del mod\n"
        "gc.collect()\n"
        "if mod_ref() is not None:\n"
        "    raise RuntimeError(f'module leaked: {mod_ref()!r}')\n"
    )
    proc = subprocess.run(
        [sys.executable, "-W", "error", "-c", code],
        capture_output=True,
        text=True,
        check=False,
    )
    msg = f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
    assert proc.returncode == 0, msg


@pytest.mark.skipif(
    sys.version_info < (3, 14),
    reason="concurrent.interpreters requires Python 3.14+",
)
def test_per_interpreter_gil_subinterpreter():
    import concurrent.interpreters as interpreters

    pkg_root = str(pathlib.Path(inflate64.__file__).resolve().parent.parent)
    interp = interpreters.create()
    try:
        interp.exec(
            "import sys\n"
            f"sys.path.insert(0, {pkg_root!r})\n"
            "import inflate64\n"
            "c = inflate64.Deflater()\n"
            "data = b'subinterpreter payload ' * 64\n"
            "compressed = c.deflate(data) + c.flush()\n"
            "d = inflate64.Inflater()\n"
            "if d.inflate(compressed) != data:\n"
            "    raise RuntimeError('subinterpreter roundtrip mismatch')\n"
            "if not (c.eof and d.eof):\n"
            "    raise RuntimeError('subinterpreter EOF not set')\n"
        )
    finally:
        interp.close()


def test_multithreaded_roundtrip():
    with zipfile.ZipFile(srcdata) as zf:
        payloads = [zf.read(f"test-file.{i}") for i in range(1, 21)]

    def roundtrip(data: bytes) -> bytes:
        compressor = inflate64.Deflater()
        out = compressor.deflate(data) + compressor.flush()
        assert compressor.eof
        decompressor = inflate64.Inflater()
        restored = decompressor.inflate(out)
        assert decompressor.eof
        return restored

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as executor:
        results = list(executor.map(roundtrip, payloads * 2))

    assert results == payloads * 2


def test_shared_deflater_and_inflater_concurrent_access():
    payload = b"concurrent deflate64 payload " * 128
    compressor = inflate64.Deflater()

    def deflate_chunk(_: int) -> bytes:
        return compressor.deflate(payload)

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as executor:
        parts = list(executor.map(deflate_chunk, range(8)))

    compressed = b"".join(parts) + compressor.flush()
    assert compressor.eof

    # Exercise concurrent access on a shared Inflater instance without
    # depending on chunk ordering by mixing empty chunks and a single payload.
    decompressor = inflate64.Inflater()
    inputs = [b""] * 15 + [compressed]

    def inflate_item(chunk: bytes) -> bytes:
        _ = decompressor.eof
        return decompressor.inflate(chunk)

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as executor:
        outputs = list(executor.map(inflate_item, inputs))

    assert b"".join(outputs) == payload * 8
    assert decompressor.eof


def test_deflater_rejects_after_flush_and_reinit():
    compressor = inflate64.Deflater()
    _ = compressor.deflate(b"abc") + compressor.flush()
    with pytest.raises(ValueError):
        compressor.deflate(b"more")
    with pytest.raises(ValueError):
        compressor.flush()
    with pytest.raises(RuntimeError):
        compressor.__init__()


@pytest.mark.parametrize("operation", ["deflate", "flush"])
def test_deflater_gc_reentrancy_does_not_deadlock(operation):
    # On Python <= 3.11 the GC runs inside allocations, so a finalizer may use
    # the Deflater while an outer call is allocating its output buffer.
    # Sweep the threshold so that a collection hits each allocation in turn.
    pkg_root = str(pathlib.Path(inflate64.__file__).resolve().parent.parent)
    code = (
        "import gc, sys\n"
        f"sys.path.insert(0, {pkg_root!r})\n"
        "import inflate64\n"
        "class Finalizer:\n"
        "    def __init__(self, obj):\n"
        "        self.obj = obj\n"
        "        self.cycle = self\n"
        "    def __del__(self):\n"
        "        try:\n"
        "            self.obj.deflate(b'')\n"
        "        except ValueError:\n"
        "            pass  # already flushed\n"
        "for offset in range(-4, 13):\n"
        "    gc.disable()\n"
        "    gc.collect()\n"
        "    compressor = inflate64.Deflater()\n"
        "    args = (b'',) if sys.argv[1] == 'deflate' else ()\n"
        "    method = getattr(compressor, sys.argv[1])\n"
        "    Finalizer(compressor)\n"
        "    gc.set_threshold(max(1, gc.get_count()[0] + offset))\n"
        "    gc.enable()\n"
        "    method(*args)\n"
    )
    proc = subprocess.run(
        [sys.executable, "-c", code, operation],
        capture_output=True,
        text=True,
        check=False,
        timeout=60,
    )
    msg = f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
    assert proc.returncode == 0, msg
