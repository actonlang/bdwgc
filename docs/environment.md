# The environment variables affecting the collector operation

The garbage collector looks at a number of environment variables which are,
then, used to affect its operation.

`GC_INITIAL_HEAP_SIZE=<bytes>` - Sets initial heap size, in bytes.  May speed
up process start-up.  Optionally, may be specified with a multiplier ("k", "M"
or "G") suffix.

`GC_MAXIMUM_HEAP_SIZE=<bytes>` - Sets maximum heap size, in bytes.
Optionally, may be specified with a multiplier suffix.

`GC_LOOP_ON_ABORT` - Causes the collector abort routine to enter a tight loop.
This may make it easier to debug, such a process, especially for
multi-threaded platforms that do not produce usable core files, or if a core
file would be too large.  On some platforms, this also causes `SIGSEGV` to be
caught and result in an infinite loop in a handler, allowing similar debugging
techniques.

`GC_PROMPT_DISABLED` - The client code is running in the non-interactive mode.
If set, any non-interactive action (like showing a GUI dialog box on error)
will be avoided in the collector.  The variable is set explicitly by the
collector build scripts prior to the tests execution.

`GC_PRINT_STATS` - Turns on the collector logging.  Has no effect if the
collector is built with `SMALL_CONFIG` macro defined.

`GC_LOG_FILE` - Specifies the name of the collector log file.  Otherwise, by
default, logging is performed to `stderr`.  Has no effect if the collector is
built with `SMALL_CONFIG` macro defined.

`GC_ONLY_LOG_TO_FILE` - Turns off redirection of `GC_stdout` and `GC_stderr`
to the log file specified by `GC_LOG_FILE` environment variable.  Has no
effect unless the latter is set; has no effect if the collector is built with
`SMALL_CONFIG` macro defined.

`GC_PRINT_VERBOSE_STATS` - Turns on even more logging.  Has no effect if the
collector is built with `SMALL_CONFIG` macro defined.

`GC_DUMP_REGULARLY` - Instructs the collector to generate a debugging dump (by
`GC_dump_named`) at the collector initialization and during every collection.
Very verbose.  Useful if you have a bug to report, but please include only the
last complete dump.

`GC_COLLECT_AT_MALLOC=<n>` - Overrides the default value specified by
`GC_COLLECT_AT_MALLOC` macro.  Has no effect unless the collector is built
with the latter macro defined.

`GC_BACKTRACES=<n>` - Instructs the collector to generate `n` random
back-traces (for heap profiling) after each collection.  This will not
generate useful output unless most objects in the heap were allocated through
the debug allocators.  This is intended to be only a statistical sample;
individual traces may be erroneous due to concurrent heap mutation.  Has no
effect unless the collector is built with `KEEP_BACK_PTRS` macro defined.

`GC_PRINT_ADDRESS_MAP` (Linux only) - Instructs the collector to dump
`/proc/self/maps` (i.e. various address maps for the process) to `stderr` on
every collection.  Useful for mapping root addresses to source for deciphering
leak reports.

`GC_NPROCS=<n>` - Explicitly sets the number of processor cores that the
collector should expect to use.  Unless the number of marker threads is set
otherwise (e.g. by `GC_MARKERS`), it is based on this number, with no
efficiency cores left out (see [scale.md](scale.md)).  Note that setting this
to "1", when multiple CPU cores are available, will preserve correctness, but
may lead to really horrible performance, since the allocator lock
implementation will immediately yield without first spinning.  Has no effect
for a single-threaded collector build, or for one with Win32 threads.

`GC_MARKERS=<n>` - Sets the number of marker threads.  This is normally set to
the number of processor cores, leaving out some or all of the efficiency cores
(see [scale.md](scale.md)).  It is safer to adjust `GC_MARKERS` one than
`GC_NPROCS`, since the former environment variable has no impact on the
allocator lock implementation.  Has no effect unless the collector is built
with `PARALLEL_MARK` macro defined.

`GC_BYTES_PER_MARKER=<bytes>` - Sets the bytes to scan per marker of a mark
phase: a mark phase is marked by one marker per that many bytes it is
estimated to scan (rounded up), at least by the collecting thread and at most
by all the marker threads.  The estimate is the size of the pointer-containing
objects found live by the previous collection plus the bytes allocated since
then plus the size of the static data roots and the thread stacks (see
`GC_set_bytes_per_marker()`).  The value also sets the number of the threads
which walk the thread-local free lists of a collection: one per that many bytes
of the estimated size of the free lists (rounded down), at least the
collecting thread, at most all the marker threads, and at most one per free
list.  Optionally, may be specified with a multiplier suffix.  The special
value "0" lets every parallel mark phase use all the marker threads, and every
walk of the thread-local free lists use all of them up to one per free list.
Malformed values (including negative ones) are ignored (with
a warning).  Has no effect unless the collector is built with parallel marking
support.

`GC_LARGE_ALLOC_WARN_INTERVAL=<n>` - Instructs the collector to print every
n-th warning about very large block allocations, starting with the n-th one.
Small values of `n` are generally benign, in that a bounded number of such
warnings generally indicate at most a bounded leak.  For best results it
should be set at 1 during testing.  Default is 5.  Very large numbers
effectively disable the warning.

`GC_IGNORE_GCJ_INFO` - Forces the collector to ignore the type descriptors
implicitly supplied by `GC_gcj_malloc()` and friends.  This is useful for
debugging descriptor-generation problems, and possibly for temporarily working
around such ones.  It forces a fully conservative scan of all heap objects
except those known to be pointer-free, and may thus have other adverse
effects.

`GC_PRINT_BACK_HEIGHT` - Turns on printing of maximum length of chain through
unreachable objects ending in a reachable one.  If this number remains
bounded, then the program is "GC robust".  This ensures that a fixed number
of misidentified pointers can only result in a bounded space leak.  This
currently only works if debugging allocation is used throughout.  It increases
the collector space and time requirements appreciably.  This feature is still
somewhat experimental, and requires that the collector has been built with
`MAKE_BACK_GRAPH` macro defined.

`GC_RETRY_SIGNALS` (pthreads only) - Tries to compensate for lost thread
suspend and restart signals.  On by default for Tru64 UNIX or if the library
is sanitized, off otherwise.  Since we have previously seen similar issues on
some other operating systems, it was turned into a runtime flag to enable
last-minute workarounds.  "0" value means "do not retry signals".

`GC_USE_GETWRITEWATCH=<n>` (Win32 and Linux only) - Explicitly specifies which
strategy of keeping track of dirtied pages should be used.  If `n` is "0",
then fall back to protecting pages and catching memory faults strategy), else
the collector tries to use GetWriteWatch-based strategy (`GWW_VDB`) or Linux
`userfaultfd` strategy (`UFFDWP_VDB`), or soft-dirty bits strategy
(`SOFT_VDB`) first if available.  Has no effect unless the collector is built
with `MPROTECT_VDB` macro is defined, and either `GWW_VDB` or `SOFT_VDB`, or
`UFFDWP_VDB` macro is defined.

`GC_DISABLE_INCREMENTAL` - Ignores runtime requests to enable the incremental
garbage collection mode.  Useful for debugging.

## Ones for program-settable runtime flags

The following ones turn on runtime flags that are also program settable.
Checked only during the collector initialization.  We expect that they will
usually be set through other means, but this may help with debugging and
testing.

`GC_ENABLE_INCREMENTAL` - Turns on incremental collection at startup.  Note
that, depending on platform and collector configuration, this may involve
write-protecting pieces of the heap to track modifications.  These pieces may
include pointer-free objects or not.  This is intended to be transparent, but
in case of the `mprotect`-based implementation it may cause unintended system
call failures (thus, use it with caution).

`GC_PAUSE_TIME_TARGET` - Sets the desired garbage collector pause time in
milliseconds (ms).  Has no effect unless the incremental collection is
enabled.  If a collection requires appreciably more time than this, the client
will be restarted, and the collector will need to do additional work to
compensate.  The special value "999999" indicates that pause time is
unlimited, and the incremental collector will behave completely like a simple
generational collector.  With any other value, the parallel marker marks
a collection in world-stopped slices that end at the deadline set by the time
limit: the markers stop then, returning their mark stacks to the global one,
and the next slice continues from there.  Between the world-stopped marks that
start and complete the marking, the slices are steps, each run when the
allocation since the previous slice reaches a share of the allocation between
collections (that divided by twice the slices of the previous collection, by
8 at least), or when nothing has been allocated since the previous attempt,
e.g. before the heap grows.  The manual VDB mode never marks with the world
running: it runs the steps on one thread if the parallel marker is not used,
and in builds without the parallel marker, every world-stopped mark of that
mode runs to completion.  If the parallel marker is supported, the value may
have a fraction of a millisecond, e.g. "0.05" for 50 microseconds.  A step, or
a final mark that is due, also waits until the world has run for as long as the
previous slice stopped it (as long as this value if that slice measured less
than a microsecond, as a slice between two ticks of the clock does where it
counts milliseconds), unless a caller holds the allocator lock until the marking
completes (e.g. `GC_gcollect`).  If the memory limit is known (see
`GC_MEMORY_LIMIT`) and the heap ceiling is not 0, the steps are also paced so
that the marking completes before the bytes in use reach the heap cap: the data
live after the latest full collection plus the allocation volume of the heap
sizing (see `GC_HEAP_CEILING_PERCENT`), with half of the distance to the
ceiling, but at least 10% of that data, as the volume if there is no allocation
budget.  A step is also due once the client has allocated the headroom beyond
what the rest of the marking needs, divided by the steps left.  Nearer to the
cap, the steps wait less, and their time limit rises up to 4 times this value.
Once the world would have to be stopped for 90% of the time, the rest of the
marking (at most a step and the final mark, each stopping the world) and the
finish of the collection, except for the unmapping, run without a limit in one
hold of the allocator lock.  A minor collection after which the bytes in use
exceed the heap cap is followed by a full one.  The final world-stopped mark of
a collection, which completes its marking, keeps a time limit.  With the heap
cap, in builds with the parallel marker, that is the one of a step, or 1.25
times what the final mark of the previous collection took if that is more,
doubled with each final mark of the collection abandoned, but at most 4 times
this value (the bound), where the stop function of the client does not stop it.
With the steps, a final mark abandoned at the bound is tried again at it after
more steps, until 4 final marks of the collection were abandoned there.  After
that, without the steps (with one marker, outside the manual VDB mode), while a
caller holds the allocator lock until the marking completes (e.g. in
`GC_gcollect`), and once nothing was allocated since the latest final mark
abandoned at the bound (e.g. in a loop of `GC_collect_a_little` calls), a final
mark that needs more than the bound runs without a limit.  Without the heap cap,
or in builds without the parallel marker, the final mark keeps this value until
3 final marks of the collection were abandoned, and the next one runs without a
limit.

`GC_GEN_FULL_LIVE_PCT` - In the incremental mode, makes the next collection
a full one when, after a minor collection, the bytes in use exceed the ones
after the latest full collection by more than this percentage (a minor
collection keeps the dead old objects marked).  The default is 50.  A negative
value disables this.

`GC_WBAR_VERIFY` - In the manual VDB mode, checks at every read of the dirty
bits that follows a complete mark (the first world-stopped mark of a minor
collection and the final ones of a collection marked in slices) that no marked
object in a block the collection does not rescan points to an unmarked object,
i.e. that the client's write barrier recorded every pointer store.  A store
found unrecorded makes the next collection a full one, which confirms the
report if it finds the object holding the pointer reachable and its target was
not on a free list when the report was found: the report is then logged as
a `WBVERIFY` line, and the process exits with status 70.  Otherwise
the report is logged as stale.  At exit, a full collection checks the reports
still waiting.  Costs a scan of the clean marked pointer data at every check.
Every collection then also sweeps every block with unmarked objects at once, so
that a dead object marked again by a stale reference holds no pointer to
check.

`GC_FULL_FREQUENCY` - Sets the desired number of partial collections between
full collections; 0 makes every collection a full one.  Matters only if
`GC_incremental` is set.  Has no effect if the collector is built with
`SMALL_CONFIG` macro defined.

`GC_FREE_SPACE_DIVISOR` - Sets `GC_free_space_divisor` to the indicated value.
Setting it to larger values decreases space consumption and increases the
garbage collection frequency.

`GC_HEAP_GROWTH_DIVISOR` - Allows an automatic heap expansion to be as large
as the heap size divided by the indicated value (if that is bigger than the
default maximum heap increment).  Setting it to a smaller value reduces the
number of collections while a large heap grows, at the expense of space.
The special value "0" keeps the maximum heap increment fixed.  See also
`GC_set_heap_growth_divisor()`.

`GC_ALLOC_BUDGET_PERCENT=<value>` - Makes the allocation volume between
collections the indicated percentage of the size of the live data and roots
(see `GC_set_alloc_budget_percent()`) instead of depending on
`GC_FREE_SPACE_DIVISOR`.  E.g. "100" lets the heap grow to about twice the
size of the live data.  "0" selects the default policy.

`GC_MEMORY_LIMIT=<bytes>` - Sets the memory limit of the process (see
`GC_set_memory_limit()`).  The limit is the smallest of this value, the size
of the physical memory and, on Linux, the cgroup memory limit (`memory.max` or
`memory.limit_in_bytes`, not `memory.high`), so the value can only lower it.
Optionally, may be specified with a multiplier suffix.  "0" clears the value
set by the macro of the same name.  Malformed values are ignored (with
a warning).

`GC_HEAP_CEILING_PERCENT=<value>` - Sets the heap ceiling as a percentage of
the memory limit (see `GC_set_heap_ceiling_percent()`).  If the allocation
budget percentage is nonzero, the heap grows to the size of the live data plus
the allocation volume, which is at most half of the distance from the live
data to the ceiling (but at least 10% of the live data).  "0" turns this off.
The default is 75.

`GC_MIN_BYTES_ALLOCD=<bytes>` - Sets the minimum number of bytes allocated
between collections (see `GC_set_min_bytes_allocd()`).  This bounds the
collection frequency of programs with a small live heap at the expense of
space.  Optionally, may be specified with a multiplier suffix.  Zero and
malformed values are ignored (with a warning).

`GC_REALLOC_NO_FREE` - Turns "no free on realloc" mode on (overrides the
default value): `GC_realloc` leaves a small collectable object to the
collector instead of freeing it after moving its contents to a new object
(see `GC_set_realloc_no_free()`).  The special value "0" turns the mode off.

`GC_NO_THREAD_LOCAL_WARMUP` - Turns "no thread-local warm-up" mode on
(overrides the default value): a thread uses its thread-local free list of
each small object size starting from its first allocation of that size,
instead of allocating about a heap block worth of such objects from the global
free lists (acquiring the allocator lock for each) first (see
`GC_set_no_thread_local_warmup()`).  The special value "0" turns the mode off.
Has no effect unless thread-local allocation is supported.

`GC_TL_REFILL_MAX` - Sets the maximum number of heap blocks taken by a single
refill of a thread-local free list (see `GC_set_tl_refill_max()`).  Values
bigger than one reduce the allocator lock contention in multi-threaded
applications at the cost of more memory retained by thread-local free lists.

`GC_UNMAP_THRESHOLD` - Sets the desired threshold of memory blocks unmapping: a
free block is unmapped after a collection once this many full collections (16 at
most) have completed since it was freed, and at least this many collections in
all.  When every collection is full, this is the number of collections for which
a block must stay free before it is unmapped.  The unmapping keeps mapped as
much memory as was in use in heap blocks at the end of the marking of any
collection since the full collection before the oldest one of those counted.
Values above 65535 act as 65535.  The special value "0" completely disables
unmapping.

`GC_FORCE_UNMAP_ON_GCOLLECT` - Turns "unmap as much as possible on explicit GC"
mode on (overrides the default value).  Has no effect on implicitly-initiated
garbage collections.  Has no effect if memory unmapping is disabled (or not
compiled in).  Without the incremental mode, it has no effect if the unmapping
threshold is 1 either.

`GC_FIND_LEAK` - Turns on GC_find_leak and thus leak detection.  Forces a
collection at program termination to detect leaks that would otherwise occur
after the last collection.  Has no effect if the collector is built with
`NO_FIND_LEAK` macro defined.

`GC_FINDLEAK_DELAY_FREE` - Turns on deferred freeing of objects in the
find-leak mode (see the corresponding macro description for more information).
Has no effect if the collector is built with `NO_FIND_LEAK` macro defined.

`GC_ABORT_ON_LEAK` - Causes the application to be terminated once leaked or
smashed objects are found.

`GC_ALL_INTERIOR_POINTERS` - Turns on interior pointer recognition.

`GC_DONT_GC` - Turns off garbage collection.  Use cautiously.

`GC_USE_ENTIRE_HEAP` - Overrides the default behavior whether the
non-incremental collector to use the entire heap before collecting.  See the
description of the similar macro in [macros.md](macros.md).

`GC_TRACE=<addr>` - Causes the debugger to log information about the tracing
of address ranges containing `addr`.  Intended for collector debugging.
Typically `addr` is the address that contains a pointer to an object that
mysteriously failed to get marked.  Value of `addr` must be specified as
a hexadecimal integer.  Has no effect unless the collector is built with
`ENABLE_TRACE` macro defined.
