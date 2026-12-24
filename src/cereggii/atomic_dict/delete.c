// SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
//
// SPDX-License-Identifier: Apache-2.0

#include <stdatomic.h>
#include <cereggii/internal/atomic_dict.h>


void
delete_(AtomicDictMeta *meta, PyObject *key, Py_hash_t hash, AtomicDictSearchResult *result)
{
    lookup(meta, key, hash, result);

    if (result->error) {
        return;
    }

    if (result->entry_p == NULL) {
        return;
    }

    // delay frozen check until we really need to write to the entry
    if (!copy_and_get_entry_at(meta, result->node.index, &result->entry_p, &result->entry)) {
        result->error = 1;
        return;
    }
    if (result->entry.value == NULL) {
        result->found = 0;
        return;
    }

    while (!atomic_compare_exchange_strong_explicit(
        (_Atomic(PyObject *) *) &result->entry_p->value,
        &result->entry.value, NULL,
        memory_order_acq_rel, memory_order_acquire
    )) {
        read_entry(result->entry_p, &result->entry);

        if (result->entry.value == NULL) {
            result->found = 0;
            return;
        }
    }
    atomic_store_explicit((_Atomic(PyObject *) *) &result->entry_p->key, NULL, memory_order_release);

    AtomicDictNode tombstone = {
        .index = 0,
        .tag = TOMBSTONE(meta),
        .distance = 0,
    };

    int ok = atomic_write_node_at(result->position, &result->node, &tombstone, meta);
    assert(ok);
    cereggii_unused_in_release_build(ok);
}

int
AtomicDict_DelItem(AtomicDict *self, PyObject *key)
{
    assert(key != NULL);

    AtomicDictMeta *meta = NULL;
    AtomicDictAccessorStorage *storage = NULL;
    Py_hash_t hash = PyObject_Hash(key);
    if (hash == -1)
        goto fail;
    storage = get_or_create_accessor_storage(self);
    if (storage == NULL)
        goto fail;

    beginning:
    meta = get_meta(self, storage);
    if (meta == NULL)
        goto fail;
    int resized = lock_accessor_storage_or_help_resize(self, storage, meta);
    if (resized) {
        goto beginning;
    }

    AtomicDictSearchResult result;
    delete_(meta, key, hash, &result);

    if (result.error) {
        free_pending_pages(unlock_accessor_storage(storage));
        goto fail;
    }
    if (!result.found) {
        free_pending_pages(unlock_accessor_storage(storage));
        PyObject *error = PyObject_CallOneArg(PyExc_KeyError, key);
        if (error != NULL) {
            PyErr_SetObject(PyExc_KeyError, error);
            Py_DECREF(error);
        }
        goto fail;
    }
    accessor_len_inc(self, storage, -1);
    accessor_tombstones_inc(self, storage, 1);
    free_pending_pages(unlock_accessor_storage(storage));
    Py_DECREF(result.entry.key);
    Py_DECREF(result.entry.value);

    return 0;

    fail:
    return -1;
}
