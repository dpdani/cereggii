// SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
//
// SPDX-License-Identifier: Apache-2.0

#ifndef CEREGGII_DEV_ATOMIC_DICT_INTERNAL_H
#define CEREGGII_DEV_ATOMIC_DICT_INTERNAL_H

#include <stdbool.h>
#include <cereggii/atomic_dict.h>
#include <cereggii/atomic_event.h>
#include <cereggii/internal/cereggiiconfig.h>
#include <cereggii/internal/misc.h>


#define ATOMIC_DICT_MIN_LOG_SIZE 7
#define ATOMIC_DICT_MAX_LOG_SIZE 56

/// basic structs
typedef struct AtomicDictEntry {
    uint8_t flags;
    Py_hash_t hash;
    PyObject *key;
    PyObject *value;
} AtomicDictEntry;

#define ENTRY_FLAGS_RESERVED    128
// #define ENTRY_FLAGS_?         64
// #define ENTRY_FLAGS_?         32
// #define ENTRY_FLAGS_?         16
// #define ENTRY_FLAGS_?          8
// #define ENTRY_FLAGS_?          4
// #define ENTRY_FLAGS_?          2
// #define ENTRY_FLAGS_?          1

typedef struct AtomicDictEntryLoc {
    AtomicDictEntry *entry;
    uint64_t location;
} AtomicDictEntryLoc;

/*
 * Node layout in memory
 *
 * +--------+--------+----------+
 * | index  |  tag   | distance |
 * +--------+--------+----------+
 * */
#define NODE_SIZE 64
#define DISTANCE_MASK ((1ULL << 8) - 1)
#define TAG_MASK(meta) (((1ULL << (NODE_SIZE - (meta)->log_size)) - 1) - DISTANCE_MASK)
#define TOMBSTONE(meta) (TAG_MASK(meta))

typedef struct AtomicDictNode {
    uint64_t node;
    uint64_t index;
    uint64_t tag;
    uint64_t distance;
} AtomicDictNode;


/// pages
#define ATOMIC_DICT_LOG_ENTRIES_IN_PAGE (ATOMIC_DICT_MIN_LOG_SIZE)
#define ATOMIC_DICT_ENTRIES_IN_PAGE (1 << ATOMIC_DICT_LOG_ENTRIES_IN_PAGE)

// Would like each entry to be cache line-aligned, but PyObject_New does not
// guarantee that. The padding still prevents false sharing.
// CEREGGII_ALIGNED(LEVEL1_DCACHE_LINESIZE)
typedef struct AtomicDictPaddedEntry {
    AtomicDictEntry entry;
    int8_t _padding[LEVEL1_DCACHE_LINESIZE - sizeof(AtomicDictEntry)];
} AtomicDictPaddedEntry;

typedef struct AtomicDictPage {
    PyObject_HEAD

    struct AtomicDictPage *next_pending;
    // PyObject *iteration;
    bool frozen;

    AtomicDictPaddedEntry entries[ATOMIC_DICT_ENTRIES_IN_PAGE];
} AtomicDictPage;

extern PyTypeObject AtomicDictPage_Type;

int AtomicDictPage_traverse(AtomicDictPage *self, visitproc visit, void *arg);

int AtomicDictPage_clear(AtomicDictPage *self);

void AtomicDictPage_dealloc(AtomicDictPage *self);

void begin_defer_page_dealloc(void);

void end_defer_page_dealloc(void);


/// meta
struct AtomicDictMeta;
typedef struct AtomicDictMeta AtomicDictMeta;

struct AtomicDictMeta {
    PyObject_HEAD

    uint8_t log_size;  // = node index_size

    uint64_t *index;

    AtomicDictPage **pages;
    int64_t greatest_allocated_page;

    // migration
    AtomicDictMeta *new_gen_metadata;
    uintptr_t resize_leader;
    int64_t node_to_migrate;
    int64_t *participants;
    int32_t participants_count;
    AtomicEvent *new_metadata_ready;
    AtomicEvent *node_migration_done;
    AtomicEvent *resize_done;
};

#define SIZE_OF(meta) (1ll << (meta)->log_size)

int AtomicDictMeta_traverse(AtomicDictMeta *self, visitproc visit, void *arg);

int AtomicDictMeta_clear(AtomicDictMeta *self);

void AtomicDictMeta_dealloc(AtomicDictMeta *self);

extern PyTypeObject AtomicDictMeta_Type;

AtomicDictMeta *AtomicDictMeta_New(uint8_t log_size);

AtomicDictMeta *AtomicDictMeta_NewBase(void);

void meta_clear_index(AtomicDictMeta *meta);

int meta_init_pages(AtomicDictMeta *meta);

int meta_copy_pages(AtomicDictMeta *from_meta, AtomicDictMeta *to_meta);

AtomicDictPage *AtomicDictPage_New(void);

uint64_t page_of(uint64_t entry_ix);

uint64_t position_in_page_of(uint64_t entry_ix);

AtomicDictPage *acquire_page(AtomicDictMeta *meta, uint64_t page_ix);

AtomicDictEntry *get_entry_and_page_at(uint64_t ix, AtomicDictMeta *meta, AtomicDictPage **page_out);

AtomicDictEntry *get_entry_at(uint64_t ix, AtomicDictMeta *meta);

int copy_and_get_entry_at(AtomicDictMeta *meta, uint64_t entry_ix,
                          AtomicDictEntry **entry_p, AtomicDictEntry *entry);

void read_entry(AtomicDictEntry *entry_p, AtomicDictEntry *entry);

typedef struct AtomicDictSnapshot {
    PyObject_HEAD
    AtomicDictMeta *meta;
} AtomicDictSnapshot;

extern PyTypeObject AtomicDictSnapshot_Type;
PyObject *AtomicDictSnapshot_GetItem(AtomicDictSnapshot *self, PyObject *key);
int AtomicDictSnapshot_traverse(AtomicDictSnapshot *self, visitproc visit, void *arg);
int AtomicDictSnapshot_clear(AtomicDictSnapshot *self);
void AtomicDictSnapshot_dealloc(AtomicDictSnapshot *self);


/// operations on nodes (see ./node_ops.c)
#define UPPER_SEED 12923598712359872066ull
#define LOWER_SEED 7467732452331123588ull
#define REHASH(x) (uint64_t) ( \
    (uint64_t) cereggii_crc32_u64((uint64_t)(x), LOWER_SEED) \
    | (((uint64_t) cereggii_crc32_u64((uint64_t)(x), UPPER_SEED)) << 32ull))

void compute_raw_node(AtomicDictNode *node, AtomicDictMeta *meta);

int check_tag(Py_hash_t hash, AtomicDictNode node, AtomicDictMeta *meta);

void parse_node_from_raw(uint64_t node_raw, AtomicDictNode *node,
                                 AtomicDictMeta *meta);

uint64_t distance0_of(Py_hash_t hash, AtomicDictMeta *meta);

uint64_t read_raw_node_at(uint64_t ix, AtomicDictMeta *meta);

int is_empty(AtomicDictNode *node);

int is_tombstone(AtomicDictNode *node);

void read_node_at(uint64_t ix, AtomicDictNode *node, AtomicDictMeta *meta);

void write_node_at(uint64_t ix, AtomicDictNode *node, AtomicDictMeta *meta);

void write_raw_node_at(uint64_t ix, uint64_t raw_node, AtomicDictMeta *meta);

int atomic_write_node_at(uint64_t ix, AtomicDictNode *expected, AtomicDictNode *desired, AtomicDictMeta *meta);

void print_node_at(uint64_t ix, AtomicDictMeta *meta);


/// reservation buffer (see ./reservation_buffer.c)
#define RESERVATION_BUFFER_SIZE 64

typedef struct AtomicDictReservationBuffer {
    uint64_t start;
    uint8_t size, used;
} AtomicDictReservationBuffer;

void reservation_buffer_put(AtomicDictReservationBuffer *rb, uint64_t location, uint8_t size, AtomicDictMeta *meta);

void reservation_buffer_put_back_one(AtomicDictReservationBuffer *rb);

void reservation_buffer_pop(AtomicDictReservationBuffer *rb, AtomicDictEntryLoc *entry_loc, AtomicDictMeta* meta);

int get_empty_entry(AtomicDict *self, AtomicDictMeta *meta, AtomicDictReservationBuffer *rb, AtomicDictEntryLoc *entry_loc, Py_hash_t hash);

int atomic_dict_entry_ix_sanity_check(uint64_t entry_ix, AtomicDictMeta *meta);


/// accessor storage
typedef struct AtomicDictAccessorStorage {
    struct AtomicDictAccessorStorage *next_accessor;
    AtomicDictMeta *meta;
    int64_t local_len;
    int64_t local_inserted;
    int64_t local_tombstones;
    int32_t accessor_ix;
    PyMutex self_mutex;
    AtomicDictReservationBuffer reservation_buffer;
} AtomicDictAccessorStorage;

#define FOR_EACH_ACCESSOR(atomic_dict, a) \
    for ( \
        (a) = atomic_load_explicit((_Atomic (AtomicDictAccessorStorage *) *) &(atomic_dict)->accessors, memory_order_acquire); \
        (a) != NULL; \
        (a) = atomic_load_explicit((_Atomic (AtomicDictAccessorStorage *) *) &(a)->next_accessor, memory_order_acquire) \
    )

AtomicDictAccessorStorage *get_or_create_accessor_storage(AtomicDict *self);

AtomicDictAccessorStorage *get_accessor_storage(Py_tss_t *accessor_key);

void free_accessor_storage(AtomicDictAccessorStorage *self);

void free_accessor_storage_list(AtomicDictAccessorStorage *head);

AtomicDictMeta *get_meta(AtomicDict *self, AtomicDictAccessorStorage *storage);

void begin_synchronous_operation(AtomicDict *self);

void end_synchronous_operation(AtomicDict *self);

int64_t approx_len(AtomicDict *self);

int64_t approx_inserted(AtomicDict *self);

void accessor_len_inc(AtomicDict *self, AtomicDictAccessorStorage *storage, int32_t inc);

void accessor_inserted_inc(AtomicDict *self, AtomicDictAccessorStorage *storage, int32_t inc);

void accessor_tombstones_inc(AtomicDict *self, AtomicDictAccessorStorage *storage, int32_t inc);

int lock_accessor_storage_or_help_resize(AtomicDict* self, AtomicDictAccessorStorage *storage, AtomicDictMeta *meta);

void unlock_accessor_storage(AtomicDictAccessorStorage *storage);

/// migrations
int grow(AtomicDict *self);

int maybe_help_resize(AtomicDict* self, AtomicDictMeta *meta, PyMutex *self_mutex);

int resize(AtomicDict *self, AtomicDictMeta *current_meta);

int leader_resize(AtomicDict *self, AtomicDictMeta *current_meta);

void follower_resize(AtomicDict* self, AtomicDictMeta *current_meta);

void common_resize(AtomicDict* self, AtomicDictMeta *current_meta, AtomicDictMeta *new_meta);

void migrate_node(AtomicDictNode *node, uint64_t current_pos, AtomicDictMeta* current_meta, AtomicDictMeta *new_meta, uint64_t trailing_cluster_start, uint64_t trailing_cluster_size);

uint64_t migrate_node_d0(AtomicDictNode *node, uint64_t current_pos, AtomicDictMeta* current_meta, AtomicDictMeta *new_meta);

int64_t migrate_nodes(AtomicDictMeta *current_meta, AtomicDictMeta *new_meta);

int nodes_migration_done(AtomicDictMeta *accessors);


/// iter
struct AtomicDictFastIterator {
    PyObject_HEAD

    AtomicDict *dict;
    AtomicDictMeta *meta;
    uint64_t position;

    int partitions;
};

extern PyTypeObject AtomicDictFastIterator_Type;

void AtomicDictFastIterator_dealloc(AtomicDictFastIterator *self);

PyObject *AtomicDictFastIterator_Next(AtomicDictFastIterator *self);

PyObject *AtomicDictFastIterator_GetIter(AtomicDictFastIterator *self);


/// semi-internal
typedef struct AtomicDictSearchResult {
    int error;
    int found;
    int retry;
    uint64_t position;
    AtomicDictNode node;
    AtomicDictEntry *entry_p;
    AtomicDictEntry entry;
} AtomicDictSearchResult;

typedef enum {
    LOOKUP_ACQUIRE_NONE,
    LOOKUP_ACQUIRE_PAGE,
    LOOKUP_ACQUIRE_PAGE_AND_VALUE,
} AtomicDictLookupMode;

void lookup(AtomicDictMeta *meta, PyObject *key, Py_hash_t hash,
            AtomicDictSearchResult *result, AtomicDictLookupMode mode);

void lookup_entry(AtomicDictMeta *meta, uint64_t entry_ix, Py_hash_t hash,
                            AtomicDictSearchResult *result);

void delete_(AtomicDictMeta *meta, PyObject *key, Py_hash_t hash, AtomicDictSearchResult *result);

int unsafe_insert(AtomicDictMeta *meta, Py_hash_t hash, uint64_t pos);

PyObject* expected_insert_or_update(AtomicDictMeta *meta, PyObject *key, Py_hash_t hash,
                                    PyObject *expected, PyObject *desired,
                                    AtomicDictEntryLoc *entry_loc, int *must_grow, int skip_entry_check);

#endif //CEREGGII_DEV_ATOMIC_DICT_INTERNAL_H
