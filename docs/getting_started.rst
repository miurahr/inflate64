Getting started with Inflate64
==============================

The ``inflate64`` is a python package to provide ``Deflater`` and ``Inflater`` class to compress and
decompress with Enhanced Deflate compression algorithm.

The project is in ``Production/Stable`` status.

Requirements
------------

* CPython 3.11 or later. Binary wheels are provided for Python 3.11 to 3.15.

Free-threaded Python is supported from version 1.2.0, with binary wheels for ``3.14t`` and ``3.15t``.
Importing the package keeps the GIL disabled. Calls on the same ``Deflater`` or ``Inflater`` object
are serialized by a lock, so use a separate object for each stream to run in parallel.



How to use
----------

You can install it with ``pip`` command as usual.

.. code-block::

  pip install inflate64


You can extract compressed data by instantiating ``Inflater`` class and call ``inflate`` method.

.. code-block:: python

  import inflate64
  decompressor = inflate64.Inflater()
  extracted = decompressor.inflate(data)


You can also compress data by instantiating ``Deflater`` class and call ``deflate`` method.

.. code-block:: python

  import inflate64
  compressor = inflate64.Deflater()
  compressed = compressor.deflate(data)
  compressed += compressor.flush()


``Deflater`` raises ``inflate64.error``, a subclass of ``RuntimeError``, when compression fails,
for example when it is used after ``flush()``. ``Inflater`` raises ``ValueError`` for invalid data.

.. code-block:: python

  try:
      compressor.deflate(more_data)  # already flushed
  except inflate64.error as e:
      print(e)

