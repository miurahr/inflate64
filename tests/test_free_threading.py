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
    with pytest.raises(inflate64.error):
        compressor.deflate(b"more")
    with pytest.raises(inflate64.error):
        compressor.flush()
    with pytest.raises(inflate64.error, match="after flush"):
        compressor.__init__()


@pytest.mark.parametrize("cls", [inflate64.Deflater, inflate64.Inflater])
def test_init_twice_raises_runtime_error(cls):
    obj = cls()
    with pytest.raises(RuntimeError, match="called twice") as excinfo:
        obj.__init__()
    assert excinfo.type is RuntimeError


def test_uninitialised_objects_raise():
    deflater = inflate64.Deflater.__new__(inflate64.Deflater)
    with pytest.raises(inflate64.error):
        deflater.deflate(b"data")
    with pytest.raises(inflate64.error):
        deflater.flush()
    inflater = inflate64.Inflater.__new__(inflate64.Inflater)
    with pytest.raises(ValueError):
        inflater.inflate(b"data")


def test_subclass_raises_module_error():
    # The module state must be found through the MRO, not only on the exact type.
    class Sub(inflate64.Deflater):
        pass

    class SubSub(Sub):
        pass

    for cls in (Sub, SubSub):
        compressor = cls()
        compressor.flush()
        with pytest.raises(inflate64.error):
            compressor.deflate(b"more")
        with pytest.raises(inflate64.error):
            compressor.flush()


GC_REENTRANCY_SCRIPT = """
import gc, sys
sys.path.insert(0, sys.argv[1])
import inflate64

operation, flushed = sys.argv[2], sys.argv[3] == "flushed"
in_call = False
hits = 0


class Finalizer:
    def __init__(self, obj):
        self.obj = obj
        self.cycle = self

    def __del__(self):
        global hits
        hits += in_call
        if operation == "inflate":
            self.obj.inflate(b"")
            return
        try:
            self.obj.deflate(b"")
        except inflate64.error:
            pass  # already flushed


for offset in range(-4, 13):
    gc.disable()
    gc.collect()
    obj = inflate64.Inflater() if operation == "inflate" else inflate64.Deflater()
    if flushed:
        obj.flush()
    args = () if operation == "flush" else (b"",)
    method = getattr(obj, operation)
    Finalizer(obj)
    try:
        # While an exception is handled, setting another one allocates a
        # GC-tracked instance even on Python 3.11.
        raise KeyError
    except KeyError:
        gc.set_threshold(max(1, gc.get_count()[0] + offset))
        gc.enable()
        try:
            in_call = True
            method(*args)
            in_call = False
        except inflate64.error:
            in_call = False
            assert flushed
        else:
            assert not flushed
gc.disable()
print(hits)
"""


@pytest.mark.parametrize(
    "operation, state",
    [
        ("deflate", "active"),
        ("flush", "active"),
        ("inflate", "active"),
        ("deflate", "flushed"),
        ("flush", "flushed"),
    ],
)
def test_gc_reentrancy_does_not_deadlock(operation, state):
    # On Python 3.11 the GC runs inside allocations, so a finalizer may use the
    # object while an outer call allocates its output buffer or its exception.
    # Sweep the threshold so that a collection hits each allocation in turn.
    pkg_root = str(pathlib.Path(inflate64.__file__).resolve().parent.parent)
    proc = subprocess.run(
        [sys.executable, "-c", GC_REENTRANCY_SCRIPT, pkg_root, operation, state],
        capture_output=True,
        text=True,
        check=False,
        timeout=60,
    )
    msg = f"stdout={proc.stdout!r} stderr={proc.stderr!r}"
    assert proc.returncode == 0, msg
    # An exception in __del__ is only printed; it must not go unnoticed.
    assert proc.stderr == "", msg
    if sys.version_info < (3, 12):
        # Prove that the finalizer ran during the call. From Python 3.12 the
        # GC runs from the eval breaker, so it may only run after the call.
        assert int(proc.stdout) > 0, msg
