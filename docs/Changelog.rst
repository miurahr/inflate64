=========
ChangeLog
=========

All notable changes to this project will be documented in this file.

`Unreleased`_
=============

`v1.2.0b1`_
===========

* Support free-threaded Python (PEP 703): importing the package no longer enables the GIL.
  Publish wheels for Python 3.14t and 3.15t.
* Support subinterpreters, including those with their own GIL:
  use multi-phase initialization (PEP 489) and per-module state.
* Fix deadlock on Python 3.11: when a garbage collection started inside ``deflate()``,
  ``flush()`` or ``inflate()``, a finalizer using the same object blocked forever.
* ``Deflater.__init__()`` can no longer be called again after ``flush()``.
  It raises ``inflate64.error``; create a new ``Deflater`` instead.
* Use the precomputed constant tables in Windows (MSVC) builds, instead of building them at
  run time in a way that was not thread-safe.
* Accept literal-only dynamic blocks with no distance codes.

`v1.1.0`_
=========

* Fix silent data corruption: match lengths 259-261 read past ``length_code[]``
  in ``l_code()``, so 256-519 bytes were lost on decompression.
  Streams already corrupted by an earlier version cannot be repaired;
  compress the original data again.
* Fix leak of the input buffer: ``deflate()`` and ``inflate()`` never called ``PyBuffer_Release()``.
* Fix leak of ``unused_data`` and ``unconsumed_tail`` when a ``Deflater``/``Inflater`` is deallocated.
* Do not set exceptions from destructors: dropping a ``Deflater`` without ``flush()``,
  or an ``Inflater`` that was never initialised, left a pending exception that
  surfaced in unrelated code.
* ``inflate()`` now takes the lock before touching the stream, and no longer
  releases a lock it does not hold when the first output allocation fails.
* Add the ``inflate64.error`` exception, which corresponds to ``zlib.error``.
  It is a subclass of ``RuntimeError``.
* ``deflate()`` after ``flush()`` raises ``inflate64.error`` instead of ``SystemError``.
  A second ``flush()`` raises ``inflate64.error`` instead of a plain ``RuntimeError``.
  The messages are the same as those of ``zlib``.
* ``Deflater.__init__`` marks the stream initialised only when initialisation succeeds.
* Module state kept the ``Deflater`` type in the ``Inflater`` slot.
* Fix signed integer overflow (undefined behaviour) in ``send_bits()`` for 16-bit extra bits.
* Support Python 3.15
* Drop support for Python 3.9 and 3.10
* Drop free-threading package release. which is not supported yet.
* Stop publishing 32-bit Windows wheels, and macOS ``universal2`` wheels in favour of
  separate ``x86_64`` and ``arm64`` wheels
* Update GitHub Actions CI/CD scripts

`v1.0.4`_
=========

* Support Python 3.14
* Update GitHub Actions CI/CD scripts
* Drop required python upper limit

`v1.0.3`_
=========

* Add readthedocs manual page.
* Publish Python 3.13 wheels.
* Fix GitHub Actions CI/CD script for aarch64.

`v1.0.2`_
=========

* Published to PyPI using GItHub Actions as a trusted publisher
* Add GitHub Actions CI/CD script
* Drop Azure Pipelines CI/CD

`v1.0.1`_
=========

* Change deflate_tree: base_length[] and length_code[] not to be const to avoid
  C2166 error on windows
* Drop support for python 3.8 and add support for python 3.13

`v1.0.0`_
=========

Changed
-------
* Update CMakeLists.txt developer script

`v1.0.0rc2`_
============

Changed
-------
* Update test runner for library developer (#11)
* Project status to be stable
* docs: update security policy


`v1.0.0rc1`_
============

Added
-----
* Support python 3.12 (#9)

Fixed
-----
* Replace deprecated PyMem_Calloc with GIL free PyMem_RawCalloc
* Use PyMem_RawFree accordingly.

Changed
-------
* Bump cibuildwheel@2.16.2
* Update cibuildwheel configuration
* CI on ci.codeberg.org
* Minimum required Python verison to 3.8

`v0.3.1`_
=========

Fixed
-----
* Fix import error on python 3.7.

v0.3.0_
=======

Fixed
-----
* Deflater: Fix SIGSEGV when larger files.

Changed
-------
* Use length_code table for the range as same as original deflate
* Add l_code(length) macro.

v0.2.0_
=======

Added
-----
* Deflater compession class(#2)
* Docs: add technical note about enhanced deflate(#3)

Changed
-------
* Enhanced and enabled compression test cases
* Add internal check for window alloc

v0.1.4_
=======

* Move project forge to CodeBerg.org.
* Drop github actions scripts.
* Add azure-pipelines YAML files.

v0.1.3_
=======

* Add Python 3.11 beta wheels.

v0.1.2_
=======

* Actions: Fix sdist build command to use pyproject.toml

v0.1.1_
=======

* First Alpha
* Support decompression/inflation

.. History links
.. _Unreleased: https://github.com/miurahr/inflate64/compare/v1.2.0b1...HEAD
.. _v1.2.0b1: https://github.com/miurahr/inflate64/compare/v1.1.0...v1.2.0b1
.. _v1.1.0: https://github.com/miurahr/inflate64/compare/v1.0.4...v1.1.0
.. _v1.0.4: https://github.com/miurahr/inflate64/compare/v1.0.3...v1.0.4
.. _v1.0.3: https://github.com/miurahr/inflate64/compare/v1.0.2...v1.0.3
.. _v1.0.2: https://github.com/miurahr/inflate64/compare/v1.0.1...v1.0.2
.. _v1.0.1: https://github.com/miurahr/inflate64/compare/v1.0.0...v1.0.1
.. _v1.0.0: https://github.com/miurahr/inflate64/compare/v1.0.0rc2...v1.0.0
.. _v1.0.0rc2: https://github.com/miurahr/inflate64/compare/v1.0.0rc1...v1.0.0rc2
.. _v1.0.0rc1: https://github.com/miurahr/inflate64/compare/v0.3.1...v1.0.0rc1
.. _v0.3.1: https://github.com/miurahr/inflate64/compare/v0.3.0...v0.3.1
.. _v0.3.0: https://github.com/miurahr/inflate64/compare/v0.2.0...v0.3.0
.. _v0.2.0: https://github.com/miurahr/inflate64/compare/v0.1.4...v0.2.0
.. _v0.1.4: https://github.com/miurahr/inflate64/compare/v0.1.3...v0.1.4
.. _v0.1.3: https://github.com/miurahr/inflate64/compare/v0.1.2...v0.1.3
.. _v0.1.2: https://github.com/miurahr/inflate64/compare/v0.1.1...v0.1.2
.. _v0.1.1: https://github.com/miurahr/inflate64/compare/v0.1.0...v0.1.1
