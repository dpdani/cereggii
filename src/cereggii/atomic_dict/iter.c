// SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
//
// SPDX-License-Identifier: Apache-2.0

#define PY_SSIZE_T_CLEAN

#include <stdatomic.h>
#include <cereggii/atomic_dict.h>
#include <cereggii/constants.h>
#include <cereggii/internal/atomic_dict.h>
#include <cereggii/internal/py_core.h>


PyObject *
AtomicDict_FastIter(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    int partitions = 1, this_partition = 0;

    char *kw_list[] = {"partitions", "this_partition", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|ii", kw_list, &partitions, &this_partition))
        return NULL;

    if (partitions <= 0) {
        PyErr_SetString(PyExc_ValueError, "partitions <= 0");
        return NULL;
    }
    if (this_partition < 0 || this_partition >= partitions) {
        PyErr_SetString(PyExc_ValueError, "this_partition not in range(partitions)");
        return NULL;
    }

    PyTypeObject *type = &AtomicDictFastIterator_Type;
    AtomicDictFastIterator *iter = (AtomicDictFastIterator *) type->tp_alloc(type, 0);
    if (iter == NULL)
        return NULL;

    iter->dict = NULL;
    iter->meta = (AtomicDictMeta *) AtomicRef_Get(self->metadata);
    if (iter->meta == NULL) {
        Py_DECREF(iter);
        return NULL;
    }
    iter->dict = (AtomicDict *) Py_NewRef(self);
    iter->position = (uint64_t) this_partition * ATOMIC_DICT_ENTRIES_IN_PAGE;
    iter->partitions = partitions;

    return (PyObject *) iter;
}

int
AtomicDictFastIterator_traverse(PyObject *op, visitproc visit, void *arg)
{
    AtomicDictFastIterator *self = (AtomicDictFastIterator *) op;
    Py_VISIT(self->dict);
    Py_VISIT(self->meta);
    return 0;
}

int
AtomicDictFastIterator_clear(PyObject *op)
{
    AtomicDictFastIterator *self = (AtomicDictFastIterator *) op;
    Py_CLEAR(self->meta);
    Py_CLEAR(self->dict);
    return 0;
}

void
AtomicDictFastIterator_dealloc(AtomicDictFastIterator *self)
{
    PyObject_GC_UnTrack(self);
    AtomicDictFastIterator_clear((PyObject *) self);
    Py_TYPE(self)->tp_free((PyObject *) self);
}

PyObject *AtomicDictFastIterator_GetIter(AtomicDictFastIterator *self)
{
    Py_INCREF(self);
    return (PyObject *) self;
}

static PyObject *
yield_tuple(PyObject *key, PyObject *value)
{
    PyObject *pair = PyTuple_New(2);
    if (pair == NULL) {
        Py_DECREF(key);
        Py_DECREF(value);
        return NULL;
    }
    PyTuple_SET_ITEM(pair, 0, key);
    PyTuple_SET_ITEM(pair, 1, value);
    return pair;
}

static PyObject *
stop_iteration(AtomicDictFastIterator *self)
{
    self->position = UINT64_MAX;  // later calls to next(self) must raise StopIteration
    PyErr_SetNone(PyExc_StopIteration);
    return NULL;
}

PyObject *
AtomicDictFastIterator_Next(AtomicDictFastIterator *self)
{
    AtomicDictEntry *entry_p = NULL, entry = {
        .value = NULL,
    };

    AtomicDictMeta *meta = self->meta;
    if (meta == NULL)
        return stop_iteration(self);

    int64_t gap = atomic_load_explicit((_Atomic (int64_t) *) &meta->greatest_allocated_page, memory_order_acquire);
    if (gap < 0) {
        return stop_iteration(self);
    }

    while (entry.value == NULL) {
        if (page_of(self->position) > (uint64_t) gap) {
            return stop_iteration(self);
        }

        entry_p = get_entry_at(self->position, self->meta);
        read_entry(entry_p, &entry);
        if (entry.value != NULL && !(entry.flags & ENTRY_FLAGS_INSERTED)) {
            // need to check that the insertion has linearized
            AtomicDictSearchResult result;
            lookup_entry(meta, self->position, entry.hash, &result);
            if (!result.found) {
                entry.value = NULL;
            }
        }

        if (((self->position + 1) & (ATOMIC_DICT_ENTRIES_IN_PAGE - 1)) == 0) {
            self->position =
                (self->position & ~(ATOMIC_DICT_ENTRIES_IN_PAGE - 1))
                + ((uint64_t) self->partitions) * ATOMIC_DICT_ENTRIES_IN_PAGE;
        }
        else {
            self->position++;
        }
    }
    if (entry.key == NULL || !_Py_TryIncref(entry.key)) {
        goto concurrent_usage_detected;
    }
    if (entry.value == NULL || !_Py_TryIncref(entry.value)) {
        Py_DECREF(entry.key);
        goto concurrent_usage_detected;
    }
    assert(entry_p != NULL);
    if (atomic_load_explicit((_Atomic(PyObject *) *) &entry_p->key, memory_order_relaxed) == NULL
        || atomic_load_explicit((_Atomic(PyObject *) *) &entry_p->value, memory_order_relaxed) != entry.value) {
        Py_DECREF(entry.key);
        Py_DECREF(entry.value);
        goto concurrent_usage_detected;
    }
    return yield_tuple(entry.key, entry.value);
    concurrent_usage_detected:
    PyErr_SetString(Cereggii_ConcurrentUsageDetected, "please see https://dpdani.github.io/cereggii/api/AtomicDict/#cereggii._cereggii.AtomicDict.fast_iter");
    return NULL;
}
