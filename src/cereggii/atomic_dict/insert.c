// SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
//
// SPDX-License-Identifier: Apache-2.0

#define PY_SSIZE_T_CLEAN

#include <stdatomic.h>
#include <cereggii/constants.h>
#include <cereggii/internal/atomic_dict.h>
#include <cereggii/internal/py_core.h>
#include <cereggii/internal/reduce_table.h>
#include <cereggii/internal/thread_id.h>
#include <cereggii/vendor/pythoncapi_compat/pythoncapi_compat.h>


int
expected_update_entry(AtomicDictMeta *meta, uint64_t entry_ix,
                               PyObject *key, Py_hash_t hash,
                               PyObject *expected, PyObject *desired, PyObject **current,
                               int *done, int *expectation)
{
    AtomicDictEntry *entry_p, entry;
    entry_p = get_entry_at(entry_ix, meta);
    read_entry(entry_p, &entry);

    if (entry.value == NULL || hash != entry.hash)
        return 0;

    if (entry.key != key) {
        if (!_Py_TryIncref(entry.key))
            return 0;
        if (atomic_load_explicit((_Atomic(PyObject *) *) &entry_p->key, memory_order_relaxed) == NULL) {
            Py_DECREF(entry.key);
            return 0;
        }
        const int eq = PyObject_RichCompareBool(entry.key, key, Py_EQ);
        Py_DECREF(entry.key);
        if (eq < 0)  // exception raised during compare
            goto fail;
        if (!eq)
            return 0;
    }

    // key found

    if (expected == NOT_FOUND) {
        assert(entry.value != NULL);
        *done = 1;
        *expectation = 0;
        return 1;
    }

    // expected != NOT_FOUND
    // delay frozen check until we really need to write to the entry
    if (!copy_and_get_entry_at(meta, entry_ix, &entry_p, &entry))
        goto fail;
    do {
        if (entry.value != expected && expected != ANY) {
            *done = 1;
            *expectation = 0;
            return 1;
        }
        if (entry.value == NULL) {
            *current = NULL;
            return 0;
        }
        *current = entry.value;
        PyObject *exp = *current;
        assert(exp != NULL);
        *done = atomic_compare_exchange_strong_explicit((_Atomic(PyObject *) *) &entry_p->value, &exp, desired,
                                                        memory_order_acq_rel, memory_order_acquire);
        if (!*done) {
            read_entry(entry_p, &entry);
        }
    } while (!*done);

    return 1;
    fail:
    return -1;
}


#ifndef Py_ALWAYS_INLINE  // <= 3.10 (support will likely be dropped soon)
#  define Py_ALWAYS_INLINE
#endif

static inline Py_ALWAYS_INLINE PyObject *
expected_insert_or_update(AtomicDictMeta *meta, PyObject *key, Py_hash_t hash,
                                  PyObject *expected, PyObject *desired,
                                  AtomicDictEntryLoc *entry_loc, int *must_grow,
                                  int skip_entry_check)
{
    assert(meta != NULL);
    assert(key != NULL);
    assert(key != NOT_FOUND);
    assert(key != ANY);
    assert(key != EXPECTATION_FAILED);
    assert(hash != -1);
    assert(expected != NULL);
    assert(expected != EXPECTATION_FAILED);
    assert(desired != NULL);
    assert(desired != NOT_FOUND);
    assert(desired != ANY);
    assert(desired != EXPECTATION_FAILED);
    // assert(entry_loc == NULL => (expected != NOT_FOUND && expected != ANY));
    assert(entry_loc != NULL || (expected != NOT_FOUND && expected != ANY));

    int done, expectation;
    *must_grow = 0;

    uint64_t distance_0 = distance0_of(hash, meta);
    AtomicDictNode node;

    done = 0;
    expectation = 1;
    uint64_t distance = 0;
    PyObject *current = NULL;
    AtomicDictNode to_insert;

    while (!done) {
        uint64_t ix = (distance_0 + distance) & ((1 << meta->log_size) - 1);
        read_node_at(ix, &node, meta);

        if (is_empty(&node)) {
            if (expected != NOT_FOUND && expected != ANY) {
                expectation = 0;
                break;
            }
            assert(entry_loc != NULL);

            to_insert.index = entry_loc->location;
            to_insert.tag = REHASH(hash);
            to_insert.distance = distance;
            assert(atomic_dict_entry_ix_sanity_check(to_insert.index, meta));

            done = atomic_write_node_at(ix, &node, &to_insert, meta);

            if (!done)
                continue;  // don't increase distance
            _Atomic(uint8_t) *flags_p = (_Atomic(uint8_t) *)&entry_loc->entry->flags;
            uint8_t flags = atomic_load_explicit(flags_p, memory_order_relaxed);
            atomic_store_explicit(flags_p, flags | ENTRY_FLAGS_INSERTED, memory_order_release);
        } else if (is_tombstone(&node)) {
            // pass
        } else if (!check_tag(hash, node, meta)) {
            // pass
        } else if (!skip_entry_check) {
            int updated = expected_update_entry(meta, node.index, key, hash, expected, desired,
                                                         &current, &done, &expectation);
            if (updated < 0)
                goto fail;

            if (updated)
                break;
        }

        distance++;

        if (distance >= (1ull << meta->log_size)) {
            // traversed the entire dictionary without finding an empty slot
            *must_grow = 1;
            goto fail;
        }
    }

    // assert(expected == ANY => expectation == 1);
    assert(expected != ANY || expectation == 1);

    if (expectation && expected == NOT_FOUND) {
        Py_INCREF(NOT_FOUND);
        return NOT_FOUND;
    }
    if (expectation && expected == ANY) {
        if (current == NULL) {
            Py_INCREF(NOT_FOUND);
            return NOT_FOUND;
        }
        return current;
    }
    if (expectation) {
        assert(current != NULL);
        // no need to incref:
        //   - should incref because it's being returned
        //   - should decref because it has just been removed from the dict
        return current;
    }
    Py_INCREF(EXPECTATION_FAILED);
    return EXPECTATION_FAILED;

fail:
    return NULL;
}

PyObject *
AtomicDict_CompareAndSet(AtomicDict *self, PyObject *key, PyObject *expected, PyObject *desired)
{
    if (key == NULL) {
        PyErr_SetString(PyExc_ValueError, "key == NULL");
        return NULL;
    }
    if (expected == NULL) {
        PyErr_SetString(PyExc_ValueError, "expected == NULL");
        return NULL;
    }
    if (desired == NULL) {
        PyErr_SetString(PyExc_ValueError, "desired == NULL");
        return NULL;
    }
    if (key == NOT_FOUND || key == ANY || key == EXPECTATION_FAILED) {
        PyErr_SetString(PyExc_ValueError, "key in (NOT_FOUND, ANY, EXPECTATION_FAILED)");
        return NULL;
    }
    if (expected == EXPECTATION_FAILED) {
        PyErr_SetString(PyExc_ValueError, "expected == EXPECTATION_FAILED");
        return NULL;
    }
    if (desired == NOT_FOUND || desired == ANY || desired == EXPECTATION_FAILED) {
        PyErr_SetString(PyExc_ValueError, "desired in (NOT_FOUND, ANY, EXPECTATION_FAILED)");
        return NULL;
    }

    _Py_SetWeakrefAndIncref(key);
    _Py_SetWeakrefAndIncref(desired);

    AtomicDictMeta *meta = NULL;

    Py_hash_t hash = PyObject_Hash(key);
    if (hash == -1)
        goto fail;
    AtomicDictAccessorStorage *storage = NULL;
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

    AtomicDictEntryLoc entry_loc = {
        .entry = NULL,
        .location = 0,
    };
    if (expected == NOT_FOUND || expected == ANY) {
        int got_entry = get_empty_entry(self, meta, &storage->reservation_buffer, &entry_loc, hash);
        if (got_entry == -1) {
            free_pending_pages(unlock_accessor_storage(storage));
            goto fail;
        }
        if (got_entry == 0) {  // => must grow
            free_pending_pages(unlock_accessor_storage(storage));
            resized = grow(self);

            if (resized < 0)
                goto fail;

            goto beginning;
        }

        assert(entry_loc.location > 0);
        assert(entry_loc.entry != NULL);
        assert(entry_loc.location < (uint64_t) SIZE_OF(meta));
        assert(atomic_dict_entry_ix_sanity_check(entry_loc.location, meta));
        assert(key != NULL);
        assert(hash != -1);
        assert(desired != NULL);

        atomic_store_explicit((_Atomic(PyObject *) *) &entry_loc.entry->key, key, memory_order_release);
        atomic_store_explicit((_Atomic(Py_hash_t) *) &entry_loc.entry->hash, hash, memory_order_release);
        atomic_store_explicit((_Atomic(PyObject *) *) &entry_loc.entry->value, desired, memory_order_release);
    }

    int must_grow;
    PyObject *result = expected_insert_or_update(meta, key, hash, expected, desired, &entry_loc, &must_grow, 0);

    if (result != NOT_FOUND && entry_loc.location != 0) {  // it was an update (or exception occurred)
        // keep entry_loc.entry->flags reserved, or set to 0
        uint8_t flags = atomic_load_explicit((_Atomic (uint8_t) *) &entry_loc.entry->flags, memory_order_acquire);
        atomic_store_explicit((_Atomic (uint8_t) *) &entry_loc.entry->flags, flags & ENTRY_FLAGS_RESERVED, memory_order_release);
        atomic_store_explicit((_Atomic (PyObject *) *) &entry_loc.entry->key, NULL, memory_order_release);
        atomic_store_explicit((_Atomic (PyObject *) *) &entry_loc.entry->value, NULL, memory_order_release);
        atomic_store_explicit((_Atomic (Py_hash_t) *) &entry_loc.entry->hash, 0, memory_order_release);
        reservation_buffer_put_back_one(&storage->reservation_buffer);
    }

    int inserted_increased_significantly = 0;
    if (result == NOT_FOUND && entry_loc.location != 0) {  // it was an insert
        accessor_len_inc(self, storage, 1);
        accessor_inserted_inc(self, storage, 1);
        if (storage->local_inserted % meta->log_size == 0) {
            inserted_increased_significantly = 1;
        }
    }
    AtomicDictPage *pending = unlock_accessor_storage(storage);

    if (result == NULL && !must_grow) {
        free_pending_pages(pending);
        goto fail;
    }

    int max_fill_ratio_approx_reached = 0;
    if (inserted_increased_significantly) {
        // calling approx_inserted frequently creates contention,
        // even if it doesn't use atomic operations.
        max_fill_ratio_approx_reached = approx_inserted(self) >= SIZE_OF(meta) * 2 / 3;
    }
    free_pending_pages(pending);

    if (must_grow || max_fill_ratio_approx_reached) {
        resized = grow(self);
        if (resized < 0)
            goto fail;
        if (must_grow) {  // insertion didn't happen
            goto beginning;
        }
    }

    if (result == NOT_FOUND) {
        // inserted: don't decref key or desired
        return NOT_FOUND;  // previous is NOT_FOUND
    }
    Py_DECREF(key);  // updated, or
    if (result == EXPECTATION_FAILED) {
        // no-op on expectation failed
        Py_DECREF(desired);
    }
    return result;
    fail:
    Py_DECREF(key);
    Py_DECREF(desired);
    return NULL;
}

static PyObject *
compare_and_set_callable(AtomicDict *self, PyObject *args, PyObject *kwargs, PyObject **key, PyObject **expected, PyObject **desired)
{
    *key = NULL;
    *expected = NULL;
    *desired = NULL;
    char *kw_list[] = {"key", "expected", "desired", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OOO", kw_list, key, expected, desired))
        return NULL;
    return AtomicDict_CompareAndSet(self, *key, *expected, *desired);
}

PyObject *
AtomicDict_CompareAndSet_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *key, *expected, *desired;
    PyObject *ret = compare_and_set_callable(self, args, kwargs, &key, &expected, &desired);
    if (ret == NULL)
        return NULL;
    if (ret == EXPECTATION_FAILED) {
        Py_DECREF(EXPECTATION_FAILED);
        Py_RETURN_FALSE;
    }
    Py_DECREF(ret);
    Py_RETURN_TRUE;
}

PyObject *
AtomicDict_CompareAndSetOrRaise_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *key, *expected, *desired;
    PyObject *ret = compare_and_set_callable(self, args, kwargs, &key, &expected, &desired);
    if (ret == NULL)
        return NULL;
    if (ret == EXPECTATION_FAILED) {
        Py_DECREF(EXPECTATION_FAILED);
        PyObject *error = PyUnicode_FromFormat("self[%R] != %R", key, expected);
        if (error == NULL)
            return NULL;
        PyErr_SetObject(Cereggii_ExpectationFailed, error);
        Py_DECREF(error);
        return NULL;
    }
    Py_DECREF(ret);
    Py_RETURN_NONE;
}

int
AtomicDict_SetItem(AtomicDict *self, PyObject *key, PyObject *value)
{
    if (value == NULL) {
        return AtomicDict_DelItem(self, key);
    }
    if (key == NOT_FOUND || key == ANY || key == EXPECTATION_FAILED) {
        PyErr_SetString(PyExc_ValueError, "key in (NOT_FOUND, ANY, EXPECTATION_FAILED)");
        goto fail;
    }
    if (value == NOT_FOUND || value == ANY || value == EXPECTATION_FAILED) {
        PyErr_SetString(PyExc_ValueError, "value in (NOT_FOUND, ANY, EXPECTATION_FAILED)");
        goto fail;
    }

    PyObject *result = AtomicDict_CompareAndSet(self, key, ANY, value);
    if (result == NULL)
        goto fail;
    assert(result != EXPECTATION_FAILED);
    if (result != NOT_FOUND && result != ANY && result != EXPECTATION_FAILED) {
        Py_DECREF(result);
    }
    return 0;

    fail:
    return -1;
}


static inline int
flush_one(AtomicDict *self, PyObject *key, PyObject *expected, PyObject *new, PyObject *aggregate, PyObject *(*specialized)(PyObject *, PyObject *, PyObject *), int is_specialized)
{
    assert(key != NULL);
    assert(expected != NULL);
    assert(new != NULL);
    assert(expected == NOT_FOUND);

    Py_INCREF(key);
    Py_INCREF(expected);
    Py_INCREF(new);

    PyObject *previous = NULL;
    PyObject *current = NULL;
    PyObject *desired = new;
    PyObject *new_desired = NULL;

    while (1) {
        current = AtomicDict_GetItemOrDefault(self, key, NOT_FOUND);
        if (current == NULL)  // the lookup raised (e.g. a colliding key's __eq__)
            goto fail;

        if (current == expected) {
            previous = AtomicDict_CompareAndSet(self, key, expected, desired);
            if (previous == NULL)
                goto fail;
            if (previous != EXPECTATION_FAILED) {
                break;
            }
        }

        // the aggregate function must always be called with `new`, not `desired`
        new_desired = NULL;
        if (is_specialized) {
            new_desired = specialized(key, current, new);
        } else {
            new_desired = PyObject_CallFunctionObjArgs(aggregate, key, current, new, NULL);
        }
        if (new_desired == NULL)
            goto fail;

        Py_DECREF(expected);
        expected = current;
        current = NULL;
        Py_DECREF(desired);
        desired = new_desired;
        new_desired = NULL;
    }
    Py_XDECREF(previous);
    Py_XDECREF(key);
    if (current != expected) {
        Py_XDECREF(current);
    }
    Py_XDECREF(expected);
    if (desired != new) {
        Py_DECREF(desired);
    }
    Py_XDECREF(new);
    return 0;
    fail:
    return -1;
}


static inline int
reduce_flush(AtomicDict *self, ReduceTable *local_buffer, PyObject *aggregate, PyObject *(*specialized)(PyObject *, PyObject *, PyObject *), int is_specialized)
{
    if (local_buffer->used == 0)
        return 0;

    uint64_t start = REHASH(_Py_ThreadId()) % local_buffer->used;
    // start is a pseudo random number, distinct per thread.
    // this can help reduce contention when multiple threads
    // are flushing a large-enough set of distinct keys.
    for (uint64_t i = 0; i < local_buffer->used; i++) {
        uint64_t index = (start + i) % local_buffer->used;
        ReduceTableEntry *entry = &local_buffer->entries[index];
        int result = flush_one(self, entry->key, entry->expected, entry->desired, aggregate, specialized, is_specialized);
        if (result < 0) {
            return -1;
        }
    }
    return 0;
}

static int
AtomicDict_Reduce_impl(AtomicDict *self, PyObject *iterable, PyObject *aggregate,
    PyObject *(*specialized)(PyObject *, PyObject *, PyObject *), const int is_specialized)
{
    // is_specialized => specialized != NULL
    assert(!is_specialized || specialized != NULL);
    // !is_specialized => aggregate != NULL
    assert(is_specialized || aggregate != NULL);

    PyObject *item = NULL;
    PyObject *key = NULL;
    PyObject *value = NULL;
    PyObject *current = NULL;
    PyObject *expected = NULL;
    PyObject *desired = NULL;
    ReduceTable *local_buffer = NULL;
    PyObject *iterator = NULL;
    Py_hash_t hash = -1;

    if (!is_specialized) {
        if (!PyCallable_Check(aggregate)) {
            PyErr_Format(PyExc_TypeError, "%R is not callable.", aggregate);
            goto fail;
        }
    }

    local_buffer = reduce_table_new(REDUCE_TABLE_INITIAL_LOG_SIZE);
    if (local_buffer == NULL)
        goto fail;

    iterator = PyObject_GetIter(iterable);
    if (iterator == NULL) {
        PyErr_Format(PyExc_TypeError, "%R is not iterable.", iterable);
        goto fail;
    }
    if (iterable == iterator) {
        // if iterable is already an iterator, then PyObject_GetIter returns
        // its argument, without creating a new object.
        // since there are calls to Py_DECREF(iterator) next, we need to ensure
        // that we don't destroy the iterable, whose reference is borrowed.
        Py_INCREF(iterable);
    }

    while (PyIter_NextItem(iterator, &item) == 1) {
        if (!PyTuple_CheckExact(item)) {
            PyErr_Format(PyExc_TypeError, "type(%R) != tuple", item);
            goto fail;
        }

        if (PyTuple_Size(item) != 2) {
            PyErr_Format(PyExc_TypeError, "len(%R) != 2", item);
            goto fail;
        }

        key = PyTuple_GetItem(item, 0);
        Py_INCREF(key);
        value = PyTuple_GetItem(item, 1);
        Py_INCREF(value);

        hash = PyObject_Hash(key);
        if (hash == -1)
            goto fail;

        int found = reduce_table_get(local_buffer, key, hash, &expected, &current);
        if (found < 0)
            goto fail;

        if (!found) {
            expected = NOT_FOUND;
            current = NOT_FOUND;
        }

        if (is_specialized) {
            desired = specialized(key, current, value);
        } else {
            desired = PyObject_CallFunctionObjArgs(aggregate, key, current, value, NULL);
        }
        if (desired == NULL)
            goto fail;

        if (reduce_table_set(local_buffer, key, hash, expected, desired) < 0) {
            goto fail;
        }
        Py_DECREF(item);
    }

    if (PyErr_Occurred())
        goto fail;

    int error = reduce_flush(self, local_buffer, aggregate, specialized, is_specialized);
    if (error) {
        goto fail;
    }
    Py_DECREF(iterator);
    reduce_table_free(local_buffer);
    return 0;

    fail:
    if (local_buffer != NULL)
        reduce_table_free(local_buffer);
    Py_XDECREF(iterator);
    Py_XDECREF(item);
    Py_XDECREF(key);
    Py_XDECREF(value);
    Py_XDECREF(desired);
    return -1;
}

int
AtomicDict_Reduce(AtomicDict *self, PyObject *iterable, PyObject *aggregate)
{
    return AtomicDict_Reduce_impl(self, iterable, aggregate, NULL, 0);
}

PyObject *
AtomicDict_Reduce_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *iterable = NULL;
    PyObject *aggregate = NULL;

    char *kw_list[] = {"iterable", "aggregate", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "OO", kw_list, &iterable, &aggregate))
        goto fail;

    int res = AtomicDict_Reduce(self, iterable, aggregate);
    if (res < 0)
        goto fail;

    Py_RETURN_NONE;

    fail:
    return NULL;
}

static inline PyObject *
reduce_specialized_sum(PyObject *Py_UNUSED(key), PyObject *current, PyObject *new)
{
    assert(current != NULL);
    assert(new != NULL);
    if (current == NOT_FOUND) {
        Py_INCREF(new);
        return new;
    }
    return PyNumber_Add(current, new);
}

int
AtomicDict_ReduceSum(AtomicDict *self, PyObject *iterable)
{
    return AtomicDict_Reduce_impl(self, iterable, NULL, reduce_specialized_sum, 1);
}


PyObject *
AtomicDict_ReduceSum_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *iterable = NULL;

    char *kw_list[] = {"iterable", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O", kw_list, &iterable))
        goto fail;

    int res = AtomicDict_ReduceSum(self, iterable);
    if (res < 0)
        goto fail;

    Py_RETURN_NONE;

    fail:
    return NULL;
}

static inline PyObject *
reduce_specialized_and(PyObject *Py_UNUSED(key), PyObject *current, PyObject *new)
{
    assert(current != NULL);
    assert(new != NULL);
    if (current == NOT_FOUND) {
        Py_INCREF(new);
        return new;
    }
    if (PyObject_IsTrue(current) && PyObject_IsTrue(new)) {
        Py_INCREF(Py_True);
        return Py_True;
    }
    Py_INCREF(Py_False);
    return Py_False;
}

int
AtomicDict_ReduceAnd(AtomicDict *self, PyObject *iterable)
{
    return AtomicDict_Reduce_impl(self, iterable, NULL, reduce_specialized_and, 1);
}

PyObject *
AtomicDict_ReduceAnd_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *iterable = NULL;

    char *kw_list[] = {"iterable", NULL};

    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O", kw_list, &iterable))
        goto fail;

    int res = AtomicDict_ReduceAnd(self, iterable);
    if (res < 0)
        goto fail;

    Py_RETURN_NONE;

    fail:
    return NULL;
}

static inline PyObject *
reduce_specialized_or(PyObject *Py_UNUSED(key), PyObject *current, PyObject *new)
{
    assert(current != NULL);
    assert(new != NULL);
    if (current == NOT_FOUND) {
        Py_INCREF(new);
        return new;
    }
    if (PyObject_IsTrue(current) || PyObject_IsTrue(new)) {
        Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

int
AtomicDict_ReduceOr(AtomicDict *self, PyObject *iterable)
{
    return AtomicDict_Reduce_impl(self, iterable, NULL, reduce_specialized_or, 1);
}

PyObject *
AtomicDict_ReduceOr_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *iterable = NULL;

    char *kw_list[] = {"iterable", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O", kw_list, &iterable))
        goto fail;

    int res = AtomicDict_ReduceOr(self, iterable);
    if (res < 0)
        goto fail;

    Py_RETURN_NONE;

    fail:
    return NULL;
}

static inline PyObject *
reduce_specialized_max(PyObject *Py_UNUSED(key), PyObject *current, PyObject *new)
{
    assert(current != NULL);
    assert(new != NULL);
    if (current == NOT_FOUND) {
        Py_INCREF(new);
        return new;
    }
    Py_INCREF(current);
    Py_INCREF(new);
    const int cmp = PyObject_RichCompareBool(current, new, Py_GE);
    if (cmp < 0) {
        Py_DECREF(current);
        Py_DECREF(new);
        return NULL;
    }
    if (cmp) {
        Py_DECREF(new);
        return current;
    }
    Py_DECREF(current);
    return new;
}

int
AtomicDict_ReduceMax(AtomicDict *self, PyObject *iterable)
{
    return AtomicDict_Reduce_impl(self, iterable, NULL, reduce_specialized_max, 1);
}

PyObject *
AtomicDict_ReduceMax_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *iterable = NULL;

    char *kw_list[] = {"iterable", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O", kw_list, &iterable))
        goto fail;

    int res = AtomicDict_ReduceMax(self, iterable);
    if (res < 0)
        goto fail;

    Py_RETURN_NONE;

    fail:
    return NULL;
}

static inline PyObject *
reduce_specialized_min(PyObject *Py_UNUSED(key), PyObject *current, PyObject *new)
{
    assert(current != NULL);
    assert(new != NULL);
    if (current == NOT_FOUND) {
        Py_INCREF(new);
        return new;
    }
    Py_INCREF(current);
    Py_INCREF(new);
    const int cmp = PyObject_RichCompareBool(current, new, Py_LE);
    if (cmp < 0) {
        Py_DECREF(current);
        Py_DECREF(new);
        return NULL;
    }
    if (cmp) {
        Py_DECREF(new);
        return current;
    }
    Py_DECREF(current);
    return new;
}

int
AtomicDict_ReduceMin(AtomicDict *self, PyObject *iterable)
{
    return AtomicDict_Reduce_impl(self, iterable, NULL, reduce_specialized_min, 1);
}

PyObject *
AtomicDict_ReduceMin_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *iterable = NULL;

    char *kw_list[] = {"iterable", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O", kw_list, &iterable))
        goto fail;

    int res = AtomicDict_ReduceMin(self, iterable);
    if (res < 0)
        goto fail;

    Py_RETURN_NONE;

    fail:
    return NULL;
}

static inline PyObject *
to_list(PyObject *maybe_list)
{
    assert(maybe_list != NULL);
    if (PyList_CheckExact(maybe_list)) {
        Py_INCREF(maybe_list);
        return maybe_list;
    }

    PyObject *list = NULL;
    list = PyList_New(1);
    if (list == NULL)
        return NULL;
    Py_INCREF(maybe_list); // not a list
    if (PyList_SetItem(list, 0, maybe_list) < 0) {
        Py_DECREF(list);
        return NULL;
    }
    return list;
}

static inline PyObject *
reduce_specialized_list(PyObject *Py_UNUSED(key), PyObject *current, PyObject *new)
{
    assert(current != NULL);
    assert(new != NULL);
    if (current == NOT_FOUND) {
        return to_list(new);
    }
    PyObject *current_list = to_list(current);
    if (current_list == NULL)
        return NULL;
    PyObject *new_list = to_list(new);
    if (new_list == NULL) {
        Py_DECREF(current_list);
        return NULL;
    }
    PyObject *concat = PyNumber_Add(current_list, new_list);
    Py_DECREF(current_list);
    Py_DECREF(new_list);
    if (concat == NULL) {
        return NULL;
    }
    return concat;
}

int
AtomicDict_ReduceList(AtomicDict *self, PyObject *iterable)
{
    return AtomicDict_Reduce_impl(self, iterable, NULL, reduce_specialized_list, 1);
}

PyObject *
AtomicDict_ReduceList_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *iterable = NULL;

    char *kw_list[] = {"iterable", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O", kw_list, &iterable))
        goto fail;

    int res = AtomicDict_ReduceList(self, iterable);
    if (res < 0)
        goto fail;

    Py_RETURN_NONE;

    fail:
    return NULL;
}

static inline PyObject *
reduce_count_zip_iter_with_ones(AtomicDict *Py_UNUSED(self), PyObject *iterable)
{
    // we want to return `zip(iterable, itertools.repeat(1))`
    PyObject *iterator = NULL;
    PyObject *builtin_zip = NULL;
    PyObject *itertools = NULL;
    PyObject *itertools_namespace = NULL;
    PyObject *itertools_repeat = NULL;
    PyObject *one = NULL;
    PyObject *repeat_one = NULL;
    PyObject *zipped = NULL;

    iterator = PyObject_GetIter(iterable);
    if (iterator == NULL) {
        PyErr_Format(PyExc_TypeError, "%R is not iterable.", iterable);
        goto fail;
    }

#if PY_VERSION_HEX >= 0x030D0000 // 3.13
    PyObject *builtins = PyEval_GetFrameBuiltins();
#else
    PyObject *builtins = PyEval_GetBuiltins();
#endif

    if (PyDict_GetItemStringRef(builtins, "zip", &builtin_zip) < 0)
        goto fail;

#if PY_VERSION_HEX >= 0x030D0000 // 3.13
    Py_DECREF(builtins);
#endif

    // the following lines implement this Python code:
    //     import itertools
    //     itertools.repeat(1)
    itertools = PyImport_ImportModule("itertools");
    if (itertools == NULL)
        goto fail;
    itertools_namespace = PyModule_GetDict(itertools);
    if (itertools_namespace == NULL)
        goto fail;
    Py_INCREF(itertools_namespace);
    if (PyDict_GetItemStringRef(itertools_namespace, "repeat", &itertools_repeat) < 0)
        goto fail;
    Py_CLEAR(itertools_namespace);
    one = PyLong_FromLong(1);
    if (one == NULL)
        goto fail;
    repeat_one = PyObject_CallFunctionObjArgs(itertools_repeat, one, NULL);
    if (repeat_one == NULL)
        goto fail;

    zipped = PyObject_CallFunctionObjArgs(builtin_zip, iterator, repeat_one, NULL);
    if (zipped == NULL)
        goto fail;

    Py_DECREF(iterator);
    Py_DECREF(builtin_zip);
    Py_DECREF(itertools);
    Py_DECREF(itertools_repeat);
    Py_DECREF(one);
    Py_DECREF(repeat_one);
    return zipped;
    fail:
    Py_XDECREF(iterator);
    Py_XDECREF(builtin_zip);
    Py_XDECREF(itertools);
    Py_XDECREF(itertools_namespace);
    Py_XDECREF(itertools_repeat);
    Py_XDECREF(one);
    Py_XDECREF(repeat_one);
    return NULL;
}

int
AtomicDict_ReduceCount(AtomicDict *self, PyObject *iterable)
{
    PyObject *it = NULL;

    // todo: extend to all mappings
    //   the problem is that PyMapping_Check(iterable) returns 1 also when iterable is a list or tuple
    if (PyDict_Check(iterable)) {  // cannot fail: no error check
        it = PyDict_Items(iterable);
    } else {
        it = reduce_count_zip_iter_with_ones(self, iterable);
    }
    if (it == NULL)
        goto fail;

    const int res = AtomicDict_Reduce_impl(self, it, NULL, reduce_specialized_sum, 1);
    if (res < 0)
        goto fail;

    Py_DECREF(it);
    return 0;
    fail:
    Py_XDECREF(it);
    return -1;
}

PyObject *
AtomicDict_ReduceCount_callable(AtomicDict *self, PyObject *args, PyObject *kwargs)
{
    PyObject *iterable = NULL;

    char *kw_list[] = {"iterable", NULL};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O", kw_list, &iterable))
        goto fail;

    int res = AtomicDict_ReduceCount(self, iterable);
    if (res < 0)
        goto fail;

    Py_RETURN_NONE;

    fail:
    return NULL;
}
