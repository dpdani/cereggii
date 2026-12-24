// SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
//
// SPDX-License-Identifier: Apache-2.0

#include <stdint.h>
#define PY_SSIZE_T_CLEAN

#include <stdatomic.h>
#include <cereggii/atomic_dict.h>
#include <cereggii/internal/atomic_dict.h>
#include <cereggii/internal/py_core.h>


AtomicDictPage *
AtomicDictPage_New(void)
{
    AtomicDictPage *new = NULL;
    new = PyObject_GC_New(AtomicDictPage, &AtomicDictPage_Type);

    if (new == NULL)
        return NULL;

    cereggii_tsan_ignore_writes_begin();
    memset(new->entries, 0, sizeof(AtomicDictPaddedEntry) * ATOMIC_DICT_ENTRIES_IN_PAGE);
    new->frozen = false;
    cereggii_tsan_ignore_writes_end();

    _PyObject_SetMaybeWeakref((PyObject *) new);
    PyObject_GC_Track(new);
    return new;
}

int
AtomicDictPage_traverse(AtomicDictPage *self, visitproc visit, void *arg)
{
    AtomicDictEntry entry;
    for (int i = 0; i < ATOMIC_DICT_ENTRIES_IN_PAGE; ++i) {
        entry = self->entries[i].entry;

        if (entry.value == NULL)
            continue;

        Py_VISIT(entry.key);
        Py_VISIT(entry.value);
    }

    return 0;
}

int
AtomicDictPage_clear(AtomicDictPage *self)
{
    AtomicDictEntry *entry;
    for (int i = 0; i < ATOMIC_DICT_ENTRIES_IN_PAGE; ++i) {
        entry = &self->entries[i].entry;

        if (entry->value == NULL)
            continue;

        assert(entry->key != NULL);
        Py_CLEAR(entry->key);
        Py_CLEAR(entry->value);
    }

    return 0;
}

static _Thread_local struct {
    unsigned int depth;
    AtomicDictPage *pending;
} deferred;

static void
free_page(AtomicDictPage *self)
{
    AtomicDictPage_clear(self);
    Py_TYPE(self)->tp_free((PyObject *) self);
}

void
AtomicDictPage_dealloc(AtomicDictPage *self)
{
    PyObject_GC_UnTrack(self);
    if (deferred.depth) {
        self->next_pending = deferred.pending;
        deferred.pending = self;
    } else {
        free_page(self);
    }
}

void
begin_defer_page_dealloc(void)
{
    deferred.depth++;
}

AtomicDictPage *
end_defer_page_dealloc(void)
{
    assert(deferred.depth > 0);
    if (--deferred.depth) // Only free pages after releasing the outermost accessor lock.
        return NULL;

    AtomicDictPage *page = deferred.pending;
    deferred.pending = NULL;
    return page;
}

void
free_pending_pages(AtomicDictPage *page)
{
    while (page != NULL) {
        AtomicDictPage *next = page->next_pending;
        assert(Py_REFCNT(page) == 0);
        free_page(page);
        page = next;
    }
}


int
atomic_dict_entry_ix_sanity_check(uint64_t entry_ix, AtomicDictMeta *meta)
{
    int64_t gap = atomic_load_explicit((_Atomic (int64_t) *) &meta->greatest_allocated_page, memory_order_acquire);
    assert(gap >= 0);
    assert(page_of(entry_ix) <= (uint64_t) gap);
    cereggii_unused_in_release_build(entry_ix);
    cereggii_unused_in_release_build(gap);
    return 1;
}

static inline void
assert_page_not_frozen(AtomicDictMeta *meta, uint64_t location)
{
#ifndef NDEBUG
    AtomicDictPage *reserved_page = atomic_load_explicit(
        (_Atomic(AtomicDictPage *) *) &meta->pages[page_of(location)], memory_order_acquire);
    assert(!atomic_load_explicit((_Atomic(bool) *) &reserved_page->frozen, memory_order_acquire));
#else
    (void) meta;
    (void) location;
#endif
}

int
reserve_entry_in_inserting_page(AtomicDict *self, AtomicDictMeta *meta, AtomicDictReservationBuffer* rb, AtomicDictEntryLoc* entry_loc, Py_hash_t hash, int64_t inserting_page) {
    Py_ssize_t insert_position = hash & (ATOMIC_DICT_ENTRIES_IN_PAGE - 1) & ~(self->reservation_buffer_size - 1);

    for (int offset = 0; offset < ATOMIC_DICT_ENTRIES_IN_PAGE; offset += self->reservation_buffer_size) {
        uint64_t pos = (uint64_t) ((insert_position + offset) % ATOMIC_DICT_ENTRIES_IN_PAGE);
        AtomicDictPage *page = acquire_page(meta, (uint64_t) inserting_page);
        uint8_t flags = atomic_load_explicit(
            (_Atomic (uint8_t) *) &page->entries[pos].entry.flags, memory_order_acquire);
        Py_DECREF(page);
        if (flags == 0) {
            entry_loc->location =
                (inserting_page << ATOMIC_DICT_LOG_ENTRIES_IN_PAGE) + pos;
            if (!copy_and_get_entry_at(meta, entry_loc->location, &entry_loc->entry, NULL))
                return -1;
            uint8_t expected = 0;
            if (atomic_compare_exchange_strong_explicit((_Atomic(uint8_t) *) &entry_loc->entry->flags, &expected, ENTRY_FLAGS_RESERVED, memory_order_acq_rel, memory_order_acquire)) {
                assert(atomic_dict_entry_ix_sanity_check(entry_loc->location, meta));
                assert_page_not_frozen(meta, entry_loc->location);
                reservation_buffer_put(rb, entry_loc->location, self->reservation_buffer_size, meta);
                reservation_buffer_pop(rb, entry_loc, meta);
                return 1;
            }
        }
    }
    // the page is full
    return 0;
}


void
handle_page_allocated(AtomicDict *self, AtomicDictMeta *meta, AtomicDictReservationBuffer* rb, AtomicDictEntryLoc* entry_loc, int64_t greatest_allocated_page, AtomicDictPage* page, int64_t new_page) {
    if ((uint64_t) greatest_allocated_page + 2u < (uint64_t) SIZE_OF(meta) >> ATOMIC_DICT_LOG_ENTRIES_IN_PAGE) {
        atomic_store_explicit((_Atomic(AtomicDictPage *) *) &meta->pages[new_page + 1], NULL, memory_order_release);
    }
    int64_t expected2 = greatest_allocated_page;
    int ok = atomic_compare_exchange_strong_explicit((_Atomic(int64_t) *) &meta->greatest_allocated_page,
                                                     &expected2, new_page, memory_order_acq_rel, memory_order_acquire);
    assert(ok);
    cereggii_unused_in_release_build(ok);
    // this cas may fail because another thread helped increasing this counter
    entry_loc->entry = &(page->entries[0].entry);
    entry_loc->location = new_page << ATOMIC_DICT_LOG_ENTRIES_IN_PAGE;
    assert(atomic_dict_entry_ix_sanity_check(entry_loc->location, meta));
    reservation_buffer_put(rb, entry_loc->location, self->reservation_buffer_size, meta);
    reservation_buffer_pop(rb, entry_loc, meta);
}

int
reserve_entry(AtomicDict *self, AtomicDictMeta *meta, AtomicDictReservationBuffer* rb, AtomicDictEntryLoc* entry_loc, Py_hash_t hash) {
    int64_t inserting_page = atomic_load_explicit((_Atomic (int64_t) *) &meta->greatest_allocated_page, memory_order_acquire);

    while (1) {
        int reserved = reserve_entry_in_inserting_page(self, meta, rb, entry_loc, hash, inserting_page);
        if (reserved != 0) {
            return reserved;  // success (1) or CoW failure (-1)
        }

        int64_t greatest_allocated_page = atomic_load_explicit((_Atomic (int64_t) *) &meta->greatest_allocated_page, memory_order_acquire);
        if (greatest_allocated_page != inserting_page) {
            inserting_page = greatest_allocated_page;
            continue;
        }

        assert(greatest_allocated_page >= 0);
        if ((uint64_t) greatest_allocated_page + 1u >= (uint64_t) SIZE_OF(meta) >> ATOMIC_DICT_LOG_ENTRIES_IN_PAGE) {
            return 0; // must grow
        }
        assert((uint64_t) greatest_allocated_page + 1u <= (uint64_t) SIZE_OF(meta) >> ATOMIC_DICT_LOG_ENTRIES_IN_PAGE);

        AtomicDictPage *page = NULL;
        page = AtomicDictPage_New();
        if (page == NULL) {
            PyErr_NoMemory();
            return -1;
        }

        page->entries[0].entry.flags = ENTRY_FLAGS_RESERVED;

        AtomicDictPage *expected = NULL;
        int64_t new_page = greatest_allocated_page + 1;
        if (atomic_compare_exchange_strong_explicit((_Atomic(AtomicDictPage *) *) &meta->pages[new_page], &expected, page, memory_order_acq_rel, memory_order_acquire)) {
            handle_page_allocated(self, meta, rb, entry_loc, greatest_allocated_page, page, new_page);
            assert_page_not_frozen(meta, entry_loc->location);
            return 1;
        }
        Py_DECREF(page);
    }
}


int
get_empty_entry(AtomicDict *self, AtomicDictMeta *meta, AtomicDictReservationBuffer *rb,
                         AtomicDictEntryLoc *entry_loc, Py_hash_t hash)
{
    reservation_buffer_pop(rb, entry_loc, meta);

    if (entry_loc->entry == NULL) {
        int reserved = reserve_entry(self, meta, rb, entry_loc, hash);
        if (reserved < 1) {
            entry_loc->entry = NULL;
            return reserved;
        }
    } else {
        // we got one from buffer, but it may be frozen
        if (!copy_and_get_entry_at(meta, entry_loc->location, &entry_loc->entry, NULL)) {
            reservation_buffer_put_back_one(rb);
            entry_loc->entry = NULL;
            return -1;
        }
    }

    assert(entry_loc->entry != NULL);
    assert(entry_loc->entry->key == NULL);
    assert(entry_loc->entry->value == NULL);
    assert(entry_loc->entry->hash == 0);
    assert(entry_loc->location > 0);
    assert(entry_loc->location < (uint64_t) SIZE_OF(meta));
    assert(atomic_dict_entry_ix_sanity_check(entry_loc->location, meta));
    return 1;
}

uint64_t
page_of(uint64_t entry_ix)
{
    return entry_ix >> ATOMIC_DICT_LOG_ENTRIES_IN_PAGE;
}

uint64_t
position_in_page_of(uint64_t entry_ix)
{
    return entry_ix & (ATOMIC_DICT_ENTRIES_IN_PAGE - 1);
}

AtomicDictPage *
acquire_page(AtomicDictMeta *meta, uint64_t page_ix)
{
    _Atomic(AtomicDictPage *) *slot = (_Atomic(AtomicDictPage *) *) &meta->pages[page_ix];
    for (;;) {
        AtomicDictPage *page = atomic_load_explicit(slot, memory_order_acquire);
        assert(page != NULL);
        if (!_Py_TryIncref((PyObject *) page)) {
            continue;
        }
        if (atomic_load_explicit(slot, memory_order_acquire) != page) {
            Py_DECREF(page);
            continue;
        }
        return page;
    }
}

AtomicDictEntry *
get_entry_and_page_at(uint64_t ix, AtomicDictMeta *meta, AtomicDictPage **page_out)
{
    assert(atomic_dict_entry_ix_sanity_check(ix, meta));
    AtomicDictPage *page = acquire_page(meta, page_of(ix));
    *page_out = page;
    return &page->entries[position_in_page_of(ix)].entry;
}

AtomicDictEntry *
get_entry_at(uint64_t ix, AtomicDictMeta *meta)
{
    assert(atomic_dict_entry_ix_sanity_check(ix, meta));
    AtomicDictPage *page = atomic_load_explicit((_Atomic (AtomicDictPage *) *) &meta->pages[page_of(ix)], memory_order_acquire);
    assert(page != NULL);
    return &(
        page
            ->entries[position_in_page_of(ix)]
            .entry
    );
}

static AtomicDictPage *
copy_page(AtomicDictMeta *meta, AtomicDictPage *page, uint64_t page_ix)
{
    // stage1: obj alloc
    AtomicDictPage *copy = AtomicDictPage_New();
    if (copy == NULL) {
        return NULL;
    }

    // stage2: copy
    for (int i = 0; i < ATOMIC_DICT_ENTRIES_IN_PAGE; ++i) {
        AtomicDictEntry *src = &page->entries[i].entry;
        AtomicDictEntry *dst = &copy->entries[i].entry;
        dst->flags = src->flags;
        if (src->value != NULL) {
            Py_INCREF(src->key);
            Py_INCREF(src->value);
            dst->hash = src->hash;
            dst->key = src->key;
            dst->value = src->value;
        }
    }

    // stage3: publish
    AtomicDictPage *expected = page;
    if (!atomic_compare_exchange_strong_explicit(
            (_Atomic(AtomicDictPage *) *) &meta->pages[page_ix], &expected, copy,
            memory_order_acq_rel, memory_order_acquire)) {
        // publish fail, meaning that another thread has published one, we can use this.
        Py_DECREF(copy);
        assert(!atomic_load_explicit((_Atomic(bool) *) &expected->frozen, memory_order_acquire));
        return expected;
    } else {
        // publish success
        _PyObject_XDecRefDelayed((PyObject *) page);
        return copy;
    }
}

int
copy_and_get_entry_at(AtomicDictMeta *meta, uint64_t entry_ix, AtomicDictEntry **entry_p, AtomicDictEntry *entry)
{
    assert(atomic_dict_entry_ix_sanity_check(entry_ix, meta));
    uint64_t page_ix = page_of(entry_ix);
    AtomicDictPage *page = acquire_page(meta, page_ix);
    AtomicDictPage *target = page;
    if (atomic_load_explicit((_Atomic(bool) *) &page->frozen, memory_order_relaxed)) {
        target = copy_page(meta, page, page_ix);
        if (target == NULL) {
            Py_DECREF(page);
            return 0;
        }
    }
    // Even if page isn't copied by us here, another writer may have replaced it
    // since the initial lookup, so we need to read entry again.
    *entry_p = &target->entries[position_in_page_of(entry_ix)].entry;
    if (entry != NULL) {
        read_entry(*entry_p, entry);
    }
    Py_DECREF(page);
    return 1;
}

void
read_entry(AtomicDictEntry *entry_p, AtomicDictEntry *entry)
{
    entry->flags = atomic_load_explicit((_Atomic(uint8_t) *) &entry_p->flags, memory_order_acquire);
    entry->value = atomic_load_explicit((_Atomic(PyObject *) *) &entry_p->value, memory_order_acquire);
    if (entry->value == NULL) {
        goto empty;
    }
    entry->key = atomic_load_explicit((_Atomic(PyObject *) *) &entry_p->key, memory_order_acquire);
    if (entry->key == NULL) {
        goto empty;
    }
    entry->hash = atomic_load_explicit((_Atomic(Py_hash_t) *) &entry_p->hash, memory_order_acquire);
    return;
    empty:
    entry->key = NULL;
    entry->value = NULL;
    entry->hash = -1;
}
