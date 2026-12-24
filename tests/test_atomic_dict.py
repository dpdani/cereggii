# SPDX-FileCopyrightText: 2023-present dpdani <git@danieleparmeggiani.me>
#
# SPDX-License-Identifier: Apache-2.0
import gc
import itertools
import random
import threading
import weakref
from collections import Counter

import cereggii
import pytest
from cereggii import AtomicDict, AtomicInt64, ConcurrentUsageDetected, ThreadHandle
from pytest import raises

from .atomic_dict_hashing_utils import keys_for_hash_for_log_size
from .utils import TestingThreadSet, eventually_raises, skip_if_gil_enabled_build, gc_collect_until_stable


class HashError(Exception):
    pass


class EqError(Exception):
    pass


class HostileKey:
    def __init__(self, value, hash_value=42, *, hash_error=False, eq_error=False):
        self.value = value
        self.hash_value = hash_value
        self.hash_error = hash_error
        self.eq_error = eq_error
        self.hash_calls = 0
        self.eq_calls = 0

    def __hash__(self):
        self.hash_calls += 1
        if self.hash_error:
            raise HashError(self.value)
        return self.hash_value

    def __eq__(self, other):
        self.eq_calls += 1
        if self.eq_error:
            raise EqError(self.value)
        if not isinstance(other, HostileKey):
            return NotImplemented
        return self.value == other.value

    def __repr__(self) -> str:
        return f"<{self.__class__.__qualname__}({self.value}, hash={self.hash_value})>"


def test_init():
    AtomicDict()
    AtomicDict(
        {
            "spam": 42,
            3: 4,
        }
    )
    AtomicDict(min_size=120)
    AtomicDict(min_size=64, initial={1: 0})
    AtomicDict[str, int]({"spam": 42})
    with raises(TypeError):
        AtomicDict(None)
    with pytest.raises(ValueError):
        AtomicDict(min_size=-1)
    with pytest.raises(OverflowError):
        AtomicDict(min_size=-(2**100))
    with pytest.raises(ValueError):
        AtomicDict(min_size=2**56 + 1)
    with pytest.raises(ValueError):
        AtomicDict(buffer_size=0)
    with pytest.raises(ValueError):
        AtomicDict(buffer_size=3)
    with pytest.raises(ValueError):
        AtomicDict(buffer_size=65)
    with pytest.raises(ValueError):
        AtomicDict(buffer_size=-1)
    for x in (1.5, "16", None):
        with pytest.raises(TypeError):
            AtomicDict(buffer_size=x)
        with pytest.raises(TypeError):
            AtomicDict(min_size=x)
    with pytest.raises(TypeError):
        AtomicDict({}, {}, initial={})
    with pytest.raises(TypeError):
        AtomicDict(initial=[])


def test_multiple_inits():
    d = AtomicDict()
    with raises(RuntimeError):
        d.__init__()


def test_concurrent_inits():
    n = 10
    barrier = threading.Barrier(n)
    d = AtomicDict.__new__(AtomicDict)
    exceptions = AtomicInt64(0)

    @TestingThreadSet.repeat(n)
    def initializers():
        barrier.wait()
        try:
            d.__init__()
        except RuntimeError:
            exceptions.increment_and_get()
        for _ in range(100):
            d[_] = _

    initializers.start_and_join()
    assert exceptions == n - 1


def test_debug():
    d = AtomicDict({"key": "value"} | {1: 0}, min_size=64)
    dbg = d._debug()
    assert type(dbg) is dict
    assert "meta" in dbg
    assert "index" in dbg
    assert "pages" in dbg
    del dbg
    gc_collect_until_stable()
    d._debug()
    gc_collect_until_stable()


def test_log_size_bumped():
    keys = [i * 64 for i in range(10)]
    d = AtomicDict({k: None for k in keys})
    for k in keys:
        assert d[k] is None
    keys = [i * 64 for i in range(26)]
    d = AtomicDict({k: None for k in keys})
    for k in keys:
        assert d[k] is None


def test_key_error():
    d = AtomicDict()
    with raises(KeyError):
        d[0]


def test_getitem():
    d = AtomicDict({"spam": 42})
    assert d["spam"] == 42
    with raises(TypeError, match="unhashable type"):
        d[list()]
    with raises(TypeError, match="unhashable type"):
        d.get(list())


def test_getitem_confused():
    d = AtomicDict()
    d[0] = 1
    assert d[0] == 1
    d[64] = 2
    assert d[64] == 2
    d[128] = 3
    assert d[128] == 3
    with raises(KeyError):
        d[256]


def test_setitem_updates_a_value_set_at_init():
    d = AtomicDict({0: 1})
    d[0] = 3
    assert d[0] == 3


def test_setitem_inserts_a_value():
    d = AtomicDict(min_size=64 - 1)
    d[0] = 42
    d[2] = 2
    d[67108864] = 1  # 67108864 = 1 << 26 => hash(67108864) == hash(0)
    assert d[0] == 42
    assert d[2] == 2
    assert d[67108864] == 1
    d = AtomicDict(min_size=(1 << 7) - 1)
    d[0] = 42
    d[2] = 2
    d[67108864] = 1
    assert d[0] == 42
    assert d[2] == 2
    assert d[67108864] == 1
    d = AtomicDict(min_size=(1 << 11) - 1)
    d[0] = 42
    d[2] = 2
    d[67108864] = 1
    assert d[0] == 42
    assert d[2] == 2
    assert d[67108864] == 1
    d = AtomicDict(min_size=(1 << 26) - 1)
    d[0] = 42
    d[2] = 2
    d[67108864] = 1
    assert d[0] == 42
    assert d[2] == 2
    assert d[67108864] == 1


def test_setitem_updates_an_inserted_value():
    d = AtomicDict()
    d[0] = 1
    assert d[0] == 1
    d[0] = 2
    assert d[0] == 2


def test_full_dict():
    d = AtomicDict({k: None for k in range(63)})
    assert len(d._debug()["index"]) == 128
    d = AtomicDict(min_size=64)
    for k in range(62):
        d[k] = None
    assert len(d._debug()["index"]) == 128
    d = AtomicDict({k: None for k in range((1 << 10) - 1)})
    assert len(d._debug()["index"]) == 1 << 11
    d = AtomicDict(min_size=1 << 10)
    for k in range((1 << 10) - 2):
        d[k] = None
    assert len(d._debug()["index"]) == 1 << 11


def test_dealloc():
    d = AtomicDict({"spam": 42})
    del d
    gc_collect_until_stable()


def test_concurrent_insert():
    d = AtomicDict(min_size=64 * 2)

    @TestingThreadSet.repeat(1)
    def thread_1():
        d[0] = 1
        d[1] = 1
        d[2] = 1

    @TestingThreadSet.repeat(1)
    def thread_2():
        d[3] = 2
        d[4] = 2
        d[2] = 2

    (thread_1 | thread_2).start_and_join()
    assert d[0] == 1
    assert d[1] == 1
    assert d[2] in (1, 2)
    assert d[3] == 2
    assert d[4] == 2


def test_get_default():
    d = AtomicDict()
    d["key"] = "value"
    assert d.get(1) is None
    assert d.get(1, "default") == "default"
    assert d.get("key") == "value"


def test_delete():
    d = AtomicDict({"spam": "lovely", "atomic": True})
    del d["atomic"]
    with raises(KeyError):
        del d["atomic"]
    d["flower"] = "cereus greggii"
    del d["flower"]
    with raises(KeyError):
        del d["flower"]


def test_delete_concurrent():
    d = AtomicDict({"spam": "lovely", "atomic": True, "flower": "cereus greggii"})
    key_error_1 = False
    key_error_2 = False

    @TestingThreadSet.repeat(1)
    def thread_1():
        del d["spam"]
        try:
            del d["flower"]
        except KeyError:
            nonlocal key_error_1
            key_error_1 = True

    @TestingThreadSet.repeat(1)
    def thread_2():
        del d["atomic"]
        try:
            del d["flower"]
        except KeyError:
            nonlocal key_error_2
            key_error_2 = True

    (thread_1 | thread_2).start_and_join()
    with raises(KeyError):
        d["spam"]
    with raises(KeyError):
        d["atomic"]
    with raises(KeyError):
        d["flower"]
    assert key_error_1 or key_error_2


# I believe this test was made unreliable by 3.14's new incremental GC.
# It was probably too strict to begin with.
# def test_memory_leak():
#     import tracemalloc
#
#     tracemalloc.start()
#
#     for _ in range(100):
#         AtomicDict({"spam": "lovely", "atomic": True, "flower": "cereus greggii"})
#
#     snap = tracemalloc.take_snapshot()
#     tracemalloc.stop()
#
#     snap = snap.statistics("traceback")
#     statistics = []
#     for stat in snap:
#         tb = stat.traceback[-1]
#         if tb.filename == __file__:
#             statistics.append(stat)
#
#     assert len(statistics) == 0


def test_grow():
    keys = keys_for_hash_for_log_size[6]
    d = AtomicDict({keys[0][0]: None, keys[1][0]: None, keys[0][1]: None, keys[1][1]: None})
    assert d._debug()["meta"]["log_size"] == 7
    assert len(list(filter(lambda _: _ != 0, Counter(d._debug()["index"]).keys()))) == len({0, 1, 64, 65})
    d[keys[0][2]] = None
    # assert d._debug()["meta"]["log_size"] == 7
    nodes = Counter(d._debug()["index"])
    assert len(list(filter(lambda _: _ != 0, nodes))) == len({0, 1, 64, 65, 128})
    for _ in nodes:
        if _ != 0:
            assert nodes[_] == 1
    for _ in [keys[0][0], keys[1][0], keys[0][1], keys[1][1], keys[0][2]]:
        assert d[_] is None

    d = AtomicDict({keys[_][0]: None for _ in range(63)})
    assert d._debug()["meta"]["log_size"] == 7
    d[keys[0][1]] = None
    assert d._debug()["meta"]["log_size"] == 7
    for _ in [*[keys[k][0] for k in range(63)], keys[0][1]]:
        assert d[_] is None


def test_grow_then_shrink():
    d = AtomicDict()
    assert d._debug()["meta"]["log_size"] == 7
    for _ in range(2**10):
        debug = d._debug()
        assert len(Counter(debug["index"]).keys()) == _ + 1, debug["meta"]["log_size"]
        d[_] = None
    assert d._debug()["meta"]["log_size"] == 11
    for _ in range(2**10):
        del d[_]
    for _ in range(2**20, 2**20 + 2**14):
        d[_] = None
    assert d._debug()["meta"]["log_size"] == 15
    for _ in range(2**20, 2**20 + 2**14):
        del d[_]


@pytest.mark.skip()
def test_large_grow_then_shrink():
    d = AtomicDict()
    assert d._debug()["meta"]["log_size"] == 6
    for _ in range(2**25):
        d[_] = None
    assert d._debug()["meta"]["log_size"] == 26
    for _ in range(2**25):
        del d[_]
    assert d._debug()["meta"]["log_size"] == 7


@pytest.mark.skip()
def test_large_pre_allocated_grow_then_shrink():
    d = AtomicDict(min_size=2**26)
    assert d._debug()["meta"]["log_size"] == 26
    for _ in range(2**25):
        d[_] = None
    assert d._debug()["meta"]["log_size"] == 26
    for _ in range(2**25):
        del d[_]
    assert d._debug()["meta"]["log_size"] == 26


def test_dont_implode():
    d = AtomicDict({1: None, 10: None})
    del d[1]
    d[2] = None
    assert d[2] is None
    assert d._debug()["meta"]["log_size"] == 7


def test_readers_and_cas_writers_during_repeated_growth():
    d = AtomicDict({"counter": 0})
    writers = 4
    increments = 200
    barrier = threading.Barrier(writers + 2)
    errors = []

    @TestingThreadSet.repeat(writers)
    def cas_writers():
        barrier.wait()
        for _ in range(increments):
            while True:
                current = d["counter"]
                if d.compare_and_set("counter", current, current + 1):
                    break

    @TestingThreadSet.repeat(1)
    def grower():
        barrier.wait()
        for i in range(1500):
            d[("grow", i)] = i

    @TestingThreadSet.repeat(1)
    def reader():
        barrier.wait()
        for _ in range(3000):
            value = d.get("counter")
            if not isinstance(value, int):
                errors.append(value)

    (cas_writers | grower | reader).start_and_join()
    assert not errors
    assert d["counter"] == writers * increments
    assert len(d) == 1501


def test_len_bounds():
    d = AtomicDict()
    assert d.len_bounds() == (0, 0)
    assert d.approx_len() == 0
    for _ in range(10):
        d[_] = None
    assert d.len_bounds() == (10, 10)
    assert d.approx_len() == 10
    for _ in range(100):
        d[_] = None
    assert d.len_bounds() == (100, 100)
    assert d.approx_len() == 100
    for _ in range(100):
        del d[_]
    assert d.len_bounds() == (0, 0)
    assert d.approx_len() == 0


def test_approx_len_concurrent():
    d = AtomicDict()
    final_len = 10000
    n = 10
    assert final_len % n == 0
    barrier = threading.Barrier(n)

    @TestingThreadSet.range(n)
    def threads(thread_id):
        barrier.wait()
        for _ in range(final_len // n):
            d[_ + (final_len // n) * thread_id] = None
            assert 0 <= d.approx_len() <= final_len

    threads.start_and_join()
    assert d.approx_len() == len(d) == final_len


def test_issue_75():
    # https://github.com/dpdani/cereggii/issues/75
    d = AtomicDict()
    for _ in range(10000):
        d[_] = _
    assert d.approx_len() == 10000
    for _ in range(100):
        d[_] = _
    assert d.approx_len() == 10000


def test_fast_iter():
    min_log_size = 128
    d = AtomicDict(min_size=2 * 4 * min_log_size * 2)  # = 1024
    for _ in range(1, min_log_size):  # must offset for entry number 0
        d[_] = 1
    for _ in range(min_log_size):
        d[_ + min_log_size] = 2
    for p in range(1, 4):
        for _ in range(p * 2 * min_log_size, p * 2 * min_log_size + min_log_size):
            d[_] = 1
        for _ in range(p * 2 * min_log_size, p * 2 * min_log_size + min_log_size):
            d[_ + min_log_size] = 2

    @TestingThreadSet.repeat(1)
    def partition_1():
        n = 0
        for _, v in d.fast_iter(partitions=2, this_partition=0):
            assert v == 1
            n += 1
        assert n == 4 * min_log_size - 1

    @TestingThreadSet.repeat(1)
    def partition_2():
        n = 0
        for _, v in d.fast_iter(partitions=2, this_partition=1):
            assert v == 2
            n += 1
        assert n == 4 * min_log_size

    (partition_1 | partition_2).start_and_join()


@pytest.mark.parametrize("size,partitions", [(0, 1), (1, 4), (100, 7), (100, 128)])
def test_fast_iter_partitions_form_exact_union(size, partitions):
    d = AtomicDict({i: i * 2 for i in range(size)})
    items = []
    for partition in range(partitions):
        items.extend(d.fast_iter(partitions, partition))
    assert len(items) == size
    assert dict(items) == {i: i * 2 for i in range(size)}


def test_fast_iterator_keeps_dictionary_and_generation_alive():
    d = AtomicDict({i: i for i in range(200)})
    reference = weakref.ref(d)
    iterator = d.fast_iter()
    del d
    gc_collect_until_stable()
    assert reference() is not None
    assert dict(iterator) == {i: i for i in range(200)}
    with pytest.raises(StopIteration):
        next(iterator)
    with pytest.raises(StopIteration):
        next(iterator)
    del iterator
    gc_collect_until_stable()
    assert reference() is None


def test_fast_iter_cannot_be_manually_created():
    d = AtomicDict()
    AtomicDictFastIter = type(d.fast_iter())
    with pytest.raises(TypeError):
        AtomicDictFastIter()


def test_fast_iter_does_not_yield_partial_entries():
    d = AtomicDict()
    items = []

    class Key(HostileKey):
        __hash__ = HostileKey.__hash__

        def __eq__(self, other):
            eq = super().__eq__(other)
            items[:] = [i for i in d.fast_iter()]
            return eq

    d[Key(1)] = "ciao"
    d[Key(2)] = "ciao"
    assert len(items) == 1
    key, _ = items[0]
    assert key.value == 1


def test_fast_iter_cycle_is_collectable():
    d = AtomicDict()
    reference = weakref.ref(d)
    d["iterator"] = d.fast_iter()

    # grow the dict, with the iter still pointing to the old metadata
    for i in range(500):
        d[i] = i

    del d
    gc_collect_until_stable()
    assert reference() is None


@skip_if_gil_enabled_build(reason="cannot occur in GIL-enabled builds")
@eventually_raises(ConcurrentUsageDetected, repetitions=200)
def test_fast_iter_race_with_delete():
    # see https://github.com/dpdani/cereggii/issues/88
    num_iterating = 6
    num_deleting = 3
    num_inserting = 3
    num_keys = 10000
    d = AtomicDict()
    barrier = threading.Barrier(num_deleting + num_inserting + num_iterating)
    stop = threading.Event()

    @TestingThreadSet.repeat(num_iterating)
    def iterating():
        dh = ThreadHandle(d)
        barrier.wait()
        while not stop.is_set():
            for _, _ in dh.fast_iter():
                pass

    @TestingThreadSet.repeat(num_deleting)
    def deleting():
        dh = ThreadHandle(d)
        barrier.wait()
        for _ in reversed(range(num_keys)):
            try:
                del dh[_]
            except KeyError:
                pass

    @TestingThreadSet.repeat(num_inserting)
    def inserting():
        dh = ThreadHandle(d)
        barrier.wait()
        for _ in reversed(range(num_keys)):
            dh[_] = None

    (iterating | deleting | inserting).start()
    try:
        (deleting | inserting).join()
    finally:
        stop.set()
        (iterating | deleting | inserting).join()


def test_racy_deletes():
    num_deleting = 2
    num_inserting = 2
    num_keys = 100_000
    d = AtomicDict(min_size=num_keys)
    barrier = threading.Barrier(num_deleting + num_inserting)

    @TestingThreadSet.repeat(num_deleting)
    def deleting():
        dh = ThreadHandle(d)
        barrier.wait()
        for _ in range(num_keys):
            try:
                del dh[_]
            except KeyError:
                pass

    @TestingThreadSet.repeat(num_inserting)
    def inserting():
        dh = ThreadHandle(d)
        barrier.wait()
        for _ in range(num_keys):
            dh[_] = None

    (deleting | inserting).start_and_join()


class Payload:
    pass


def test_cycles_and_replaced_objects_are_collectable():
    finalized = []
    d = AtomicDict()
    key, value = Payload(), Payload()
    key.owner = d
    value.owner = d
    weakref.finalize(key, finalized.append, "key")
    weakref.finalize(value, finalized.append, "value")
    d[key] = value
    del key, value, d
    gc_collect_until_stable()
    assert sorted(finalized) == ["key", "value"]


def test_compare_and_set():
    d = AtomicDict(
        {
            "spam": 0,
            "foo": None,
        }
    )
    assert d.compare_and_set(key="spam", expected=0, desired=100) is True
    assert d["spam"] == 100
    assert d.compare_and_set(key="foo", expected=100, desired=0) is False
    assert d["foo"] is None
    assert d.compare_and_set(key="witch", expected=cereggii.NOT_FOUND, desired="duck") is True
    assert d["witch"] == "duck"
    assert d.compare_and_set(key="foo", expected=cereggii.ANY, desired=0) is True
    assert d["foo"] == 0
    assert d.compare_and_set(key="bar", expected=cereggii.ANY, desired="baz") is True
    assert d["bar"] == "baz"


@pytest.mark.parametrize("expected", [1, 2, cereggii.NOT_FOUND])
def test_compare_and_set_releases_references(expected):
    key, desired = Payload(), Payload()
    key_ref, desired_ref = weakref.ref(key), weakref.ref(desired)
    d = AtomicDict({key: 1})
    d.compare_and_set(key, expected, desired)
    del d, key, desired
    gc_collect_until_stable()
    assert key_ref() is None
    assert desired_ref() is None


def test_compare_and_set_or_raise():
    d = AtomicDict({"key": 1})
    assert d.compare_and_set_or_raise(key="key", expected=1, desired=2) is None
    with pytest.raises(cereggii.ExpectationFailed):
        d.compare_and_set_or_raise("key", 1, 3)
    assert d["key"] == 2


def test_batch_getitem():
    keys_count = 2**12
    d = AtomicDict({_: _ for _ in range(keys_count)})
    batch = {random.randrange(0, 2 * keys_count): None for _ in range(keys_count // 2)}  # noqa: S311
    d.batch_getitem(batch)
    for k in batch:
        assert d.get(k, cereggii.NOT_FOUND) == batch[k]


def test_batch_getitem_release_critical_section():
    # See https://github.com/dpdani/cereggii/pull/188
    d = AtomicDict()
    key = HostileKey("bad")
    batch = {key: None}
    key.hash_error = True

    for _ in range(2):
        with pytest.raises(HashError, match="bad"):
            d.batch_getitem(batch)


def test_batch_getitem_concurrent_delete():
    entered, resume = threading.Event(), threading.Event()

    class PausingKey:
        def __hash__(self):
            return 42

        def __eq__(self, other):
            entered.set()
            assert resume.wait(timeout=10)
            return True

    stored_key = PausingKey()
    old_val = Payload()
    d = AtomicDict({stored_key: old_val})
    del old_val

    lookup_key = PausingKey()
    batch = {lookup_key: None}

    @TestingThreadSet.repeat(1)
    def reader():
        d.batch_getitem(batch)

    reader.start()
    try:
        assert entered.wait(timeout=10)
        del d[stored_key]
        gc_collect_until_stable()
    finally:
        resume.set()
        reader.join(timeout=10)

    assert batch[lookup_key] is cereggii.NOT_FOUND


class DictSubclass(dict):
    pass


def test_batch_getitem_invalid_calls():
    d = AtomicDict()
    for chunk_size in (0, -1):
        with pytest.raises(ValueError, match="chunk_size"):
            d.batch_getitem({}, chunk_size)
    with pytest.raises(TypeError):
        d.batch_getitem(DictSubclass())
    with pytest.raises(TypeError):
        d.batch_getitem([])


def test_len():
    d = AtomicDict({_: None for _ in range(10)})
    assert len(d) == 10
    for _ in range(32):
        d[_ + 10] = None
    assert len(d) == 42
    for _ in range(32):
        d[_ + 10] = None
    assert len(d) == 42  # updates don't change count
    for _ in range(32):
        del d[_ + 10]
    assert len(d) == 10
    assert len(d) == 10  # test twice for len_dirty


def test_reduce():
    d = AtomicDict()
    data = [
        ("red", 1),
        ("green", 42),
        ("blue", 3),
        ("red", 5),
    ]

    def count(key, current, new):  # noqa: ARG001
        if current is cereggii.NOT_FOUND:
            return new
        return current + new

    d.reduce(data, count)
    assert d["red"] == 6
    assert d["green"] == 42
    assert d["blue"] == 3


def test_reduce_specialized_sum():
    d = AtomicDict()
    iterations = 1_000
    n = 4
    b = threading.Barrier(n)

    @TestingThreadSet.repeat(n)
    def threads():
        b.wait()
        data = ("spam", 1)
        d.reduce_sum(itertools.repeat(data, iterations))

    threads.start_and_join()
    assert d["spam"] == iterations * n


def test_reduce_specialized_and():
    d = AtomicDict()
    iterations = 100
    n = 4
    b = threading.Barrier(n)

    @TestingThreadSet.repeat(n)
    def threads():
        b.wait()
        truthy = [True, "spam", 1, [[]], (42,), {0}]
        falsy = [False, "", 0, [], tuple(), set()]
        data = (
            [("norwegian", truthy[_ % len(truthy)]) for _ in range(iterations)]
            + [("blue", truthy[_ % len(truthy)]) for _ in range(iterations)]
            + [("voom", truthy[_ % len(truthy)]) for _ in range(iterations)]
            + [("voom", falsy[_ % len(falsy)]) for _ in range(iterations)]
        )
        d.reduce_and(data)

    threads.start_and_join()
    assert d["norwegian"] and d["blue"] and not d["voom"]


def test_reduce_specialized_or():
    d = AtomicDict()
    iterations = 100
    n = 4
    b = threading.Barrier(n)

    @TestingThreadSet.repeat(n)
    def threads():
        b.wait()
        truthy = [True, "spam", 1, [[]], (42,), {0}]
        falsy = [False, "", 0, [], tuple(), set()]
        data = (
            [("norwegian", falsy[_ % len(falsy)]) for _ in range(iterations)]
            + [("blue", falsy[_ % len(falsy)]) for _ in range(iterations)]
            + [("voom", truthy[_ % len(truthy)]) for _ in range(iterations)]
            + [("voom", truthy[_ % len(truthy)]) for _ in range(iterations)]
        )
        d.reduce_and(data)

    threads.start_and_join()
    assert not d["norwegian"] and not d["blue"] and d["voom"]


def test_reduce_specialized_max():
    d = AtomicDict()
    iterations = 1_000
    n = 10
    b = threading.Barrier(n)

    @TestingThreadSet.range(n)
    def threads(i):
        b.wait()
        data = [("spam", _ * i) for _ in range(iterations)]
        d.reduce_max(data)

    threads.start_and_join()
    assert d["spam"] == (n - 1) * (iterations - 1)


def test_reduce_specialized_min():
    d = AtomicDict()
    iterations = 1_000
    n = 10
    b = threading.Barrier(n)

    @TestingThreadSet.range(n)
    def threads(i):
        b.wait()
        data = [("spam", _ * i) for _ in range(iterations)]
        d.reduce_min(data)

    threads.start_and_join()
    assert d["spam"] == 0


def test_reduce_specialized_list():
    d = AtomicDict()
    iterations = 1_000
    n = 10
    b = threading.Barrier(n)

    @TestingThreadSet.range(n)
    def threads(i):
        b.wait()
        data = [("spam", _ * i) for _ in range(iterations)]
        d.reduce_list(data)

    threads.start_and_join()
    expected = [_ * i for _ in range(iterations) for i in range(n)]
    assert sorted(d["spam"]) == sorted(expected)


def as_dict(atomic_dict: AtomicDict):
    dict_ = {}
    for key, value in atomic_dict.fast_iter():
        dict_[key] = value
    return dict_


def test_reduce_specialized_count():
    d = AtomicDict()
    d.reduce_count([])
    assert as_dict(d) == {}
    d = AtomicDict()
    d.reduce_count("gallahad")
    assert as_dict(d) == {'g': 1, 'a': 3, 'l': 2, 'h': 1, 'd': 1}
    d = AtomicDict()
    d.reduce_count({"red": 4, "blue": 2})
    assert as_dict(d) == {"red": 4, "blue": 2}

    # Counter(cats=4, dogs=8) kwargs syntax not supported


def test_reduce_specialized_count_invalid_values():
    # https://github.com/dpdani/cereggii/issues/71
    d = AtomicDict({"spam": "not a number"})
    with raises(TypeError):
        d.reduce_count(["spam"])
        # this call tries to execute this equivalent invalid code:
        #   d["spam"] = "not a number" + 1


def test_reduce_specialized_sum_invalid_values():
    # https://github.com/dpdani/cereggii/issues/71
    d = AtomicDict()
    with raises(ValueError):
        d.reduce_sum([(cereggii.ANY, cereggii.ANY)])
        # this call tries to execute this equivalent invalid code:
        #   d[cereggii.ANY] = cereggii.ANY


def test_reduce_count_key_eq_raises_during_flush():
    # See https://github.com/dpdani/cereggii/pull/146
    class EqRaises:
        def __init__(self, h):
            self.h = h

        def __hash__(self):
            return self.h

        def __eq__(self, other):
            raise RuntimeError("eq boom")

    d = AtomicDict()
    d[EqRaises(42)] = 0  # seed one key at hash 42 (no collision yet -> inserts fine)
    with raises(RuntimeError):
        d.reduce_count([EqRaises(42)])  # flush re-lookup collides -> __eq__ raises


def test_reduce_specialized_count_threads():
    d = AtomicDict()
    iterations = 1_000
    n = 10
    b = threading.Barrier(n)

    @TestingThreadSet.repeat(n)
    def threads():
        b.wait()
        data = ["spam" for _ in range(iterations)]
        d.reduce_count(data)

    threads.start_and_join()
    assert as_dict(d) == {"spam": iterations * n}


def test_get_handle():
    d = AtomicDict()
    h = d.get_handle()
    assert isinstance(h, cereggii.ThreadHandle)
    assert isinstance(h.get_handle(), cereggii.ThreadHandle)


def test_reentrant():
    d = AtomicDict()

    class Spam:
        def __del__(self):
            d["spam"] = 0

    def delitem():
        del d["spam"]

    def setitem():
        d["spam"] = 1

    for method in (delitem, setitem):
        d["spam"] = Spam()
        method()  # must not deadlock
        assert d["spam"] == 0


def test_reentrant_hash():
    d = AtomicDict({"side": 0})

    class MutatingHash:
        def __hash__(self):
            d["side"] = d["side"] + 1
            return 11

    key = MutatingHash()
    d[key] = "value"
    assert d[key] == "value" and d["side"] == 2


def test_reentrant_eq():
    d = AtomicDict()

    class MutatingEq(HostileKey):
        def __eq__(self, other):
            d["side"] = 2
            return super().__eq__(other)

        __hash__ = HostileKey.__hash__

    stored = MutatingEq("stored")
    d[stored] = "stored-value"
    assert d[HostileKey("stored")] == "stored-value"
    assert d["side"] == 2


def test_lookup_key_decref_reenters_dict():
    d = AtomicDict()

    class StoredKey(HostileKey):
        __hash__ = HostileKey.__hash__  # 42

        def __eq__(self, other):
            del d[self]
            return False

        def __del__(self):
            d[0] = True

    k = StoredKey("stored")
    d[k] = 1
    del k
    assert d.get(0) is None
    assert d.get(HostileKey("probe")) is None
    assert d[0] is True


def test_rehash_raises_type_error_for_unhashable_types():
    # see https://github.com/dpdani/cereggii/issues/89
    with raises(TypeError):
        AtomicDict()._rehash(set())


def test_new_raises_runtime_error_when_out_of_tss_keys():
    with raises(RuntimeError):
        d = None
        for _ in range(10_000):
            d = AtomicDict({0: d})
    gc_collect_until_stable()


def test_identical_key_bypasses_equality():
    key = HostileKey("key", eq_error=True)
    d = AtomicDict({key: 1})
    assert d[key] == 1
    assert key.eq_calls == 0


@pytest.mark.parametrize("hash_value", [-2, 1, 2**200 + 17])
def test_hostile_hash_values_and_equal_nonidentical_keys(hash_value):
    stored = HostileKey("same", hash_value)
    lookup = HostileKey("same", hash_value)
    d = AtomicDict({stored: "old"})
    assert d[lookup] == "old"
    d[lookup] = "new"
    assert len(d) == 1
    assert d[stored] == "new"
    assert lookup.eq_calls + stored.eq_calls == 2


def test_hash_exceptions_propagate_and_leave_contents_unchanged():
    bad = HostileKey("bad", hash_error=True)
    d = AtomicDict({"sentinel": object()})
    before = dict(d.fast_iter())
    operations = [
        lambda: d[bad],
        lambda: d.get(bad),
        lambda: d.__setitem__(bad, 1),
        lambda: d.__delitem__(bad),
        lambda: d.compare_and_set(bad, cereggii.ANY, 1),
        lambda: d.batch_getitem({bad: None}),
    ]
    for operation in operations:
        with pytest.raises(HashError):
            operation()
        assert dict(d.fast_iter()) == before
        assert d["sentinel"] is before["sentinel"]


@pytest.mark.parametrize("operation", ["get", "set", "delete", "cas"])
def test_equality_exceptions_propagate_without_corrupting_dict(operation):
    stored = HostileKey("stored", eq_error=True)
    probe = HostileKey("probe")
    d = AtomicDict({stored: "value"})
    with pytest.raises(EqError):
        if operation == "get":
            d[probe]
        elif operation == "set":
            d[probe] = "other"
        elif operation == "delete":
            del d[probe]
        else:
            d.compare_and_set(probe, cereggii.ANY, "other")
    assert d[stored] == "value"
    assert len(d) == 1


@pytest.mark.parametrize("key", ["missing", ("tuple", "key")])
def test_keyerror_contains_the_original_key(key):
    d = AtomicDict()
    with pytest.raises(KeyError) as raised:
        d[key]
    assert raised.value.args == (key,)
    with pytest.raises(KeyError) as raised:
        del d[key]
    assert raised.value.args == (key,)


def test_unhashable_keys_rejected():
    d = AtomicDict()
    operations = [
        lambda: d.__getitem__([]),
        lambda: d.get([]),
        lambda: d.__setitem__([], 1),
        lambda: d.__delitem__([]),
        lambda: d.compare_and_set([], cereggii.ANY, 1),
    ]
    for operation in operations[:-1]:
        with pytest.raises(TypeError, match="unhashable"):
            operation()


@pytest.mark.parametrize("partitions,this_partition", [(0, 0), (-1, 0), (1, -1), (1, 1), (2, 2)])
def test_fast_iter_partition_validation(partitions, this_partition):
    with pytest.raises(ValueError):
        AtomicDict().fast_iter(partitions, this_partition)


class NeverEqual:
    def __hash__(self):
        return 1

    def __eq__(self, other):
        return NotImplemented


def test_notimplemented_is_supported():
    first, second = NeverEqual(), NeverEqual()
    d = AtomicDict({first: 1})
    d[second] = 2
    assert d[first] == 1 and d[second] == 2 and len(d) == 2


def test_long_collision_probe_chains():
    d = AtomicDict()
    live = {}
    original_size = d._debug()["meta"]["log_size"]
    for repeat in range(8):
        new = [HostileKey(repeat * 40 + i) for i in range(40)]
        for key in new:
            d[key] = key.value
            live[key.value] = key
        for value in sorted(live)[::3]:
            del d[live.pop(value)]
        assert len(d) == len(live)
        for value, key in live.items():
            assert d[key] == value
    assert d._debug()["meta"]["log_size"] > original_size


def test_single_referent_after_resize():
    # After resizing, there may be accessor storages still referring to the old
    # metadata generation. The GC should ignore them and not traverse them.
    # See https://github.com/dpdani/cereggii/pull/148
    d = AtomicDict()
    payload = Payload()
    payload.cycle = payload
    payload_ref = weakref.ref(payload)
    d["payload"] = payload

    @TestingThreadSet.repeat(1)
    def pin_old_metadata():
        assert d["payload"] is payload  # noqa: F821

    pin_old_metadata.start_and_join()
    gc_was_enabled = gc.isenabled()
    gc.disable()
    try:
        original_log_size = d._debug()["meta"]["log_size"]
        for _ in range(200):
            d[_] = None
        assert d._debug()["meta"]["log_size"] > original_log_size
        metadata_generations = {
            referent for referent in gc.get_referents(d) if type(referent).__name__ == "_AtomicDictMeta"
        }
        assert len(metadata_generations) == 2
        pages = {
            referent
            for metadata in metadata_generations
            for referent in gc.get_referents(metadata)
            if type(referent).__name__ == "_AtomicDictPage"
        }
        payload_owners = sum(any(referent is payload for referent in gc.get_referents(page)) for page in pages)
        assert payload_owners == 1
        del payload
        gc.collect()
        collected_payload = payload_ref()
        assert collected_payload is not None
        assert d["payload"] is collected_payload
    finally:
        if gc_was_enabled:
            gc.enable()


def test_reservation_buffer():
    d = AtomicDict(buffer_size=1)

    d = AtomicDict({"a": 1}, buffer_size=1)
    d[0] = 1
    d[1] = 2

    d = AtomicDict({"a": 1, "b": 2, "c": 3}, buffer_size=4)
    d[0] = 10
    d[1] = 11
    d[2] = 12
    d[3] = 13
    d[4] = 14
