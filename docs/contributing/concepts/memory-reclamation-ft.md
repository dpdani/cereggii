# Memory reclamation in Free Threading

In Python (almost) everything is an object. When an object is no longer
necessary, its associated memory needs to be freed, and possibly reused for
another object. In C terms, a `PyObject *` pointer must not be used after the
pointed to object gets freed: that is known as a use-after-free bug. In a
multithreaded context, this problem gains additional complexities, when freeing
itself may happen concurrently with regular accesses. Free Threading Python
makes certain design choices to correctly handle memory reclamation, which are
used internally by cereggii as well and are thus important to grasp when making
certain contributions. Also see [PEP 703](https://peps.python.org/pep-0703/).

## Reference counting

To reclaim object memory, CPython uses reference counting: when the number of
incoming references to an object is zero, i.e. the object is no longer
reachable from any other object, it is safe to reclaim its memory. An object
whose reference count is zero can no longer be of any use to a Python program.
Objects involved in reference cycles never get to have a reference count of
zero. That is, it may be that an object X refers to another object Y, which in
turn refers to X; e.g. as in the case of `X = []; Y = [X]; X.append(Y)`. When a
cycle of objects is no longer reachable from any other object, it likewise
needs to be reclaimed: such circumstances are handled by a cyclic Garbage
Collector (GC). Because the FT cyclic GC is a stop-the-world collector (that
is, no thread is allowed to run while the GC runs), there is no concurrency
safety problem when reclaiming the memory of object cycles.

To see why this approach to reclaiming memory can have problems in a
multithreaded environment, consider this code that implements
`list.__getitem__` on a with-GIL version of CPython:

```c
PyObject *item = a->ob_item[i];
Py_INCREF(item);
return item;
```

When another thread can replace `a->ob_item[i]`, calling `Py_INCREF` is unsafe
because `item` may be deallocated before that operation even begins.
More on this example [later](#an-application-to-lockless-accesses-to-list-objects).

## Biased reference counting

In FT builds, objects are created local to a thread, which is identified as
their owner and stored in the object header as `ob_tid`. The owner thread will
then proceed to use unsynchronized reads and writes to keep track of the
object's reference count, using `ob_ref_local`. If other threads were to use
the same memory location to keep track of their references to the same object,
the conflicting accesses would cause undefined behaviour (indeterminate value
of the reference count). For this reason, threads that need to modify an
object's reference count and are not its owner, use the `ob_ref_shared` counter
instead. To do so in a safe manner, they use atomic
[read-modify-write](https://en.wikipedia.org/wiki/Read%E2%80%93modify%E2%80%93write)
operations, which are significantly more expensive than unsynchronized
accesses. Assuming that most objects are only ever accessed by one thread,
their owner, the overhead of thread-safe reference counting is kept low. This
is known as biased reference counting (BRC).

```c title="The FT object header (simplified)."
struct _object {
    uintptr_t ob_tid;
    uint16_t ob_flags;
    PyMutex ob_mutex;           // per-object lock
    uint8_t ob_gc_bits;         // gc-related state
    uint32_t ob_ref_local;      // local reference count
    Py_ssize_t ob_ref_shared;   // shared (atomic) reference count
    PyTypeObject *ob_type;
};
```

Splitting the reference counts comes with its own issues. When the owner thread
sees a count of zero in `ob_ref_local`, it has to additionally check that
`ob_ref_shared` is zero before freeing the object. If that is the case then it
is safe to proceed with freeing; this is in fact the common case: recall that
most objects are only ever accessed by one thread. The case in which a positive
shared count becomes zero is more involved. (Note that it's also possible for
this count to become negative; deallocation should happen when the sum of the
counts is zero.) At this point, the non-owning thread that has decremented
`ob_ref_shared` to zero (or less) cannot simply read `ob_ref_local` to
determine whether the object should be freed, because that may potentially
conflict with the owner thread. It must be the owner thread then that
reconciles the two counts.

To do this, the non-owner thread enqueues the object in question on a queue,
and signals to the owner that there are objects to process on its queue. The
object is said to be in the "queued" state. Eventually, the owner thread
consumes the object from its queue and reconciles the reference counts: if the
total count is zero, the object is deallocated, otherwise the object is
transitioned to the "merged" state. (It may be that the owner thread has
already exited, in this case the enqueuer reconciles the counts, which is safe
because there can be no conflicts with the owner.) Objects in the merged state
don't have an owner and reference count operations always use the synchronized
`ob_ref_shared` field. When that count reaches zero, the object is deallocated
by whichever thread performed the last decrement. That such thread is unique is
guaranteed by the atomicity of the RMW operations involved in updating the
count.

## Quiescent State-Based Reclamation (QSBR)

In the above section we have ignored one important problem when mentioning that
threads may manipulate an object's reference count: that those operations may
run concurrently with the object's deallocation. Should a free be followed by a
reference count operation, that operation in itself is a use-after-free. There
is a necessity, thus, to delay the reclamation of the memory associated with
such objects, up to the point where no thread may be manipulating their
reference counts. This technique of delaying a free operation is known as
quiescent state-based reclamation (QSBR). Formally, a thread reports a
quiescent state when it has finished any earlier operation that could still use
the soon-to-be-deallocated storage.

Let us then consider an object whose reference count is zero and that needs to
be deallocated. It is safe to do so when no thread may be trying to manipulate
its reference count; or in other words, when all threads that may be trying to
manipulate the count have had a chance to observe a value of zero. (Threads
that may not be trying to manipulate the reference count of one particular
object are not relevant for safely reclaiming the memory of that object.
Nonetheless, they are indistinguishable from threads that may be, and so they
must also reach a quiescent state before the object can be safely deallocated.)
When a thread observes a count of zero, it must cease to attempt to use that
object, and retry whichever operation it was attempting that necessitated it.
This is done with a [try-incref](#try-incref) operation. Since the reference
count dropped to zero, the previous count had to be exactly one (although this
may not be immediately obvious due to biased reference counting). Thus, the
deallocating thread has removed the last reference to the object from another
(container) object, so retrying in general makes sense because it means
re-reading the container object. (E.g. when getting an item from a list, if the
object is observed to have a reference count of zero, it must mean that it is
no longer part of the list, or else the reference count couldn't have been
zero. Thus, try to read the list item again from the list, since it is known to
have concurrently changed.)

=== "Before"

    ```mermaid
    flowchart LR
        subgraph container
            reference[reference = A]
        end
        subgraph objects [ ]
            direction TB
            style objects visibility: hidden
        subgraph B [Object B]
            direction LR
            B_ref_local[ref_count_local]
            B_ref_shared[ref_count_shared]
        end
        subgraph A [Object A]
            direction LR
            A_ref_local[ref_count_local = 0]
            A_ref_shared[ref_count_shared = 1]
        end
    end
    reference --> A
    reference ~~~ B
    ```

=== "During"

    ```mermaid
    flowchart LR
        subgraph container
            reference[reference = B]
        end
        subgraph objects [ ]
            direction TB
            style objects visibility: hidden
            subgraph B [Object B]
                direction LR
                B_ref_local[ref_count_local]
                B_ref_shared[ref_count_shared]
            end
            subgraph A [Object A]
                direction LR
                A_ref_local[ref_count_local = 0]
                A_ref_shared[ref_count_shared = 1]
            end
        end
        reference ~~~ A
        reference --> B
    ```

=== "After"

    ```mermaid
    flowchart LR
        subgraph container
            reference[reference = B]
        end
        subgraph objects [ ]
            direction TB
            style objects visibility: hidden
            subgraph B [Object B]
                direction LR
                B_ref_local[ref_count_local]
                B_ref_shared[ref_count_shared]
            end
            subgraph A [Object A]
                direction LR
                A_ref_local[ref_count_local = 0]
                A_ref_shared[ref_count_shared = 0]
            end
        end
        reference ~~~ A
        reference --> B
    ```

If the deallocating thread had some knowledge about the states of the other
threads, it could deallocate. Because the threads in question are trying to
manipulate reference counts, their associated thread state must be attached.
Eventually, every attached thread either detaches itself, or runs some Python
code. Between any two bytecode instructions, the interpreter doesn't manipulate
the reference counts of objects. We can use this property to establish a point
in which all threads have had the chance to see the reference count of the
deallocated object drop to zero. That is, after the last reference removal and
after each attached thread has finished executing at least one bytecode
instruction, it is safe to proceed with the deallocation. (Since detached
threads can't manipulate reference counts at all, they can be safely ignored
for these purposes.) This delay is sufficient to avoid use-after-free bugs:
when the reference count of an object drops to zero, all threads that are
concurrently executing bytecodes, and can thus observe the drop, have a chance
to observe it. Hence, the state between the execution of two bytecode
instructions is quiescent with regard to reference counting.

Say then that all threads kept a count of how many bytecode instructions they
have executed, and that after removing the last reference to an object, the
deallocating thread records the instruction counts of all other attached
threads. It then stores the deallocating object onto a local queue, along with
the observed instruction counts. After executing another bytecode instruction,
it goes back to the queue and checks the instruction counts of the other
threads. If they're all greater than the stored ones, it deallocates the
object, and proceeds checking the next one in FIFO order.

### Optimizations (i.e. the actual implementation)

The above scheme would work, but it would also be very expensive:

- there are bookkeeping operations to do between every two bytecodes,
- we need to keep track of a potentially large number of counts (as the number
  of threads increases), and
- we need to perform queue operations at every object deallocation.

Instead of keeping count of all instructions, very simply, CPython checks the
QSBR state after several instructions have executed. Currently, at the eval
breaker, which is a pretty natural spot in the current implementation of the
interpreter to place calls that need to execute between bytecodes. Note however
that an attached thread that is executing native code can delay deallocations
until it returns control to the eval loop.

To avoid keeping the counts of every thread in the QSBR queue, it would be best
to keep a single global counter instead. FT's approach follows FreeBSD's Global
Unbounded Sequences design for this: keep two global counters, and a per-thread
counter. When freeing an object, advance the *global write sequence number* and
enqueue the object plus the updated sequence number in the QSBR queue, and call
that number the object's deallocation *goal*. (Thus storing a single number,
not as many numbers as there are threads.) Whenever a thread reaches a
quiescent state (runs the eval breaker), it copies the global write sequence
number into its own *per-thread read sequence number*. Before a thread
processes its own QSBR queue, it reads the read sequence number of each thread
and updates the *global read sequence number*, so that it is the minimum of the
per-thread ones. A deallocation goal is reached when it is less than the global
read sequence number, at which point the object in the queue can be safely
deallocated. [Further reading and references in CPython's internal
documentation.](https://github.com/python/cpython/blob/main/InternalDocs/qsbr.md)

Finally, enqueueing every deallocated object into the QSBR queue would add
significant overhead to deallocation in general. Furthermore, note how objects
in CPython are not actually managed individually, so that reclaiming the memory
of an individual object would in general not be possible to do. Let's take a
step back first and look at how objects are allocated.

CPython's memory is managed through a custom allocator. The memory that backs
Python objects is not requested to the OS every time an object is allocated,
because that would be woefully inefficient, given the frequency at which Python
objects need to be allocated and deallocated. So CPython uses an object
allocator (obmalloc on the with-GIL build; mimalloc on the FT build) to
amortize the cost of allocation: instead of asking the OS for, say, 50 bytes of
memory for one particular object, the object allocator asks for a few KBs to the
OS and services allocation requests from that same allocation. One unit of
memory requested from the OS is called a page. For performance reasons, objects
are segregated by their size class: one page only contains objects of the same
size.

So it's not a single object's allocation that needs to be deferred, but rather
that of its containing page. This is good news because it means that the size
of the QSBR queues is not $O(\text{objects})$, but is $O(\text{pages})$: a
significant improvement of constant factors. (This also means that the
reclamation of a single page of strictly thread-local objects needs to be
deferred anyway because there's in principle a possibility that it contained a
shared object. But because there's no way to tell whether an object is going to
be shared, and no way to move it to a different page after allocation, all
pages containing objects need to be subject to this deferral.)

Basing QSBR on allocator pages adds a few issues that wouldn't arise when
deferring single objects, because:

- empty pages may be reused by the memory allocator, and
- empty slots (freed objects) in a page may be reused individually.

Note that re-using the slots or the pages is safe in the sense that it does not
incur in use-after-free bugs, but it may still lead to other, more subtle,
undefined behaviours. First, recall how objects are segregated by their size:
if a page for objects of size X is reused for a different size Y, then the
objects in that page shift around, and most importantly, their reference counts
shift with them. While concurrent reference counting operations may be ongoing
a page must not change its size class, or else the reference count operations
may overwrite fields which are not reference counts. An additional reason to
subject pages to QSBR. Second, when an individual slot in a page is reused, the
contained object has changed, and it is logically unrelated to the previously
contained object. Thus, when following an object pointer P from an object
container C, and after incrementing its reference count, it may be that the
object whose reference count was incremented is no longer referenced by the
container. Checking that the reference in C is still equal to P after
incrementing the reference count is sufficient to solve this issue. (More on
this in the following
[section](#an-application-to-lockless-accesses-to-list-objects).)

## Try-Incref

Objects may be deallocated only when they are either in the merged state, or in
the "default" state, which is the state objects are created in. There is also
an additional state called "maybe weakrefs". This is used for objects that may
be accessed during a lockless operation, or through a weak reference. (More on
this in the following section.) Objects in this state may not be deallocated
and instead must transition to the queued and merged states. To see why this
may be necessary, consider an object X that is in the default state, and this
race between its owner thread O and another thread T that wants to increment
its reference count:

1. T reads the pointer to X from some memory location L;
2. O removes the reference to X from that same location L;
3. O decrements the reference count of X:
    1. O finds `ob_ref_local == 1` and decrements it to 0;
    2. O finds `ob_ref_shared == 0`;
4. T increments `ob_ref_shared` to 1 and believes to have acquired a strong
   reference to X; and
5. O deallocates X.

Two threads disagreeing on the liveness of an object is an undesirable outcome,
even if the memory associated with its reference count was kept alive through
QSBR. The problematic part was at the start: when T and O were operating on the
same memory location without any locking. That doesn't work when the objects
involved are in the default state, because deallocation may happen too soon.
(If there was mutual exclusivity when accessing L, either T successfully
acquires a reference to X before O can remove the reference, or O replaces the
reference to X with some other reference, possibly `NULL`, before T can read
the reference to X.)

To solve this problem, it is possible for T to back out if it sees that X
is in the default state, by calling a Try-Incref routine. If X is in any
other state it is safe to proceed, since the quick deallocation path cannot be
used by the owner, and thus there's no possibility of having two threads
disagreeing on the liveness of the object. It is also safe to perform the
concurrent incref when X is in the default state, and it already has shared
references. That is because the quick deallocation path, likewise, cannot be
taken by the owner. (Transitioning an object to the maybe-weakrefs state can be
thought as effectively enabling the use of Try-Incref.) Try-Incref is also used
to solve the issue of performing reference count increments when a concurrent
decrement has dropped the reference count to zero, hence backing-out from the
increment.

It works more or less like this:

1. if the object is immortal, return 1 (nothing to do);
2. if the object is owned by the current thread, increment the local reference
   count and return 1 (there can be no concurrent deallocation here);
3. otherwise (the object is mortal and not owned by the current thread), in a loop:
    1. if the object is in the default state and has no shared references,
       return 0;
    2. if the reference counts are merged and 0, return 0; or else
    3. try to concurrently increase it, on success return 1;
    4. under contention, iterate the loop again.

About point (3.1) note how an object in the default state that happens to
already have `ob_ref_shared` > 0, cannot likewise enjoy the fast deallocation
path, and therefore try-incref can proceed. Likewise, an object in the
maybe-weakrefs state which has 0 shared references cannot be deallocated and
thus the shared reference count can be incremented before the two counts are
merged.

### Possible object states

Just to recap, these are the possible FT object states:

0. default (all objects are created in this state; deallocations take the
   fast-path);
1. maybe weakrefs (deallocation not allowed; from this state onwards it is
   possible to handle these objects during lockless accesses to container
   objects);
2. queued (the object is sent to the owner's BRC queue for merging the reference
   counts); and
3. merged (the object has no owner, and it can be deallocated again; the thread
   that handles the deallocation is chosen as the one that observes a reference
   count of zero after an atomic update).

## An application to lockless accesses to list objects

Let us now apply the above notions in evaluating the safety of the lockless
reading of an item in a Python list. [PEP
703](https://peps.python.org/pep-0703/#optimistically-avoiding-locking) lists
the following code for the with-GIL version of this operation:

```c
Py_INCREF(a->ob_item[i]);
return a->ob_item[i];
```

The protections given by the GIL make it so that this code is safe in a
multithreading environment, because:

1. the object pointed to by `a->ob_item[i]` cannot be concurrently deallocated,
   thus the call to `Py_INCREF` cannot exhibit a use-after-free bug, and
2. the location `&a->ob_item[i]` cannot be concurrently modified, thus the
   object whose reference count was incremented is the same object that gets
   returned. (After the incref, use-after-free bugs don't occur, by the logic of
   reference counting.)

The version of the above proposed by PEP 703 follows. (The current
implementation in
[`list_get_item_ref`](https://github.com/python/cpython/blob/f77c71ed4b7b73f974203e8d61e5e87a937aa661/Objects/listobject.c#L376)
differs from this, but this is easier to follow, and is roughly equivalent.)

```c
PyObject **ob_item = atomic_load(&a->ob_item);
PyObject *item = atomic_load(&ob_item[i]);
if (!item || !_Py_TRY_INCREF(item)) goto retry;
if (item != atomic_load(&ob_item[i])) {
    Py_DECREF(item);
    goto retry;
}
if (ob_item != atomic_load(&a->ob_item)) {
    Py_DECREF(item);
    goto retry;
}
return item;
```

The `retry` path acquires the per-object lock of the list, and essentially runs
the with-GIL variant under that lock. (There can be other approaches to
handling retries here.)

First, the `ob_item` array is read with an atomic load, because this operation
can run concurrently with list resizes. (A Python list is backed by a C array,
and it can contain an unbounded amount of items, except by memory of course.
Thus, a list starts small and its backing array is doubled in size every time
an object would be added but the list is full.) Then, the item is read from the
array with another atomic load, because this operation can run concurrently
with `__setitem__`.

The `!item` check is equivalent to checking whether `item == NULL`. This check
is necessary because it may be that an item at a valid index was removed, and
thus it is possible to read `NULL`. Bounds checks are omitted from this version
of `__getitem__` for brevity. Note however that the bounds may change
concurrently, and thus it is still possible that `item == NULL`, even after
checking them.

The `_PY_TRY_INCREF` function implements the [Try-Incref routine](#try-incref):
"a reference to this object cannot be acquired, stop trying to increment it." So
when it returns 0, we know that item was concurrently deallocated, or that it
is in a state where incrementing the reference cannot be done safely. In either
case, retry under the protection of the object lock.

The following checks may be found to be peculiar. The first one asks whether
the item changed since the incref was performed. Surely that may be the case
because this is a lock-free access, and thus `__setitem__` calls from other
threads may change the item. This shouldn't be a problem though because while
an update may be performed after the item was read, surely that item was in the
list before it occurred (indeed, that's what was read). So it is one of the
possible objects that may be returned during the concurrent execution of a
`__getitem__` call and a `__setitem__` call. Either the return value is the
object contained in the list prior to `__setitem__`, or it is the one after
that. In general, it is impossible to guarantee which one it will be, but
that's fine for the semantics of the list: it is the user program that should
decide whether this race is acceptable. Why then read the slot again, if
either would be a valid result? Because it may be the case that `__getitem__`
returns a third item, without this check. Possibly, even an object that was
never in the list.

To understand why, suppose the check wasn't there, and consider this execution:

1. thread A calls `L.__getitem__(i)`;
2. thread B calls `L.__setitem__(i, X)`;
3. thread A runs and loads Y from `ob_item[i]` (hence, before B updates it);
4. thread B runs and completes its call, replacing Y with X in `ob_item[i]`;
5. thread B decrements the reference count of Y, sees a count of 0, and sends Y
   to the BRC queue of thread C;
6. thread C merges the reference counts and deallocates Y;
7. because the slot in the allocator page where Y was stored is now free, thread
   C reuses that slot for another object Z (which has the same memory address as
   Y);
8. (assume that object Z is transitioned away from the default state, so that
   the following try-incref doesn't immediately fail;)
9. thread A runs again (perhaps, it may have been preempted for a while by the
   OS thread scheduler);
10. thread A, having seen the reference to Y, goes to its address and increments
     its reference count, unexpectedly incrementing the reference count of Z; and
11. because of the missing check, thread A returns Z, which is neither the
    object contained in `L[i]` before thread B completed its `__setitem__(i, X)`
    call, i.e. Y, nor is it X, but it is some other, unrelated object.

With the extra `if (item != atomic_load(&ob_item[i]))` check, thread A could
have prevented returning Z. Note how the failing path of this check decrefs
`item`: this is necessary because the previous incref did succeed, but not on
the correct object! Likewise, the next check also fails after a successful
incref, and therefore a decref is necessary before going to `retry`.

There is another problem that should be mentioned, although in practice it
requires no further checks, known in the field of concurrency as the [ABA
problem](https://en.wikipedia.org/wiki/ABA_problem). Consider the case above,
but introduce another thread D which performs `L.__setitem__(i, Y)`, thus
storing the same object as the one already contained in the list. Suppose that
thread B completes before D, but thread A still reads Y as in the execution
above. Then, thread D completes its update and `L[i] == Y` again. Then thread A
runs, observes that Y is still stored in `ob_item[i]` and returns it, even
though there were updates between the read, the try-incref, and the check. This
in fact is not a problem because Y is still a valid object to return. (Still, it
is worth noting how the ABA problem doesn't raise issues here.)

Lastly, the `if (ob_item != atomic_load(&a->ob_item))` check is preventing a
rarer, but still relevant, race, involving concurrent resizes. Consider the same
execution as above, but assume that a resize occurred between A's load,
try-incref, and the previous check, which guards for concurrent `__setitem__`s.
It may be then, that the array which is used for the check is no longer the
array associated with the list, but the one used before a resize. This would
essentially render the previous check meaningless. Additionally checking
whether a resize happened by comparing the current list array with the one used
for the previous check, solves this further issue. (Furthermore, note how the
list array is subject to QSBR even though it isn't an object. This essentially
involves the same mechanisms explained above, but instead of mimalloc pages,
the raw array pointer is put on the QSBR queue.)

## Another application to lockless accesses to AtomicDict

For cereggii contributors, it would be useful to compare these notions with the
accesses to an [AtomicDict][cereggii._cereggii.AtomicDict], which are
almost-always™️ lock-free. Consider this (simplified) section of
`AtomicDict_GetItemOrDefault`:

```c
lookup(meta, key, hash, &result);

// not-found branch here

if (!_Py_TryIncref(result.entry.value))
    goto retry;

if (result.entry.value != atomic_load(&result.entry_p->value)) {
    Py_DECREF(result.entry.value);
    goto retry;
}
```

This is very similar to the lockless access to a list item seen above. Once
`lookup` has found the key, `result.entry.value` contains the value pointer that
was read during the lookup. Before returning, we need to acquire a reference to
it, and then check that `result.entry_p->value` still contains the pointer we
read, similarly to the `if (item != atomic_load(&ob_item[i]))` check in the
list example. If the try-incref succeeds but the check fails, we must decref
the object before retrying. Differently from `list`, `AtomicDict` doesn't fall
back to a locking path when retrying, but instead restarts the whole lookup
operation.

There was one more check in the list example, though. After checking the item,
we also checked that `ob_item` was still the array associated with the list.
Here we read `result.entry_p->value` a second time, but we never check whether
the dictionary was resized in the meantime, which is something that can happen.
What keeps `result.entry_p` valid across a resize?

To see why this works, know that an `AtomicDict` keeps its entries in pages.
The index tells us where to find an entry within those pages. When the
dictionary grows, it builds a larger index, but the entries already present
stay where they are: the new metadata takes a reference to each of the existing
pages. The reader, in turn, holds a reference to the metadata it used for the
lookup through its accessor storage. So even if a resize occurred after
`lookup` returned, `result.entry_p` still points to the same entry. Its value
may well have changed, and that is handled by the check above.

## Conclusions

Some details have been glossed over, and some imprecisions were intentionally
left in. (For instance, queuing an object for BRC actually happens when the
shared count would become negative, rather than zero, list resizing doesn't
double its size, and the `ob_ref_shared` field also encodes flags.) This was
done to aid understanding without adding finer details, which are already
abundant here. Nevertheless, all the important concepts were covered in this
article on how memory in FT Python is reclaimed safely.
