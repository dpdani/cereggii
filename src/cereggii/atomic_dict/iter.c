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
        goto fail_parse;

    if (partitions <= 0) {
        PyErr_SetString(PyExc_ValueError, "partitions <= 0");
        goto fail_parse;
    }
    if (this_partition < 0 || this_partition >= partitions) {
        PyErr_SetString(PyExc_ValueError, "this_partition not in range(partitions)");
        goto fail_parse;
    }

    AtomicDictFastIterator *iter = NULL;
    Py_INCREF(self);

    iter = PyObject_New(AtomicDictFastIterator, &AtomicDictFastIterator_Type);
    if (iter == NULL)
        goto fail;
    iter->meta = NULL;
    iter->meta = (AtomicDictMeta *) AtomicRef_Get(self->metadata);
    if (iter->meta == NULL)
        goto fail;
    iter->dict = self;
    iter->position = this_partition * ATOMIC_DICT_ENTRIES_IN_PAGE;
    iter->partitions = partitions;

    return (PyObject *) iter;

    fail:
    Py_XDECREF(iter);
    Py_DECREF(self);
    fail_parse:
    return NULL;
}

void
AtomicDictFastIterator_dealloc(AtomicDictFastIterator *self)
{
    Py_CLEAR(self->dict);
    Py_CLEAR(self->meta);

    Py_TYPE(self)->tp_free((PyObject *) self);
}

PyObject *AtomicDictFastIterator_GetIter(AtomicDictFastIterator *self)
{
    Py_INCREF(self);
    return (PyObject *) self;
}

PyObject *
AtomicDictFastIterator_Next(AtomicDictFastIterator *self)
{
    AtomicDictEntry *entry_p = NULL, entry = {
        .value = NULL,
    };

    AtomicDictMeta *meta = self->meta;
    int64_t gap = atomic_load_explicit((_Atomic (int64_t) *) &meta->greatest_allocated_page, memory_order_acquire);
    if (gap < 0) {
        PyErr_SetNone(PyExc_StopIteration);
        return NULL;
    }

    AtomicDictPage *page = NULL;
    while (entry.value == NULL) {
        if (page_of(self->position) > (uint64_t) gap) {
            PyErr_SetNone(PyExc_StopIteration);
            return NULL;
        }

        entry_p = get_entry_and_page_at(self->position, self->meta, &page);
        read_entry(entry_p, &entry);

        if (entry.value == NULL) {
            Py_DECREF(page);
        }

        if (((self->position + 1) & (ATOMIC_DICT_ENTRIES_IN_PAGE - 1)) == 0) {
            self->position =
                (self->position & ~(ATOMIC_DICT_ENTRIES_IN_PAGE - 1))
                + self->partitions * ATOMIC_DICT_ENTRIES_IN_PAGE;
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
    Py_DECREF(page);
    return Py_BuildValue("(NN)", entry.key, entry.value);
    concurrent_usage_detected:
    Py_DECREF(page);
    PyErr_SetString(Cereggii_ConcurrentUsageDetected, "please see https://dpdani.github.io/cereggii/api/AtomicDict/#cereggii._cereggii.AtomicDict.fast_iter");
    return NULL;
}
