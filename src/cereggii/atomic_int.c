// SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
//
// SPDX-License-Identifier: Apache-2.0

#include <stdatomic.h>
#include <cereggii/atomic_int.h>
#include <cereggii/constants.h>
#include <cereggii/thread_handle.h>
#include <cereggii/internal/atomic_int.h>
#include <cereggii/vendor/pythoncapi_compat/pythoncapi_compat.h>


int
AtomicInt64_ConvertToCLongOrSetException(PyObject *py_integer /* borrowed */, int64_t *integer)
{
    assert(integer != NULL);
    if (py_integer == NULL)
        return 0;

    const int error = PyLong_AsInt64(py_integer, integer);
    if (error)
        return 0;
    return 1;
}

int
AtomicInt64_AddOrSetOverflow(int64_t current, int64_t to_add, int64_t *result)
{
#if defined(__GNUC__) || defined(__clang__)
    int overflowed = __builtin_add_overflow(current, to_add, result);
#else
    int overflowed = 0;
    if ((to_add > 0 && current > INT64_MAX - to_add) ||
        (to_add < 0 && current < INT64_MIN - to_add)) {
        overflowed = 1;
    } else {
        *result = current + to_add;
    }
#endif

    if (overflowed) {
        PyErr_SetObject(
            PyExc_OverflowError,
            PyUnicode_FromFormat("%ld + %ld > %ld == (2 ** 63) - 1 "
                                 "or %ld + %ld < %ld", current, to_add, INT64_MAX, current, to_add, INT64_MIN)
        );
    }

    return overflowed;
}

int
AtomicInt64_SubOrSetOverflow(int64_t current, int64_t to_sub, int64_t *result)
{
#if defined(__GNUC__) || defined(__clang__)
    int overflowed = __builtin_sub_overflow(current, to_sub, result);
#else
    int overflowed = 0;
    if ((to_sub < 0 && current > INT64_MAX + to_sub) ||
        (to_sub > 0 && current < INT64_MIN + to_sub)) {
        overflowed = 1;
    } else {
        *result = current - to_sub;
    }
#endif

    if (overflowed) {
        PyErr_SetObject(
            PyExc_OverflowError,
            PyUnicode_FromFormat("%ld - %ld > %ld == (2 ** 63) - 1 "
                                 "or %ld - %ld < %ld", current, to_sub, INT64_MAX, current, to_sub, INT64_MIN)
        );
    }

    return overflowed;
}

int
AtomicInt64_MulOrSetOverflow(int64_t current, int64_t to_mul, int64_t *result)
{
#if defined(__GNUC__) || defined(__clang__)
    int overflowed = __builtin_mul_overflow(current, to_mul, result);
#else
    int overflowed = 0;
    if (current > 0) {
        if (to_mul > 0) {
            if (current > INT64_MAX / to_mul) overflowed = 1;
        } else {
            if (to_mul < INT64_MIN / current) overflowed = 1;
        }
    } else {
        if (to_mul > 0) {
            if (current < INT64_MIN / to_mul) overflowed = 1;
        } else {
            if (current != 0 && to_mul < INT64_MAX / current) overflowed = 1;
        }
    }
    if (!overflowed) {
        *result = current * to_mul;
    }
#endif

    if (overflowed) {
        PyErr_SetObject(
            PyExc_OverflowError,
            PyUnicode_FromFormat("%ld * %ld > %ld == (2 ** 63) - 1 "
                                 "or %ld * %ld < %ld", current, to_mul, INT64_MAX, current, to_mul, INT64_MIN)
        );
    }

    return overflowed;
}

int
AtomicInt64_DivOrSetException(int64_t current, int64_t to_div, int64_t *result)
{
    int overflowed = 0;

    if (to_div == 0) {
        PyErr_SetString(PyExc_ZeroDivisionError, "division by zero");
        return 1;
    }

#if (INT64_MIN != -INT64_MAX)  // => two's complement
    overflowed = (current == INT64_MIN && to_div == -1);
#endif

    *result = current / to_div;

    if (overflowed) {
        PyErr_SetObject(
            PyExc_OverflowError,
            PyUnicode_FromFormat("%ld / %ld > %ld == (2 ** 63) - 1 "
                                 "or %ld / %ld < %ld", current, to_div, INT64_MAX, current, to_div, INT64_MIN)
        );
    }

    return overflowed;
}

int
AtomicInt64_InitBounds(void)
{
    PyObject *min_value = NULL;
    PyObject *max_value = NULL;

    min_value = PyLong_FromInt64(INT64_MIN);
    if (min_value == NULL)
        goto fail;

    max_value = PyLong_FromInt64(INT64_MAX);
    if (max_value == NULL)
        goto fail;

    if (PyDict_SetItemString(AtomicInt64_Type.tp_dict, "MIN_VALUE", min_value) < 0)
        goto fail;
    if (PyDict_SetItemString(AtomicInt64_Type.tp_dict, "MAX_VALUE", max_value) < 0)
        goto fail;

    Py_DECREF(min_value);
    Py_DECREF(max_value);
    return 0;

    fail:
    Py_XDECREF(min_value);
    Py_XDECREF(max_value);
    return -1;
}

int
AtomicInt64_init(AtomicInt64 *self, PyObject *args, PyObject *kwargs)
{
    PyObject *py_integer = NULL;

    char *kw_list[] = {"initial_value", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O", kw_list, &py_integer))
        goto fail;

    if (py_integer != NULL) {
        int64_t integer = self->integer;
        if (!AtomicInt64_ConvertToCLongOrSetException(py_integer, &integer))
            goto fail;
        self->integer = integer;
    } else {
        self->integer = 0;
    }

    return 0;

    fail:
    return -1;
}

void
AtomicInt64_dealloc(AtomicInt64 *self)
{
    Py_TYPE(self)->tp_free((PyObject *) self);
}


int64_t
AtomicInt64_Get(AtomicInt64 *self)
{
    return self->integer;
}

PyObject *
AtomicInt64_Get_callable(AtomicInt64 *self)
{
    int64_t integer = self->integer;

    return PyLong_FromInt64(integer);  // NULL on error => return NULL
}

void
AtomicInt64_Set(AtomicInt64 *self, int64_t desired)
{
    int64_t current = self->integer;

    while (!atomic_compare_exchange_strong_explicit((_Atomic(int64_t) *) &self->integer, &current, desired, memory_order_acq_rel, memory_order_acquire)) {
        current = self->integer;
    }
}

PyObject *
AtomicInt64_Set_callable(AtomicInt64 *self, PyObject *py_integer)
{
    assert(py_integer != NULL);

    int64_t desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(py_integer, &desired))
        goto fail;

    AtomicInt64_Set(self, desired);

    Py_RETURN_NONE;
    fail:
    return NULL;
}

int
AtomicInt64_CompareAndSet(AtomicInt64 *self, int64_t expected, int64_t desired)
{
    return atomic_compare_exchange_strong_explicit((_Atomic(int64_t) *) &self->integer, &expected, desired, memory_order_acq_rel, memory_order_acquire);
}

static int
compare_and_set_callable(AtomicInt64 *self, PyObject *args, PyObject *kwargs, PyObject **py_expected, PyObject **py_desired)
{
    *py_expected = NULL;
    *py_desired = NULL;
    int64_t expected;
    int64_t desired;

    char *kw_list[] = {"expected", "desired", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO", kw_list, py_expected, py_desired)) {
        return -1;
    }

    if (!AtomicInt64_ConvertToCLongOrSetException(*py_expected, &expected)
        || !AtomicInt64_ConvertToCLongOrSetException(*py_desired, &desired))
        return -1;

    return AtomicInt64_CompareAndSet(self, expected, desired);
}

PyObject *
AtomicInt64_CompareAndSet_callable(AtomicInt64 *self, PyObject *args, PyObject *kwargs)
{
    PyObject *py_expected, *py_desired;
    int result = compare_and_set_callable(self, args, kwargs, &py_expected, &py_desired);
    if (result < 0) {
        return NULL;
    }
    if (result == 0) {
        Py_RETURN_FALSE;
    }
    Py_RETURN_TRUE;
}

PyObject *
AtomicInt64_CompareAndSetOrRaise_callable(AtomicInt64 *self, PyObject *args, PyObject *kwargs)
{
    PyObject *py_expected, *py_desired;
    int result = compare_and_set_callable(self, args, kwargs, &py_expected, &py_desired);
    if (result < 0) {
        return NULL;
    }
    if (result == 0) {
        PyObject *error = PyUnicode_FromFormat("self.get() != %R", py_expected);
        if (error == NULL)
            return NULL;
        PyErr_SetObject(Cereggii_ExpectationFailed, error);
        Py_DECREF(error);
        return NULL;
    }
    Py_RETURN_NONE;
}

int64_t
AtomicInt64_GetAndSet(AtomicInt64 *self, int64_t desired)
{
    return atomic_exchange_explicit((_Atomic(int64_t) *) &self->integer, desired, memory_order_acq_rel);
}

PyObject *
AtomicInt64_GetAndSet_callable(AtomicInt64 *self, PyObject *args, PyObject *kwargs)
{
    PyObject *py_integer = NULL;
    int64_t desired;

    char *kw_list[] = {"desired", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O", kw_list, &py_integer)) {
        return NULL;
    }

    if (!AtomicInt64_ConvertToCLongOrSetException(py_integer, &desired))
        return NULL;

    int64_t previous = AtomicInt64_GetAndSet(self, desired);

    return PyLong_FromInt64(previous);  // may fail and return NULL
}

int64_t
AtomicInt64_IncrementAndGet(AtomicInt64 *self, int64_t other, int *overflow)
{
    int64_t current, desired;

    do {
        current = AtomicInt64_Get(self);

        if ((*overflow = AtomicInt64_AddOrSetOverflow(current, other, &desired)))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    return desired;
    fail:
    return -1;
}

PyObject *
AtomicInt64_IncrementAndGet_callable(AtomicInt64 *self, PyObject *args)
{
    int overflow;
    int64_t other, desired;
    PyObject *py_other = NULL;

    if (!PyArg_ParseTuple(args, "|O", &py_other))
        goto fail;

    if (py_other == NULL || py_other == Py_None) {
        other = 1;
    } else {
        if (!AtomicInt64_ConvertToCLongOrSetException(py_other, &other))
            goto fail;
    }

    desired = AtomicInt64_IncrementAndGet(self, other, &overflow);

    if (overflow)
        goto fail;

    return PyLong_FromInt64(desired);
    fail:
    return NULL;
}

int64_t
AtomicInt64_GetAndIncrement(AtomicInt64 *self, int64_t other, int *overflow)
{
    int64_t current, desired;

    do {
        current = AtomicInt64_Get(self);

        if ((*overflow = AtomicInt64_AddOrSetOverflow(current, other, &desired)))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    return current;
    fail:
    return -1;
}

PyObject *
AtomicInt64_GetAndIncrement_callable(AtomicInt64 *self, PyObject *args)
{
    int overflow;
    int64_t other, desired;
    PyObject *py_other = NULL;

    if (!PyArg_ParseTuple(args, "|O", &py_other))
        goto fail;

    if (py_other == NULL || py_other == Py_None) {
        other = 1;
    } else {
        if (!AtomicInt64_ConvertToCLongOrSetException(py_other, &other))
            goto fail;
    }

    desired = AtomicInt64_GetAndIncrement(self, other, &overflow);

    if (overflow)
        goto fail;

    return PyLong_FromInt64(desired);
    fail:
    return NULL;
}

int64_t
AtomicInt64_DecrementAndGet(AtomicInt64 *self, int64_t other, int *overflow)
{
    int64_t current, desired;

    do {
        current = AtomicInt64_Get(self);

        if ((*overflow = AtomicInt64_SubOrSetOverflow(current, other, &desired)))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    return desired;
    fail:
    return -1;
}

PyObject *
AtomicInt64_DecrementAndGet_callable(AtomicInt64 *self, PyObject *args)
{
    int overflow;
    int64_t other, desired;
    PyObject *py_other = NULL;

    if (!PyArg_ParseTuple(args, "|O", &py_other))
        goto fail;

    if (py_other == NULL || py_other == Py_None) {
        other = 1;
    } else {
        if (!AtomicInt64_ConvertToCLongOrSetException(py_other, &other))
            goto fail;
    }

    desired = AtomicInt64_DecrementAndGet(self, other, &overflow);

    if (overflow)
        goto fail;

    return PyLong_FromInt64(desired);
    fail:
    return NULL;
}

int64_t
AtomicInt64_GetAndDecrement(AtomicInt64 *self, int64_t other, int *overflow)
{
    int64_t current, desired;

    do {
        current = AtomicInt64_Get(self);

        if ((*overflow = AtomicInt64_SubOrSetOverflow(current, other, &desired)))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    return current;
    fail:
    return -1;
}

PyObject *
AtomicInt64_GetAndDecrement_callable(AtomicInt64 *self, PyObject *args)
{
    int overflow;
    int64_t other, desired;
    PyObject *py_other = NULL;

    if (!PyArg_ParseTuple(args, "|O", &py_other))
        goto fail;

    if (py_other == NULL || py_other == Py_None) {
        other = 1;
    } else {
        if (!AtomicInt64_ConvertToCLongOrSetException(py_other, &other))
            goto fail;
    }

    desired = AtomicInt64_GetAndDecrement(self, other, &overflow);

    if (overflow)
        goto fail;

    return PyLong_FromInt64(desired);
    fail:
    return NULL;
}

int64_t
AtomicInt64_GetAndUpdate(AtomicInt64 *self, PyObject *callable, int *error)
{
    int64_t current, desired;
    PyObject *py_current = NULL, *py_desired = NULL;
    *error = 0;

    do {
        current = AtomicInt64_Get(self);
        py_current = PyLong_FromInt64(current);

        if (py_current == NULL)
            goto fail;

        py_desired = PyObject_CallOneArg(callable, py_current);

        if (!AtomicInt64_ConvertToCLongOrSetException(py_desired, &desired))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    return current;
    fail:
    *error = 1;
    return -1;
}

PyObject *
AtomicInt64_GetAndUpdate_callable(AtomicInt64 *self, PyObject *callable)
{
    int error;
    int64_t desired;

    desired = AtomicInt64_GetAndUpdate(self, callable, &error);

    if (error)
        goto fail;

    return PyLong_FromInt64(desired);
    fail:
    return NULL;
}

int64_t
AtomicInt64_UpdateAndGet(AtomicInt64 *self, PyObject *callable, int *error)
{
    int64_t current, desired;
    PyObject *py_current = NULL, *py_desired = NULL;
    *error = 0;

    do {
        current = AtomicInt64_Get(self);
        py_current = PyLong_FromInt64(current);

        if (py_current == NULL)
            goto fail;

        py_desired = PyObject_CallOneArg(callable, py_current);

        if (!AtomicInt64_ConvertToCLongOrSetException(py_desired, &desired))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    return desired;
    fail:
    *error = 1;
    return -1;
}

PyObject *
AtomicInt64_UpdateAndGet_callable(AtomicInt64 *self, PyObject *callable)
{
    int error;
    int64_t desired;

    desired = AtomicInt64_UpdateAndGet(self, callable, &error);

    if (error)
        goto fail;

    return PyLong_FromInt64(desired);
    fail:
    return NULL;
}


PyObject *
AtomicInt64_GetHandle(AtomicInt64 *self)
{
    ThreadHandle *handle = NULL;
    PyObject *args = NULL;

    handle = (ThreadHandle *) ThreadHandle_new(&ThreadHandle_Type, NULL, NULL);
    if (handle == NULL) {
        PyErr_NoMemory();
        goto fail;
    }

    args = Py_BuildValue("(O)", self);
    if (args == NULL)
        goto fail;
    if (ThreadHandle_init(handle, args, NULL) < 0)
        goto fail;
    Py_DECREF(args);
    return (PyObject *) handle;

    fail:
    Py_XDECREF(args);
    return NULL;
}

Py_hash_t
AtomicInt64_Hash(AtomicInt64 *self)
{
    return Py_HashPointer(self);
}


#define ATOMICINT64_BIN_OP(op) \
    PyObject * \
    AtomicInt64_##op(AtomicInt64 *self, PyObject *other) { \
        PyObject *current = NULL; \
\
        if (PyObject_IsInstance(other, (PyObject *) &AtomicInt64_Type)) { \
            /* this is a reflected binary operation => atomic int is in the second argument */ \
            other = AtomicInt64_Get_callable((AtomicInt64 *) other); \
            current = (PyObject *) self; \
        } \
        else { \
            current = AtomicInt64_Get_callable(self); \
        } \
\
        if (current == NULL || other == NULL) \
            goto fail; \
\
        return PyNumber_##op(current, other); \
        fail: \
        return NULL; \
    }

ATOMICINT64_BIN_OP(Add)
ATOMICINT64_BIN_OP(Subtract)
ATOMICINT64_BIN_OP(Multiply)
ATOMICINT64_BIN_OP(Remainder)
ATOMICINT64_BIN_OP(Divmod)

PyObject *
AtomicInt64_Power(AtomicInt64 *self, PyObject *other, PyObject *mod)
{
    PyObject *current = NULL;

    if (PyObject_IsInstance(other, (PyObject *) &AtomicInt64_Type)) {
        /* this is a reflected binary operation => atomic int is in the second argument */
        other = AtomicInt64_Get_callable((AtomicInt64 *) other);
        current = (PyObject *) self;
    }
    else {
        current = AtomicInt64_Get_callable(self);
    }

    if (current == NULL || other == NULL)
        goto fail;

    return PyNumber_Power(current, other, mod);
    fail:
    return NULL;
}

PyObject *
AtomicInt64_Negative(AtomicInt64 *self)
{
    PyObject *current = NULL;

    current = AtomicInt64_Get_callable(self);

    if (current == NULL)
        goto fail;

    return PyNumber_Negative(current);
    fail:
    return NULL;
}

PyObject *
AtomicInt64_Positive(AtomicInt64 *self)
{
    PyObject *current = NULL;

    current = AtomicInt64_Get_callable(self);

    if (current == NULL)
        goto fail;

    return PyNumber_Positive(current);
    fail:
    return NULL;
}

PyObject *
AtomicInt64_Absolute(AtomicInt64 *self)
{
    PyObject *current = NULL;

    current = AtomicInt64_Get_callable(self);

    if (current == NULL)
        goto fail;

    return PyNumber_Absolute(current);
    fail:
    return NULL;
}

int
AtomicInt64_Bool(AtomicInt64 *self)
{
    int64_t current = AtomicInt64_Get(self);

    if (current)
        return 1;
    else
        return 0;
}

PyObject *
AtomicInt64_Invert(AtomicInt64 *self)
{
    PyObject *current = NULL;

    current = AtomicInt64_Get_callable(self);

    if (current == NULL)
        goto fail;

    return PyNumber_Invert(current);
    fail:
    return NULL;
}

ATOMICINT64_BIN_OP(Lshift)
ATOMICINT64_BIN_OP(Rshift)
ATOMICINT64_BIN_OP(And)
ATOMICINT64_BIN_OP(Xor)
ATOMICINT64_BIN_OP(Or)

PyObject *
AtomicInt64_Int(AtomicInt64 *self)
{
    return AtomicInt64_Get_callable(self);
}

PyObject *
AtomicInt64_Float(AtomicInt64 *self)
{
    PyObject *current = NULL;

    current = AtomicInt64_Get_callable(self);

    if (current == NULL)
        goto fail;

    return PyNumber_Float(current);
    fail:
    return NULL;
}

ATOMICINT64_BIN_OP(FloorDivide)
ATOMICINT64_BIN_OP(TrueDivide)

PyObject *
AtomicInt64_Index(AtomicInt64 *self)
{
    PyObject *current = NULL;

    current = AtomicInt64_Get_callable(self);

    if (current == NULL)
        goto fail;

    return PyNumber_Index(current);
    fail:
    return NULL;
}


PyObject *
AtomicInt64_InplaceAdd_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);

        if (AtomicInt64_AddOrSetOverflow(current, amount, &desired))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceAdd(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceAdd_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceSubtract_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);

        if (AtomicInt64_SubOrSetOverflow(current, amount, &desired))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceSubtract(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceSubtract_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceMultiply_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);

        if (AtomicInt64_MulOrSetOverflow(current, amount, &desired))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceMultiply(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceMultiply_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceRemainder_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    if (amount == 0) {
        PyErr_SetString(PyExc_ZeroDivisionError, "division by zero");
        return NULL;
    }

    do {
        current = AtomicInt64_Get(self);
        desired = current % amount;
    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceRemainder(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceRemainder_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplacePower_internal(AtomicInt64 *self, PyObject *other, PyObject *mod, int do_refcount)
{
    int64_t current, desired;
    PyObject *py_current, *py_desired = NULL;

    do {
        current = AtomicInt64_Get(self);
        py_current = PyLong_FromInt64(current);

        if (py_current == NULL)
            goto fail;

        py_desired = PyNumber_Power(py_current, other, mod);
        if (py_desired == NULL)
            goto fail;

        if (!AtomicInt64_ConvertToCLongOrSetException(py_desired, &desired))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    Py_DECREF(py_current);
    Py_DECREF(py_desired);
    return (PyObject *) self;
    fail:
    Py_XDECREF(py_current);
    Py_XDECREF(py_desired);
    return NULL;
}

PyObject *
AtomicInt64_InplacePower(AtomicInt64 *self, PyObject *other, PyObject *mod)
{
    return AtomicInt64_InplacePower_internal(self, other, mod, 1);
}

PyObject *
AtomicInt64_InplaceLshift_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);
        desired = current << amount;  // todo: raise overflow?
    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceLshift(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceLshift_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceRshift_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);
        desired = current >> amount;
    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceRshift(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceRshift_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceAnd_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);
        desired = current & amount;
    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceAnd(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceAnd_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceXor_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);
        desired = current ^ amount;
    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceXor(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceXor_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceOr_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);
        desired = current | amount;
    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceOr(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceOr_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceFloorDivide_internal(AtomicInt64 *self, PyObject *other, int do_refcount)
{
    int64_t amount, current, desired;

    if (!AtomicInt64_ConvertToCLongOrSetException(other, &amount))
        goto fail;

    do {
        current = AtomicInt64_Get(self);

        if (AtomicInt64_DivOrSetException(current, amount, &desired))
            goto fail;

    } while (!AtomicInt64_CompareAndSet(self, current, desired));

    if (do_refcount)
        Py_XINCREF(self);

    return (PyObject *) self;
    fail:
    return NULL;
}

PyObject *
AtomicInt64_InplaceFloorDivide(AtomicInt64 *self, PyObject *other)
{
    return AtomicInt64_InplaceFloorDivide_internal(self, other, 1);
}

PyObject *
AtomicInt64_InplaceTrueDivide(AtomicInt64 *Py_UNUSED(self), PyObject *Py_UNUSED(other))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "AtomicInt64 cannot store float(), use AtomicInt64() //= int() instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_MatrixMultiply(AtomicInt64 *self, PyObject *other)
{
    // just raise an exception; because it's supposed to be unsupported:
    // see https://peps.python.org/pep-0465/#non-definitions-for-built-in-types
    // bonus: raise the same exception as `int(...) @ other`

    if (PyObject_IsInstance(other, (PyObject *) &AtomicInt64_Type)) {
        /* this is a reflected binary operation => atomic int is in the second argument */
        other = (PyObject *) self;
    }

    return PyNumber_MatrixMultiply(PyLong_FromInt64(0), other);
}

PyObject *
AtomicInt64_InplaceMatrixMultiply(AtomicInt64 *Py_UNUSED(self), PyObject *other)
{
    return PyNumber_InPlaceMatrixMultiply(PyLong_FromInt64(0), other);
}

PyObject *
AtomicInt64_RichCompare(AtomicInt64 *self, PyObject *other, int op)
{
    PyObject *current = NULL;

    current = AtomicInt64_Get_callable(self);

    if (current == NULL)
        goto fail;

    return PyObject_RichCompare(current, other, op);

    fail:
    return NULL;
}

PyObject *
AtomicInt64_AsIntegerRatio(AtomicInt64 *Py_UNUSED(self))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().as_integer_ratio instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_BitLength(AtomicInt64 *Py_UNUSED(self))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().bit_length instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Conjugate(AtomicInt64 *Py_UNUSED(self))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().conjugate instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_FromBytes(AtomicInt64 *Py_UNUSED(self), PyObject *Py_UNUSED(args), PyObject *Py_UNUSED(kwargs))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use int.from_bytes instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_ToBytes(AtomicInt64 *Py_UNUSED(self), PyObject *Py_UNUSED(args), PyObject *Py_UNUSED(kwargs))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().to_bytes instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Denominator_Get(AtomicInt64 *Py_UNUSED(self), void *Py_UNUSED(closure))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().denominator.__get__ instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Denominator_Set(AtomicInt64 *Py_UNUSED(self), PyObject *Py_UNUSED(value), void *Py_UNUSED(closure))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().denominator.__set__ instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Numerator_Get(AtomicInt64 *Py_UNUSED(self), void *Py_UNUSED(closure))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().numerator.__get__ instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Numerator_Set(AtomicInt64 *Py_UNUSED(self), PyObject *Py_UNUSED(value), void *Py_UNUSED(closure))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().numerator.__set__ instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Imag_Get(AtomicInt64 *Py_UNUSED(self), void *Py_UNUSED(closure))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().imag.__get__ instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Imag_Set(AtomicInt64 *Py_UNUSED(self), PyObject *Py_UNUSED(value), void *Py_UNUSED(closure))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().imag.__set__ instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Real_Get(AtomicInt64 *Py_UNUSED(self), void *Py_UNUSED(closure))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().real.__get__ instead."
    );
    return NULL;
}

PyObject *
AtomicInt64_Real_Set(AtomicInt64 *Py_UNUSED(self), PyObject *Py_UNUSED(value), void *Py_UNUSED(closure))
{
    PyErr_SetString(
        PyExc_NotImplementedError,
        "use AtomicInt64().get().real.__set__ instead."
    );
    return NULL;
}

