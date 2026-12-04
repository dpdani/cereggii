// SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
//
// SPDX-License-Identifier: Apache-2.0

#include <stdatomic.h>
#include <cereggii/atomic_ref.h>
#include <cereggii/constants.h>
#include <cereggii/thread_handle.h>
#include <cereggii/internal/py_core.h>


PyObject *
AtomicRef_new(PyTypeObject *type, PyObject *Py_UNUSED(args), PyObject *Py_UNUSED(kwds))
{
    AtomicRef *self;
    self = (AtomicRef *) type->tp_alloc(type, 0);

    if (self == NULL)
        return NULL;

    atomic_store_explicit(&self->reference, Py_NewRef(Py_None), memory_order_release);

    return (PyObject *) self;
}

int
AtomicRef_init(AtomicRef *self, PyObject *args, PyObject *kwargs)
{
    PyObject *initial_value = NULL;

    char *kw_list[] = {"initial_value", NULL};

    if (args != NULL) {
        if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O", kw_list, &initial_value))
            goto fail;
    }

    if (initial_value != NULL) {
        _Py_SetWeakrefAndIncref(initial_value);
        // decref'ed in destructor
        atomic_store_explicit(&self->reference, initial_value, memory_order_release);
        Py_DECREF(Py_None);
    }
    return 0;

    fail:
    return -1;
}

int
AtomicRef_traverse(AtomicRef *self, visitproc visit, void *arg)
{
    Py_VISIT(self->reference);
    return 0;
}

int
AtomicRef_clear(AtomicRef *self)
{
    Py_CLEAR(self->reference);
    return 0;
}

void AtomicRef_dealloc(AtomicRef *self)
{
    PyObject_GC_UnTrack(self);
    AtomicRef_clear(self);
    Py_TYPE(self)->tp_free((PyObject *) self);
}


PyObject *
AtomicRef_Get(AtomicRef *self)
{
    PyObject *reference;
    reference = atomic_load_explicit(&self->reference, memory_order_acquire);

#ifndef Py_GIL_DISABLED
    Py_INCREF(reference);
#else
    while (!_Py_TryIncref(reference)) {
        reference = atomic_load_explicit(&self->reference, memory_order_acquire);
    }
#endif
    return reference;
}

PyObject *
AtomicRef_Set(AtomicRef *self, PyObject *desired)
{
    assert(desired != NULL);

    _Py_SetWeakrefAndIncref(desired);

    PyObject *current_reference;
    current_reference = AtomicRef_Get(self);
    PyObject *expected = current_reference;
    while (!atomic_compare_exchange_strong_explicit(&self->reference, &expected, desired, memory_order_acq_rel, memory_order_acquire)) {
        Py_DECREF(current_reference);
        current_reference = AtomicRef_Get(self);
    }

    Py_DECREF(current_reference);  // decrement for the AtomicRef_Get
    Py_DECREF(current_reference);  // decrement because not holding it anymore
    Py_RETURN_NONE;
}

int
AtomicRef_CompareAndSet(AtomicRef *self, PyObject *expected, PyObject *desired)
{
    assert(expected != NULL);
    assert(desired != NULL);

    _Py_SetWeakrefAndIncref(desired);
    PyObject *_expected = expected;
    int retval = atomic_compare_exchange_strong_explicit(&self->reference, &_expected, desired, memory_order_acq_rel, memory_order_acquire);
    if (retval) {
        Py_DECREF(expected);
        return 1;
    } else {
        Py_DECREF(desired);
        return 0;
    }
}

static int
compare_and_set_callable(AtomicRef *self, PyObject *args, PyObject *kwargs, PyObject **expected, PyObject **desired)
{
    *expected = NULL;
    *desired = NULL;

    char *kw_list[] = {"expected", "desired", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO", kw_list, expected, desired)) {
        return -1;
    }
    return AtomicRef_CompareAndSet(self, *expected, *desired);
}

PyObject *
AtomicRef_CompareAndSet_callable(AtomicRef *self, PyObject *args, PyObject *kwargs)
{
    PyObject *expected, *desired;
    int result = compare_and_set_callable(self, args, kwargs, &expected, &desired);
    if (result < 0)
        return NULL;
    if (result == 0) {
        Py_RETURN_FALSE;
    }
    Py_RETURN_TRUE;
}

PyObject *
AtomicRef_CompareAndSetOrRaise_callable(AtomicRef *self, PyObject *args, PyObject *kwargs)
{
    PyObject *expected, *desired;
    int result = compare_and_set_callable(self, args, kwargs, &expected, &desired);
    if (result < 0)
        return NULL;
    if (result == 0) {
        PyObject *error = PyUnicode_FromFormat("self.get() != %R", expected);
        if (error == NULL)
            return NULL;
        PyErr_SetObject(Cereggii_ExpectationFailed, error);
        Py_DECREF(error);
        return NULL;
    }
    Py_RETURN_NONE;
}

PyObject *
AtomicRef_GetAndSet(AtomicRef *self, PyObject *desired)
{
    assert(desired != NULL);

    _Py_SetWeakrefAndIncref(desired);
    PyObject *current_reference = atomic_exchange_explicit(&self->reference, desired, memory_order_acq_rel);
    // don't decref current_reference: passing it to python
    return current_reference;
}

PyObject *
AtomicRef_GetHandle(AtomicRef *self)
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
