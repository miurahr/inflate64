/* deflate64 module for Python 3.6+
   ---
   Borrows BlocksOutputBuffer, unused data buffer functions
   from pyzstd module - BSD-3 licensed by Ma Lin.
   https://github.com/animalize/pyzstd
 */

#include "Python.h"
#include "pythread.h"   /* For Python 3.6 */
#include "structmember.h"

#include "inflate64.h"

#if defined(_WIN32) && defined(timezone)
#undef timezone
#endif

#ifndef Py_UNREACHABLE
    #define Py_UNREACHABLE() assert(0)
#endif

#define True 1
#define False 0

#include "_blocks_output_buffer.h"

#if OUTPUT_BUFFER_MAX_BLOCK_SIZE > UINT32_MAX
#error "The maximum block size accepted by zlib is UINT32_MAX."
#endif

/* On success, return value >= 0
   On failure, return -1 */
static inline Py_ssize_t
OutputBuffer_InitAndGrow(_BlocksOutputBuffer *buffer, Py_ssize_t max_length,
                         Byte FAR **next_out, uint32_t *avail_out)
{
    Py_ssize_t allocated;

    allocated = _BlocksOutputBuffer_InitAndGrow(
            buffer, max_length, (void**) next_out);
    *avail_out = (uint32_t) allocated;
    return allocated;
}

/* On success, return value >= 0
   On failure, return -1 */
static inline Py_ssize_t
OutputBuffer_Grow(_BlocksOutputBuffer *buffer,
                  Byte FAR **next_out, uint32_t *avail_out)
{
    Py_ssize_t allocated;

    allocated = _BlocksOutputBuffer_Grow(
            buffer, (void**) next_out, (Py_ssize_t) *avail_out);
    *avail_out = (uint32_t) allocated;
    return allocated;
}

static inline Py_ssize_t
OutputBuffer_GetDataSize(_BlocksOutputBuffer *buffer, uint32_t avail_out)
{
    return _BlocksOutputBuffer_GetDataSize(buffer, (Py_ssize_t) avail_out);
}

static inline PyObject *
OutputBuffer_Finish(_BlocksOutputBuffer *buffer, uint32_t avail_out)
{
    return _BlocksOutputBuffer_Finish(buffer, (Py_ssize_t) avail_out);
}

static inline void
OutputBuffer_OnError(_BlocksOutputBuffer *buffer)
{
    _BlocksOutputBuffer_OnError(buffer);
}

/* The max buffer size accepted by zlib is UINT32_MAX, the initial buffer size
   `init_size` may > it in 64-bit build. These wrapper functions maintain an
   UINT32_MAX sliding window for the first block:
    1. OutputBuffer_WindowInitWithSize()
    2. OutputBuffer_WindowGrow()
    3. OutputBuffer_WindowFinish()
    4. OutputBuffer_WindowOnError()

   ==== is the sliding window:
    1. ====------
           ^ next_posi, left_bytes is 6
    2. ----====--
               ^ next_posi, left_bytes is 2
    3. --------==
                 ^ next_posi, left_bytes is 0  */
typedef struct {
    Py_ssize_t left_bytes;
    Byte FAR *next_posi;
} _Uint32Window;

/* Initialize the buffer with an initial buffer size.

   On success, return value >= 0
   On failure, return value < 0 */
static inline Py_ssize_t
OutputBuffer_WindowInitWithSize(_BlocksOutputBuffer *buffer, _Uint32Window *window,
                                Py_ssize_t init_size,
                                Byte FAR **next_out, uint32_t *avail_out)
{
    Py_ssize_t allocated = _BlocksOutputBuffer_InitWithSize(
            buffer, init_size, (void**) next_out);

    if (allocated >= 0) {
        // the UINT32_MAX sliding window
        Py_ssize_t window_size = Py_MIN((size_t)allocated, UINT32_MAX);
        *avail_out = (uint32_t) window_size;

        window->left_bytes = allocated - window_size;
        window->next_posi = *next_out + window_size;
    }
    return allocated;
}

/* Grow the buffer.

   On success, return value >= 0
   On failure, return value < 0 */
static inline Py_ssize_t
OutputBuffer_WindowGrow(_BlocksOutputBuffer *buffer, _Uint32Window *window,
                        Byte FAR **next_out, uint32_t *avail_out)
{
    Py_ssize_t allocated;

    /* ensure no gaps in the data.
       if inlined, this check could be optimized away.*/
    if (*avail_out != 0) {
        PyErr_SetString(PyExc_SystemError,
                        "*avail_out != 0 in OutputBuffer_WindowGrow().");
        return -1;
    }

    // slide the UINT32_MAX sliding window
    if (window->left_bytes > 0) {
        Py_ssize_t window_size = Py_MIN((size_t)window->left_bytes, UINT32_MAX);

        *next_out = window->next_posi;
        *avail_out = (uint32_t) window_size;

        window->left_bytes -= window_size;
        window->next_posi += window_size;

        return window_size;
    }
    assert(window->left_bytes == 0);

    // only the first block may > UINT32_MAX
    allocated = _BlocksOutputBuffer_Grow(
            buffer, (void**) next_out, (Py_ssize_t) *avail_out);
    *avail_out = (uint32_t) allocated;
    return allocated;
}

/* Finish the buffer.

   On success, return a bytes object
   On failure, return NULL */
static inline PyObject *
OutputBuffer_WindowFinish(_BlocksOutputBuffer *buffer, _Uint32Window *window,
                          uint32_t avail_out)
{
    Py_ssize_t real_avail_out = (Py_ssize_t) avail_out + window->left_bytes;
    return _BlocksOutputBuffer_Finish(buffer, real_avail_out);
}

static inline void
OutputBuffer_WindowOnError(_BlocksOutputBuffer *buffer, _Uint32Window *window)
{
    _BlocksOutputBuffer_OnError(buffer);
}

typedef struct
{
    PyObject_HEAD
    z_stream zst;
    PyObject *unused_data;
    PyObject *unconsumed_tail;
    char eof;
    int is_initialised;
    int has_been_initialised;
    PyObject *zdict;
    PyThread_type_lock lock;
    PyThread_type_lock eof_lock;
} compobject;

typedef struct {
    PyTypeObject *Deflate64_type;
    PyTypeObject *Inflate64_type;
    PyObject *Inflate64Error;
} _inflate64_state;

static inline _inflate64_state *
get_inflate64_state(PyObject *module)
{
    return (_inflate64_state *)PyModule_GetState(module);
}

static PyModuleDef _inflate64module;

/* A failure noticed while the object lock is held.

   Setting an exception can allocate a GC-tracked object. Up to Python 3.11
   that may run the GC, and a finalizer that uses the same Deflater/Inflater
   would then deadlock on the non-reentrant lock. So only record the failure
   under the lock, and set the exception after RELEASE_LOCK().
   The exception is running out of memory while the output buffer grows or
   unconsumed input is saved: MemoryError is set under the lock there. */
typedef struct {
    int err;            /* zlib return code, Z_OK if nothing failed */
    const char *msg;    /* what was being done */
    const char *zmsg;   /* z_stream.msg, always a static string or NULL */
} stream_failure;

static inline void
record_failure(stream_failure *failure, int err, const char *msg, const char *zmsg)
{
    failure->err = err;
    failure->msg = msg;
    failure->zmsg = zmsg;
}

/* Return a new reference to inflate64.error of the module that defines the
   type of self. Never fails: falls back to its base class, RuntimeError. */
static PyObject *
get_error_type(compobject *self)
{
    /* Not PyType_GetModuleState(Py_TYPE(self)): that fails for a subclass
       defined in Python. PyType_GetModuleByDef() walks the MRO. */
    PyObject *module = PyType_GetModuleByDef(Py_TYPE(self), &_inflate64module);
    if (module == NULL) {
        PyErr_Clear();
    } else {
        /* The module may already be cleared while an object is still alive. */
        _inflate64_state *state = get_inflate64_state(module);
        if (state != NULL && state->Inflate64Error != NULL) {
            return Py_NewRef(state->Inflate64Error);
        }
    }
    return Py_NewRef(PyExc_RuntimeError);
}

/* Set inflate64.error, with the same message format as zlib.error.
   Must not be called while the object lock is held. */
static void
set_inflate64_error(compobject *self, const stream_failure *failure)
{
    PyObject *type = get_error_type(self);
    const char *zmsg = failure->zmsg;

    if (zmsg == NULL) {
        switch (failure->err) {
            case Z_BUF_ERROR:
                zmsg = "incomplete or truncated stream";
                break;
            case Z_STREAM_ERROR:
                zmsg = "inconsistent stream state";
                break;
            case Z_DATA_ERROR:
                zmsg = "invalid input data";
                break;
            default:
                break;
        }
    }
    if (zmsg == NULL) {
        PyErr_Format(type, "Error %d %s", failure->err, failure->msg);
    } else {
        PyErr_Format(type, "Error %d %s: %.200s", failure->err, failure->msg, zmsg);
    }
    Py_DECREF(type);
}

static compobject *
newcompobject(PyTypeObject *type)
{
    compobject *self;
    PyObject *unused_data;
    PyObject *unconsumed_tail;
    PyThread_type_lock lock;
    PyThread_type_lock eof_lock;

    unused_data = PyBytes_FromStringAndSize("", 0);
    if (unused_data == NULL) {
        return NULL;
    }
    unconsumed_tail = PyBytes_FromStringAndSize("", 0);
    if (unconsumed_tail == NULL) {
        Py_DECREF(unused_data);
        return NULL;
    }
    lock = PyThread_allocate_lock();
    if (lock == NULL) {
        Py_DECREF(unused_data);
        Py_DECREF(unconsumed_tail);
        PyErr_SetString(PyExc_MemoryError, "Unable to allocate lock");
        return NULL;
    }
    eof_lock = PyThread_allocate_lock();
    if (eof_lock == NULL) {
        PyThread_free_lock(lock);
        Py_DECREF(unused_data);
        Py_DECREF(unconsumed_tail);
        PyErr_SetString(PyExc_MemoryError, "Unable to allocate lock");
        return NULL;
    }

    self = (compobject *)type->tp_alloc(type, 0);
    if (self == NULL) {
        PyThread_free_lock(eof_lock);
        PyThread_free_lock(lock);
        Py_DECREF(unused_data);
        Py_DECREF(unconsumed_tail);
        return NULL;
    }
    self->eof = 0;
    self->is_initialised = 0;
    self->has_been_initialised = 0;
    self->zdict = NULL;
    self->unused_data = unused_data;
    self->unconsumed_tail = unconsumed_tail;
    self->lock = lock;
    self->eof_lock = eof_lock;
    return self;
}

static inline int
compobject_has_been_initialised(compobject *self)
{
    int value;
    PyThread_acquire_lock(self->eof_lock, 1);
    value = self->has_been_initialised;
    PyThread_release_lock(self->eof_lock);
    return value;
}

static inline void
compobject_mark_initialised(compobject *self)
{
    PyThread_acquire_lock(self->eof_lock, 1);
    self->has_been_initialised = 1;
    PyThread_release_lock(self->eof_lock);
}

static inline void
compobject_set_eof(compobject *self, char value)
{
    PyThread_acquire_lock(self->eof_lock, 1);
    self->eof = value;
    PyThread_release_lock(self->eof_lock);
}

static int
compobject_traverse(compobject *self, visitproc visit, void *arg)
{
    Py_VISIT(Py_TYPE(self));
    Py_VISIT(self->unused_data);
    Py_VISIT(self->unconsumed_tail);
    Py_VISIT(self->zdict);
    return 0;
}

#define ACQUIRE_LOCK(obj) do {                    \
    if (!PyThread_acquire_lock((obj)->lock, 0)) { \
        Py_BEGIN_ALLOW_THREADS                    \
        PyThread_acquire_lock((obj)->lock, 1);    \
        Py_END_ALLOW_THREADS                      \
    } } while (0)
#define RELEASE_LOCK(obj) PyThread_release_lock((obj)->lock)

static const char init_twice_msg[] = "__init__ method is called twice.";

static voidpf zlib_alloc(voidpf opaque, uInt items, uInt size) {
    // For safety, give zlib a zero-initialized memory block
    // Also, PyMem_Calloc call does an overflow-safe maximum size check
    void* address = PyMem_RawCalloc(items, size);
    if (address == NULL) {
        // For safety, don't assume Z_NULL is the same as NULL
        return Z_NULL;
    }

    return address;
}

static void zlib_free(voidpf opaque, voidpf address) {
    PyMem_RawFree(address);
}

static void
arrange_input_buffer(z_stream *zst, Py_ssize_t *remains)
{
    zst->avail_in = (uInt)Py_MIN((size_t)*remains, UINT_MAX);
    *remains -= zst->avail_in;
}

/* Helper for objdecompress() and flush(). Saves any unconsumed input data in
   self->unused_data or self->unconsumed_tail, as appropriate. */
static int
save_unconsumed_input(compobject *self, Py_buffer *data, int err)
{
    if (err == Z_STREAM_END) {
        /* The end of the compressed data has been reached. Store the leftover
           input data in self->unused_data. */
        if (self->zst.avail_in > 0) {
            Py_ssize_t old_size = PyBytes_GET_SIZE(self->unused_data);
            Py_ssize_t new_size, left_size;
            PyObject *new_data;
            left_size = (Byte *)data->buf + data->len - self->zst.next_in;
            if (left_size > (PY_SSIZE_T_MAX - old_size)) {
                PyErr_NoMemory();
                return -1;
            }
            new_size = old_size + left_size;
            new_data = PyBytes_FromStringAndSize(NULL, new_size);
            if (new_data == NULL)
                return -1;
            memcpy(PyBytes_AS_STRING(new_data),
                      PyBytes_AS_STRING(self->unused_data), old_size);
            memcpy(PyBytes_AS_STRING(new_data) + old_size,
                      self->zst.next_in, left_size);
            Py_SETREF(self->unused_data, new_data);
            self->zst.avail_in = 0;
        }
    }

    if (self->zst.avail_in > 0 || PyBytes_GET_SIZE(self->unconsumed_tail)) {
        /* This code handles two distinct cases:
           1. Output limit was reached. Save leftover input in unconsumed_tail.
           2. All input data was consumed. Clear unconsumed_tail. */
        Py_ssize_t left_size = (Byte *)data->buf + data->len - self->zst.next_in;
        PyObject *new_data = PyBytes_FromStringAndSize(
                (char *)self->zst.next_in, left_size);
        if (new_data == NULL)
            return -1;
        Py_SETREF(self->unconsumed_tail, new_data);
    }

    return 0;
}

static PyObject *
Deflater_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    compobject *self;
    self = newcompobject(type);
    return (PyObject*)self;
}

static void
Deflater_dealloc(compobject *self)
{
    PyObject_GC_UnTrack(self);
    if (self->is_initialised) {
        /* Discarding an unflushed stream (Z_DATA_ERROR) is normal cleanup;
           tp_dealloc must not clobber or raise Python exceptions. */
        (void)deflate9End(&self->zst);
        self->is_initialised = 0;
    }
    Py_XDECREF(self->unused_data);
    Py_XDECREF(self->unconsumed_tail);
    Py_XDECREF(self->zdict);
    if (self->lock) {
        PyThread_free_lock(self->lock);
        self->lock = NULL;
    }
    if (self->eof_lock) {
        PyThread_free_lock(self->eof_lock);
        self->eof_lock = NULL;
    }
    PyTypeObject *tp = Py_TYPE(self);
    tp->tp_free((PyObject*)self);
    Py_DECREF(tp);
}

PyDoc_STRVAR(Deflater_doc, "A Deflate64 deflater.\n\n"
                           "Deflater.__init__(self)\n");

/* __init__() was called again: inflate64.error if the stream was finished by
   flush(), otherwise a plain RuntimeError.
   Must not be called while the object lock is held. */
static void
set_deflater_reinit_error(compobject *self)
{
    char eof;
    PyThread_acquire_lock(self->eof_lock, 1);
    eof = self->eof;
    PyThread_release_lock(self->eof_lock);

    if (eof) {
        PyObject *type = get_error_type(self);
        PyErr_SetString(type, "Deflater cannot be reinitialized after flush()");
        Py_DECREF(type);
    } else {
        PyErr_SetString(PyExc_RuntimeError, init_twice_msg);
    }
}

static int
Deflater_init(compobject *self, PyObject *args, PyObject *kwargs)
{
    int err;

    if (compobject_has_been_initialised(self)) {
        set_deflater_reinit_error(self);
        return -1;
    }

    ACQUIRE_LOCK(self);
    /* Only called once. Another thread may have won the race. */
    if (self->has_been_initialised) {
        RELEASE_LOCK(self);
        set_deflater_reinit_error(self);
        return -1;
    }

    self->zst.opaque = NULL;
    self->zst.zalloc = zlib_alloc;
    self->zst.zfree = zlib_free;

    err = deflate9Init2(&self->zst);
    if (err == Z_OK) {
        self->is_initialised = 1;
        compobject_mark_initialised(self);
    }
    RELEASE_LOCK(self);

    switch (err) {
        case Z_OK:
            return 0;
        case Z_MEM_ERROR:
            PyErr_NoMemory();
            return -1;
        default:
            PyErr_BadInternalCall();
            return -1;
    }
}

PyDoc_STRVAR(Deflater_deflate_doc, "deflate()\n"
                                   "----\n"
                                   "Deflate data with a Deflate64 compression.");

static PyObject *
Deflater_deflate(compobject *self, PyObject *args, PyObject *kwargs) {
    static char *kwlist[] = {"data", NULL};
    Py_buffer data;
    PyObject *RetVal = NULL;
    int err;
    int completed = 0;
    uint32_t avail_out = 0;
    stream_failure failure = {Z_OK, NULL, NULL};
    _BlocksOutputBuffer buffer = {.list = NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "y*:Deflater.deflate",
                                     kwlist, &data)) {
        PyErr_Format(PyExc_ValueError, "Argument error");
        return NULL;
    }

    /* Allocate the initial output buffer before taking the lock: creating
       the list may run the GC, and a finalizer using this same object would
       otherwise deadlock on the non-reentrant lock. */
    Byte FAR *init_next_out = NULL;
    uint32_t init_avail_out = 0;
    if (OutputBuffer_InitAndGrow(&buffer, -1, &init_next_out, &init_avail_out) < 0) {
        OutputBuffer_OnError(&buffer);
        PyBuffer_Release(&data);
        return NULL;
    }

    ACQUIRE_LOCK(self);

    if (!self->is_initialised) {
        record_failure(&failure, Z_STREAM_ERROR, "while compressing data", NULL);
        goto done;
    }

    self->zst.next_in = data.buf;
    self->zst.next_out = init_next_out;
    self->zst.avail_out = init_avail_out;
    Py_ssize_t ibuflen = data.len;

    do {
        arrange_input_buffer(&self->zst, &ibuflen);

        do {
            if (self->zst.avail_out == 0) {
                if (OutputBuffer_Grow(&buffer, &self->zst.next_out, &self->zst.avail_out) < 0) {
                    goto done;
                }
            }

            Py_BEGIN_ALLOW_THREADS
            err = deflate9(&self->zst, Z_NO_FLUSH);
            Py_END_ALLOW_THREADS

            if (err == Z_STREAM_ERROR) {
                record_failure(&failure, err, "while compressing data", self->zst.msg);
                goto done;
            }

        } while (self->zst.avail_out == 0);
        assert(self->zst.avail_in == 0);

    } while (ibuflen != 0);

    avail_out = self->zst.avail_out;
    completed = 1;

done:
    RELEASE_LOCK(self);
    PyBuffer_Release(&data);

    if (completed) {
        RetVal = OutputBuffer_Finish(&buffer, avail_out);
    } else if (failure.err != Z_OK) {
        set_inflate64_error(self, &failure);
    }
    if (RetVal == NULL) {
        OutputBuffer_OnError(&buffer);
    }
    return RetVal;
}

PyDoc_STRVAR(Deflater_flush_doc, "flush()\n"
                                   "----\n"
                                   "Flush compressed data.");

static PyObject *
Deflater_flush(compobject *self, PyObject *args, PyObject *kwargs) {
    static char *kwlist[] = {"mode", NULL};
    int err;
    int completed = 0;
    uint32_t avail_out = 0;
    stream_failure failure = {Z_OK, NULL, NULL};
    int mode = Z_FINISH;
    PyObject *RetVal = NULL;
    _BlocksOutputBuffer buffer = {.list = NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "|i:Deflater.flush",
                                     kwlist, &mode)) {
        PyErr_Format(PyExc_ValueError, "Argument error");
        return NULL;
    }

    /*
     * flushing with Z_NO_FLUSH is a non-op, so there's no point in
     * doing any work at all; just return with empty data.
     */
    if (mode == Z_NO_FLUSH) {
        return PyBytes_FromStringAndSize(NULL, 0);
    }

    /* Allocate the initial output buffer before taking the lock: creating
       the list may run the GC, and a finalizer using this same object would
       otherwise deadlock on the non-reentrant lock. */
    Byte FAR *init_next_out = NULL;
    uint32_t init_avail_out = 0;
    if (OutputBuffer_InitAndGrow(&buffer, -1, &init_next_out, &init_avail_out) < 0) {
        OutputBuffer_OnError(&buffer);
        return NULL;
    }

    ACQUIRE_LOCK(self);

    if (!self->is_initialised) {
        record_failure(&failure, Z_STREAM_ERROR, "while flushing", NULL);
        goto done;
    }

    self->zst.next_in = NULL;
    self->zst.avail_in = 0;
    self->zst.next_out = init_next_out;
    self->zst.avail_out = init_avail_out;

    do {
        if (self->zst.avail_out == 0) {
            if (OutputBuffer_Grow(&buffer, &self->zst.next_out, &self->zst.avail_out) < 0) {
                goto done;
            }
        }
        Py_BEGIN_ALLOW_THREADS
            err = deflate9(&self->zst, mode);
        Py_END_ALLOW_THREADS

        if (err == Z_STREAM_ERROR) {
            record_failure(&failure, err, "while flushing", self->zst.msg);
            goto done;
        }
    } while (self->zst.avail_out == 0);

    if (err == Z_STREAM_END && mode == Z_FINISH) {
        err = deflate9End(&self->zst);
        compobject_set_eof(self, 1);
        if (err != Z_OK) {
            record_failure(&failure, err, "while finishing compression", self->zst.msg);
            goto done;
        } else {
            self->is_initialised = 0;
        }
    } else if (err != Z_OK && err != Z_BUF_ERROR){
        record_failure(&failure, err, "while flushing", self->zst.msg);
        goto done;
    }

    avail_out = self->zst.avail_out;
    completed = 1;

done:
    RELEASE_LOCK(self);

    if (completed) {
        RetVal = OutputBuffer_Finish(&buffer, avail_out);
    } else if (failure.err != Z_OK) {
        set_inflate64_error(self, &failure);
    }
    if (RetVal == NULL) {
        OutputBuffer_OnError(&buffer);
    }
    return RetVal;
}

static PyObject *
Inflater_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    compobject *self;
    self = newcompobject(type);
    return (PyObject*)self;
}

static void
Inflater_dealloc(compobject *self) {
    PyObject_GC_UnTrack(self);
    if (self->is_initialised) {
        (void)inflate9End(&self->zst);
        self->is_initialised = 0;
    }
    Py_XDECREF(self->unused_data);
    Py_XDECREF(self->unconsumed_tail);
    Py_XDECREF(self->zdict);
    if (self->lock) {
        PyThread_free_lock(self->lock);
        self->lock = NULL;
    }
    if (self->eof_lock) {
        PyThread_free_lock(self->eof_lock);
        self->eof_lock = NULL;
    }

    PyTypeObject *tp = Py_TYPE(self);
    tp->tp_free((PyObject*)self);
    Py_DECREF(tp);
}

PyDoc_STRVAR(Inflater_doc, "A Deflate64 inflater.\n\n"
                                 "Inflater.__init__(self)\n"
                                 );

static int
Inflater_init(compobject *self, PyObject *args, PyObject *kwargs)
{
    int err;

    if (compobject_has_been_initialised(self)) {
        PyErr_SetString(PyExc_RuntimeError, init_twice_msg);
        return -1;
    }

    ACQUIRE_LOCK(self);
    /* Only called once. Another thread may have won the race. */
    if (self->has_been_initialised) {
        RELEASE_LOCK(self);
        PyErr_SetString(PyExc_RuntimeError, init_twice_msg);
        return -1;
    }

    self->zst.opaque = NULL;
    self->zst.zalloc = zlib_alloc;
    self->zst.zfree = zlib_free;
    self->zst.next_in = NULL;
    self->zst.avail_in = 0;

    err = inflate9Init2(&self->zst);
    if (err == Z_OK) {
        self->is_initialised = 1;
        compobject_mark_initialised(self);
    }
    RELEASE_LOCK(self);

    switch (err) {
        case Z_OK:
            return 0;
        case Z_STREAM_ERROR:
        case Z_MEM_ERROR:
            PyErr_NoMemory();
            return -1;
        default:
            PyErr_BadInternalCall();
            return -1;
    }
}

PyDoc_STRVAR(Inflater_inflate_doc, "inflate()\n"
             "----\n"
             "Inflate a Deflate64 compressed data.");

static PyObject *
Inflater_inflate(compobject *self,  PyObject *args, PyObject *kwargs) {
    static char *kwlist[] = {"data", "max_length", NULL};
    Py_buffer data;
    int max_length = 0;
    PyObject *RetVal = NULL;
    _BlocksOutputBuffer buffer = {.list = NULL};
    Py_ssize_t ibuflen;
    int err = Z_OK;
    int initialised;
    int completed = 0;
    uint32_t avail_out = 0;

    if (!PyArg_ParseTupleAndKeywords(args, kwargs,
                                     "y*|i:Inflater.inflate", kwlist,
                                     &data, &max_length)) {
        return NULL;
    }

    if (max_length < 0) {
        PyBuffer_Release(&data);
        PyErr_SetString(PyExc_ValueError, "max_length must be non-negative");
        return NULL;
    } else if (max_length == 0) {
        max_length = -1;
    }

    /* Allocate before taking the lock, as in Deflater_deflate(). */
    Byte FAR *init_next_out = NULL;
    uint32_t init_avail_out = 0;
    if (OutputBuffer_InitAndGrow(&buffer, max_length, &init_next_out, &init_avail_out) < 0) {
        OutputBuffer_OnError(&buffer);
        PyBuffer_Release(&data);
        return NULL;
    }

    ACQUIRE_LOCK(self);

    initialised = self->is_initialised;
    if (!initialised) {
        goto done;
    }

    self->zst.next_in = data.buf;
    self->zst.next_out = init_next_out;
    self->zst.avail_out = init_avail_out;
    ibuflen = data.len;

    do {
        arrange_input_buffer(&self->zst, &ibuflen);

        do {
            if (self->zst.avail_out == 0) {
                if (OutputBuffer_GetDataSize(&buffer, self->zst.avail_out) == max_length) {
                    goto save;
                }
                if (OutputBuffer_Grow(&buffer, &self->zst.next_out, &self->zst.avail_out) < 0) {
                    goto done;
                }
            }

            Py_BEGIN_ALLOW_THREADS
            err = inflate9(&self->zst, Z_NO_FLUSH);
            Py_END_ALLOW_THREADS

            switch (err) {
                case Z_OK:            /* fall through */
                case Z_BUF_ERROR:     /* fall through */
                case Z_STREAM_END:
                    break;
                default:
                    goto save;
            }
        } while (self->zst.avail_out == 0);
    } while (err != Z_STREAM_END && ibuflen != 0);

save:
    if (save_unconsumed_input(self, &data, err) < 0) {
        goto done;
    }
    if (err == Z_STREAM_END) {
        compobject_set_eof(self, 1);
    }
    avail_out = self->zst.avail_out;
    completed = 1;

done:
    RELEASE_LOCK(self);
    PyBuffer_Release(&data);

    if (!initialised) {
        PyErr_SetString(PyExc_ValueError, "Inflater is not initialized");
    } else if (completed) {
        if (err == Z_OK || err == Z_BUF_ERROR || err == Z_STREAM_END) {
            RetVal = OutputBuffer_Finish(&buffer, avail_out);
        } else {
            // Z_STREAM_ERROR (-2)
            // Z_DATA_ERROR   (-3): case BAD
            // Z_MEM_ERROR    (-4): case MEM
            PyErr_Format(PyExc_ValueError, "while decompressing data: error code is %d", err);
        }
    }
    if (RetVal == NULL) {
        OutputBuffer_OnError(&buffer);
    }
    return RetVal;
}


static PyObject *
compobject_get_eof(compobject *self, void *closure)
{
    char eof;
    PyThread_acquire_lock(self->eof_lock, 1);
    eof = self->eof;
    PyThread_release_lock(self->eof_lock);
    return PyBool_FromLong(eof);
}


static PyMethodDef Deflater_methods[] = {
        {"deflate", (PyCFunction)Deflater_deflate,
                METH_VARARGS|METH_KEYWORDS, Deflater_deflate_doc},
        {"flush", (PyCFunction)Deflater_flush,
                METH_VARARGS|METH_KEYWORDS, Deflater_flush_doc},
        {NULL, NULL, 0, NULL}
};

PyDoc_STRVAR(Deflater_eof__doc, "True if the end-of-stream marker has been reached.");

static PyGetSetDef Deflater_getset[] = {
        {"eof", (getter)compobject_get_eof, NULL, Deflater_eof__doc, NULL},
        {NULL}
};

static PyMethodDef Inflater_methods[] = {
        {"inflate", (PyCFunction)Inflater_inflate,
                     METH_VARARGS|METH_KEYWORDS, Inflater_inflate_doc},
        {NULL, NULL, 0, NULL}
};

PyDoc_STRVAR(Inflater_eof__doc, "True if the end-of-stream marker has been reached.");

static PyGetSetDef Inflater_getset[] = {
    {"eof", (getter)compobject_get_eof, NULL, Inflater_eof__doc, NULL},
    {NULL}
};


static PyType_Slot Deflater_slots[] = {
        {Py_tp_new, Deflater_new},
        {Py_tp_dealloc, Deflater_dealloc},
        {Py_tp_traverse, compobject_traverse},
        {Py_tp_init, Deflater_init},
        {Py_tp_methods, Deflater_methods},
        {Py_tp_getset, Deflater_getset},
        {Py_tp_doc, (char *)Deflater_doc},
        {0, 0}
};

static PyType_Slot Inflater_slots[] = {
    {Py_tp_new, Inflater_new},
    {Py_tp_dealloc, Inflater_dealloc},
    {Py_tp_traverse, compobject_traverse},
    {Py_tp_init, Inflater_init},
    {Py_tp_methods, Inflater_methods},
    {Py_tp_getset, Inflater_getset},
    {Py_tp_doc, (char *)Inflater_doc},
    {0, 0}
};

static PyType_Spec Deflater_type_spec = {
        .name = "_inflate64.Deflater",
        .basicsize = sizeof(compobject),
        .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC,
        .slots = Deflater_slots,
};

static PyType_Spec Inflater_type_spec = {
        .name = "_inflate64.Inflater",
        .basicsize = sizeof(compobject),
        .flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC,
        .slots = Inflater_slots,
};

/* --------------------
     Initialize code
   -------------------- */

static int
_inflate64_traverse(PyObject *module, visitproc visit, void *arg)
{
    _inflate64_state *state = get_inflate64_state(module);
    if (state != NULL) {
        Py_VISIT(state->Inflate64Error);
        Py_VISIT(state->Deflate64_type);
        Py_VISIT(state->Inflate64_type);
    }
    return 0;
}

static int
_inflate64_clear(PyObject *module)
{
    _inflate64_state *state = get_inflate64_state(module);
    if (state != NULL) {
        Py_CLEAR(state->Inflate64Error);
        Py_CLEAR(state->Deflate64_type);
        Py_CLEAR(state->Inflate64_type);
    }
    return 0;
}

static void
_inflate64_free(void *module) {
    _inflate64_clear((PyObject *)module);
}


static inline int
add_type_to_module(PyObject *module, const char *name,
                   PyType_Spec *type_spec, PyTypeObject **dest)
{
    PyObject *temp;

    temp = PyType_FromModuleAndSpec(module, type_spec, NULL);
    if (temp == NULL) {
        return -1;
    }
    if (PyObject_SetAttrString(module, name, temp) < 0) {
        Py_DECREF(temp);
        return -1;
    }

    *dest = (PyTypeObject*) temp;

    return 0;
}

PyDoc_STRVAR(Inflate64Error_doc,
             "Raised when compression fails, such as using a Deflater after flush().\n\n"
             "Corresponds to zlib.error. It is a subclass of RuntimeError.");

static int
_inflate64_exec(PyObject *module)
{
    _inflate64_state *state = get_inflate64_state(module);
    if (state == NULL) {
        return -1;
    }
    state->Inflate64Error = PyErr_NewExceptionWithDoc("inflate64.error", Inflate64Error_doc,
                                                      PyExc_RuntimeError, NULL);
    if (state->Inflate64Error == NULL) {
        return -1;
    }
    if (PyObject_SetAttrString(module, "error", state->Inflate64Error) < 0) {
        return -1;
    }
    if (add_type_to_module(module,
                           "Deflater",
                           &Deflater_type_spec,
                           &state->Deflate64_type) < 0) {
        return -1;
    }
    if (add_type_to_module(module,
                           "Inflater",
                           &Inflater_type_spec,
                           &state->Inflate64_type) < 0) {
        return -1;
    }
    return 0;
}

static PyModuleDef_Slot _inflate64_slots[] = {
    {Py_mod_exec, _inflate64_exec},
#ifdef Py_mod_multiple_interpreters
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
#endif
#ifdef Py_mod_gil
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
#endif
    {0, NULL}
};

static PyModuleDef _inflate64module = {
    PyModuleDef_HEAD_INIT,
    .m_name = "_inflate64",
    .m_size = sizeof(_inflate64_state),
    .m_slots = _inflate64_slots,
    .m_traverse = _inflate64_traverse,
    .m_clear = _inflate64_clear,
    .m_free = _inflate64_free
};

PyMODINIT_FUNC
PyInit__inflate64(void) {
    return PyModuleDef_Init(&_inflate64module);
}
