// SPDX-FileCopyrightText: 2026-present dpdani <git@danieleparmeggiani.me>
//
// SPDX-License-Identifier: Apache-2.0

#include <stdatomic.h>
#include <string.h>
#include <cereggii/internal/atomic_dict.h>


PyObject *
AtomicDict_Snapshot(AtomicDict *self)
{
    // stage1: obj alloc
    AtomicDictSnapshot *snapshot = PyObject_GC_New(AtomicDictSnapshot, &AtomicDictSnapshot_Type);
    if (snapshot == NULL)
        return NULL;
    snapshot->meta = AtomicDictMeta_NewForSnapshot();
    if (snapshot->meta == NULL) {
        PyObject_GC_Del(snapshot);
        return NULL;
    }
    PyObject_GC_Track(snapshot);

    // stage2: get meta
    begin_synchronous_operation(self);
    AtomicDictMeta *source = (AtomicDictMeta *) AtomicRef_Get(self->metadata);
    if (source == NULL)
        goto fail;
    if (!Py_IS_TYPE(source, &AtomicDictMeta_Type)) {
        PyErr_SetString(PyExc_RuntimeError, "AtomicDict is not initialized");
        goto fail;
    }

    // stage3: copy meta
    AtomicDictMeta *dest = snapshot->meta;
    dest->log_size = source->log_size;

    size_t index_bytes = sizeof(uint64_t) * (size_t) SIZE_OF(source);
    dest->index = PyMem_RawMalloc(index_bytes);
    if (dest->index == NULL) {
        PyErr_NoMemory();
        goto fail;
    }

    memcpy(dest->index, source->index, index_bytes);

    int64_t num_pages = source->greatest_allocated_page + 1;
    assert(num_pages != 0);
    dest->pages = PyMem_RawMalloc(sizeof(AtomicDictPage *) * (size_t) num_pages);
    if (dest->pages == NULL) {
        PyErr_NoMemory();
        goto fail;
    }

    for (int64_t i = 0; i < num_pages; ++i) {
        AtomicDictPage *page = source->pages[i];
        Py_INCREF(page);
        dest->pages[i] = page;
        atomic_store_explicit((_Atomic(uint8_t) *) &page->frozen, 1, memory_order_release);
    }
    dest->greatest_allocated_page = source->greatest_allocated_page;

    end_synchronous_operation(self);
    Py_DECREF(source);
    return (PyObject *) snapshot;

    fail:
    end_synchronous_operation(self);
    Py_XDECREF(source);
    Py_DECREF(snapshot);
    return NULL;
}

PyObject *
AtomicDictSnapshot_GetItem(AtomicDictSnapshot *self, PyObject *key)
{
    // This snapshot owns the immutable page, so things can be simplified here.
    Py_hash_t hash = PyObject_Hash(key);
    if (hash == -1)
        return NULL;
    AtomicDictSearchResult result;
    lookup(self->meta, key, hash, &result, LOOKUP_ACQUIRE_NONE);
    if (result.error)
        return NULL;
    if (!result.found) {
        PyObject *error = PyObject_CallOneArg(PyExc_KeyError, key);
        if (error != NULL) {
            PyErr_SetObject(PyExc_KeyError, error);
            Py_DECREF(error);
        }
        return NULL;
    }
    Py_INCREF(result.entry.value);
    return result.entry.value;
}

int
AtomicDictSnapshot_traverse(AtomicDictSnapshot *self, visitproc visit, void *arg)
{
    Py_VISIT(self->meta);
    return 0;
}

int
AtomicDictSnapshot_clear(AtomicDictSnapshot *self)
{
    Py_CLEAR(self->meta);
    return 0;
}

void
AtomicDictSnapshot_dealloc(AtomicDictSnapshot *self)
{
    PyObject_GC_UnTrack(self);
    AtomicDictSnapshot_clear(self);
    Py_TYPE(self)->tp_free((PyObject *) self);
}
