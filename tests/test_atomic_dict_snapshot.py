# SPDX-License-Identifier: Apache-2.0
import weakref

import pytest
from cereggii import AtomicDict, ExpectationFailed

from .utils import gc_collect_until_stable


def find_page_and_entry_idx(debug, key):
    # return x,y where key is at entry_y of page_x
    for i, page in enumerate(debug["pages"]):
        for entry in page["entries"]:
            if entry[3] == key:
                return i, entry[0]
    raise ValueError(f"Key {key!r} not found in any page")


def test_empty():
    d = AtomicDict()
    s = d.snapshot()
    with pytest.raises(KeyError):
        _ = s["missing"]
    with pytest.raises(TypeError):
        s["key"] = 1
    with pytest.raises(TypeError):
        del s["key"]
    d["key"] = 1
    with pytest.raises(KeyError):
        _ = s["key"]


def test_mutations():
    d = AtomicDict({"update": 1, "delete": 2, "cas": 3, "cas_fail": 4})
    s = d.snapshot()
    d["update"] = 10
    del d["delete"]
    assert d.compare_and_set("cas", 3, 30)
    assert not d.compare_and_set("cas_fail", 99, 99)
    with pytest.raises(ExpectationFailed):
        d.compare_and_set_or_raise("cas_fail", 99, 99)
    d["new"] = 40
    assert (s["update"], s["delete"], s["cas"], s["cas_fail"]) == (1, 2, 3, 4)
    with pytest.raises(KeyError):
        _ = s["new"]
    assert (d["update"], d["cas"], d["cas_fail"], d["new"]) == (10, 30, 4, 40)
    newer = d.snapshot()
    del d["update"]
    assert newer["update"] == 10
    assert s["update"] == 1


# TODO: snapshot也搞多线程
def test_mutations_stress():
    from threading import Barrier

    from .utils import ReraiseThread

    writers = 6
    rounds = 80
    d = AtomicDict({i: 0 for i in range(writers)})
    barrier = Barrier(writers + 1, timeout=10)

    def write(key):
        for value in range(1, rounds + 1):
            barrier.wait()
            d.compare_and_set(key, value - 1, value)
            barrier.wait()

    threads = [ReraiseThread(target=write, args=(key,)) for key in range(writers)]
    for thread in threads:
        thread.start()
    snapshots = []
    for value in range(rounds):
        s = d.snapshot()
        snapshots.append(s)
        barrier.wait()
        barrier.wait()
        assert [s[key] for key in range(writers)] == [value] * writers
        assert [d[key] for key in range(writers)] == [value + 1] * writers
    for thread in threads:
        thread.join(timeout=10)
        assert not thread.is_alive()
    for value, s in enumerate(snapshots):
        assert [s[key] for key in range(writers)] == [value] * writers


@pytest.mark.parametrize("buffer_size", [1, 4, 16, 64])
def test_growth(buffer_size):
    d = AtomicDict(buffer_size=buffer_size)
    d[0] = "data0"
    old = d.snapshot()
    for key in range(1, 500):
        d[key] = f"data{key}"
    new = d.snapshot()
    for key in range(500):
        del d[key]
    assert len(d) == 0
    assert old[0] == "data0"
    assert new[0] == "data0"
    for key in range(1, 500):
        with pytest.raises(KeyError):
            _ = old[key]
        assert new[key] == f"data{key}"


class Payload:
    pass


@pytest.mark.parametrize("buffer_size", [1, 4, 16, 64])
@pytest.mark.parametrize("mutation", [None, "delete", "update"])
def test_reservations(buffer_size, mutation):
    d = AtomicDict({0: 0}, buffer_size=buffer_size)
    snapshots = [d.snapshot() for _ in range(3)]
    if mutation == "delete":
        del d[0]
    elif mutation == "update":
        d[0] = -1
    for key in range(1, 70):
        d[key] = key
        debug = d._debug()
        page_idx, entry_idx = find_page_and_entry_idx(debug, key)
        assert page_idx == 0
        if key == 1:
            assert entry_idx == 2
    assert d._debug()["meta"]["log_size"] == 7
    assert all(s[0] == 0 for s in snapshots)


@pytest.mark.parametrize("buffer_size", [1, 4, 16])
def test_reservations_stress(buffer_size):
    from threading import Barrier

    from .utils import ReraiseThread

    d = AtomicDict(buffer_size=buffer_size)
    writers = 4
    rounds = 6
    barrier = Barrier(writers + 1)

    def write(worker):
        d[worker] = worker
        for round_number in range(1, rounds + 1):
            barrier.wait(timeout=10)
            barrier.wait(timeout=10)
            key = round_number * writers + worker
            d[key] = key
            barrier.wait(timeout=10)

    threads = [ReraiseThread(target=write, args=(worker,)) for worker in range(writers)]
    for thread in threads:
        thread.start()
    try:
        for round_number in range(1, rounds + 1):
            barrier.wait(timeout=10)
            old_page_max_idx = len(d._debug()["pages"]) - 1
            s = d.snapshot()
            barrier.wait(timeout=10)
            barrier.wait(timeout=10)
            debug = d._debug()
            for worker in range(writers):
                key = round_number * writers + worker
                page_idx, _ = find_page_and_entry_idx(debug, key)
                assert page_idx <= old_page_max_idx
                assert d[key] == key
                with pytest.raises(KeyError):
                    _ = s[key]
    except BaseException:
        barrier.abort()
        raise
    finally:
        for thread in threads:
            thread.join(timeout=10)
            assert not thread.is_alive()


def test_lifecycle():
    payload = Payload()
    payload_ref = weakref.ref(payload)
    d = AtomicDict({"key": payload})
    d_ref = weakref.ref(d)
    s = d.snapshot()
    del payload, d
    gc_collect_until_stable()
    assert d_ref() is None
    assert payload_ref() is not None
    assert s["key"] is payload_ref()
    del s
    gc_collect_until_stable()
    assert payload_ref() is None


def test_cycle_ref():
    payload = Payload()
    d = AtomicDict({"key": payload})
    payload.dictionary = d
    s = d.snapshot()
    payload.snapshot = s
    d["key"] = None
    refs = [weakref.ref(payload), weakref.ref(d)]
    del payload, d, s
    gc_collect_until_stable()
    assert all(ref() is None for ref in refs)


def test_hostile_key():
    from .test_atomic_dict import EqError, HashError, HostileKey

    key = HostileKey(1)
    d = AtomicDict({key: "value"})
    key.hash_error = key.eq_error = True
    s = d.snapshot()
    key.hash_error = key.eq_error = False
    assert s[key] == "value"

    keys = [HostileKey(i) for i in range(20)]
    d = AtomicDict({key: key.value for key in keys})
    s = d.snapshot()
    for i in range(20):
        assert s[HostileKey(i)] == i
    with pytest.raises(KeyError):
        _ = s[HostileKey(99)]
    with pytest.raises(TypeError):
        _ = s[[]]
    with pytest.raises(HashError):
        _ = s[HostileKey(0, hash_error=True)]
    keys[0].eq_error = True
    with pytest.raises(EqError):
        _ = s[HostileKey(0)]
    keys[0].eq_error = False
    assert s[HostileKey(0)] == 0


@pytest.mark.parametrize("operation", ["delete", "update"])
def test_same_key_race(operation):
    from .utils import ReraiseThread

    d = AtomicDict({'key': 0})
    s = d.snapshot()

    def write():
        if operation == "delete":
            del d['key']
        elif operation == "update":
            d['key'] = 2

    d.compare_and_set('key', 0, 1)

    thread = ReraiseThread(target=write)
    thread.start()
    thread.join(timeout=10)
    assert not thread.is_alive()
    assert s['key'] == 0
    if operation == "delete":
        with pytest.raises(KeyError):
            _ = d['key']
    elif operation == "update":
        assert d['key'] == 2


@pytest.mark.parametrize("operation", ["delete", "update"])
def test_same_key_race2(operation):
    from threading import Event

    from .utils import ReraiseThread

    entered, resume = Event(), Event()

    class Key:
        def __hash__(self):
            return 42

        def __eq__(self, other):
            # hook in key read
            # when first writer pasued here, it has hold an old entry pointer.
            # then another writer changed the current page to an unfrozen copy.
            entered.set()
            assert resume.wait(timeout=10)
            return isinstance(other, Key)

    key = Key()
    d = AtomicDict({key: 0})
    s = d.snapshot()

    def write():
        if operation == "delete":
            del d[Key()]
        elif operation == "update":
            d[Key()] = 2

    thread = ReraiseThread(target=write)
    thread.start()
    try:
        assert entered.wait(timeout=10)
        d.compare_and_set(key, 0, 1)
    finally:
        resume.set()
        thread.join(timeout=10)
    assert not thread.is_alive()
    assert s[key] == 0
    if operation == "delete":
        with pytest.raises(KeyError):
            _ = d[key]
    elif operation == "update":
        assert d[key] == 2


@pytest.mark.parametrize("operation", ["update", "delete"])
def test_reentrant_page_dealloc(operation):
    from .utils import ReraiseThread

    class Value:
        def __del__(self):
            d["reentrant"] = True

    def replace():
        d["key2"] = None

    class Key:
        def __hash__(self):
            return 42

        def __eq__(self, other):
            thread = ReraiseThread(target=replace)
            thread.start()
            thread.join()
            return True

    d = AtomicDict({Key(): 0, "key2": Value()})
    d.snapshot()
    if operation == "update":
        assert d.compare_and_set(Key(), 0, 1)
    else:
        del d[Key()]
    assert d["reentrant"] is True


# below are not reviewed yet
def test_reader_can_finish_on_retired_page_after_snapshot_is_released():
    from threading import Event

    from .utils import ReraiseThread

    entered, resume = Event(), Event()

    class Key:
        def __hash__(self):
            return 42

        def __eq__(self, other):
            entered.set()
            assert resume.wait(timeout=10)
            return isinstance(other, Key)

    key = Key()
    value = Payload()
    ref = weakref.ref(value)
    d = AtomicDict({key: value})
    s = d.snapshot()
    del value
    result = []

    def read(dictionary, results):
        results.append(dictionary[Key()])

    thread = ReraiseThread(target=read, args=(d, result))
    thread.start()
    try:
        assert entered.wait(timeout=10)
        d[key] = None
        del s
        gc_collect_until_stable()
        assert ref() is not None
    finally:
        resume.set()
        thread.join(timeout=10)
    assert not thread.is_alive()
    assert result[0] is ref()
    del result, thread
    gc_collect_until_stable()
    assert ref() is None
    assert d[key] is None


@pytest.mark.parametrize("operation", ["update", "delete", "cas_fail"])
def test_replaced_pages_reclaimed_while_dict_lives(operation):
    d = AtomicDict()
    refs = []
    for i in range(16):
        payload = Payload()
        refs.append(weakref.ref(payload))
        d["k"] = payload
        del payload
        s = d.snapshot()
        if operation == "cas_fail":
            assert not d.compare_and_set("k", None, i)
            assert d["k"] is s["k"] is refs[-1]()
            # Freeze any copy made by the failed CAS before overwriting it.
            s = d.snapshot()
        if operation == "delete":
            del d["k"]
        else:
            d["k"] = i
        assert s["k"] is refs[-1]()
        del s
        gc_collect_until_stable()
        assert refs[-1]() is None
    assert all(ref() is None for ref in refs)


def test_batch_getitem_can_finish_after_cow_and_snapshot_release():
    from threading import Event

    from .utils import ReraiseThread

    entered, resume = Event(), Event()

    class Key:
        def __hash__(self):
            return 42

        def __eq__(self, other):
            entered.set()
            assert resume.wait(timeout=10)
            return isinstance(other, Key)

    key = Key()
    value = Payload()
    ref = weakref.ref(value)
    d = AtomicDict({key: value})
    s = d.snapshot()
    del value
    lookup_key = Key()
    batch = {lookup_key: None}

    def read(dictionary, target):
        dictionary.batch_getitem(target)

    thread = ReraiseThread(target=read, args=(d, batch))
    thread.start()
    try:
        assert entered.wait(timeout=10)
        d[key] = None
        del s
        gc_collect_until_stable()
        assert ref() is not None
    finally:
        resume.set()
        thread.join(timeout=10)
    assert not thread.is_alive()
    assert batch[lookup_key] is ref()
    del batch, thread
    gc_collect_until_stable()
    assert ref() is None
    assert d[key] is None


def test_live_snapshot_protects_cycle_after_source_is_released():
    payload = Payload()
    payload.cycle = payload
    ref = weakref.ref(payload)
    d = AtomicDict({"key": payload})
    first = d.snapshot()
    second = d.snapshot()
    del payload, d, first
    gc_collect_until_stable()
    assert ref() is not None
    assert second["key"] is ref()
    del second
    gc_collect_until_stable()
    assert ref() is None


def test_allocation_failures_release_locks_and_preserve_snapshot():
    _testcapi = pytest.importorskip("_testcapi")
    if not hasattr(_testcapi, "set_nomemory"):
        pytest.skip("_testcapi.set_nomemory unavailable")

    def capture(d):
        d.snapshot()

    def update(d):
        d[0] = None

    def insert(d):
        d[300] = None

    def delete(d):
        del d[0]

    for operation in (capture, update, insert, delete):
        failures = 0
        for start in range(20):
            d = AtomicDict({i: i for i in range(256)})
            # Track both the page containing key 0 and the insertion page.
            d[0] = d[255] = Payload()
            ref = weakref.ref(d[0])
            s = d.snapshot()
            _testcapi.set_nomemory(start, start + 1)
            try:
                operation(d)
            except MemoryError:
                failures += 1
            finally:
                _testcapi.remove_mem_hooks()
            assert s[0] is s[255] is ref()
            d[0] = d[255] = 42
            del s
            gc_collect_until_stable()
            assert ref() is None
            assert d.snapshot()[0] == 42
        assert failures > 0, operation.__name__


@pytest.mark.parametrize("key", [(), ("one",), ("one", "two")])
def test_snapshot_keyerror_preserves_tuple_key(key):
    s = AtomicDict().snapshot()
    with pytest.raises(KeyError) as error:
        _ = s[key]
    assert error.value.args == (key,)
