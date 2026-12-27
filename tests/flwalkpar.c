/*
 * Copyright (c) 2026 Acton contributors
 *
 * THIS MATERIAL IS PROVIDED AS IS, WITH ABSOLUTELY NO WARRANTY EXPRESSED
 * OR IMPLIED.  ANY USE IS AT YOUR OWN RISK.
 *
 * Permission is hereby granted to use or copy this program
 * for any purpose, provided the above notices are retained on all copies.
 * Permission to modify the code and to distribute modified code is granted,
 * provided the above notices are retained, and a notice that the code was
 * modified is included with the above copyright notice.
 */

/*
 * Test the walk of the thread-local free lists by several threads (see
 * `GC_walk_collected_fls()`).  With the collections disabled, 8 threads
 * fill free lists of 4 sizes of 3 kinds: the normal one, the pointer-free
 * one, and one made by `GC_new_kind()` (the kind of
 * `GC_malloc_client_kind()` where it is built) with a per-object
 * descriptor in the type that the first word of an object points to, at
 * the second word of the type.  Each free list is filled until a refill
 * takes the most heap blocks that the test lets a refill take (the blocks
 * of 128 KiB, at most 16).  Then the threads wait, and the main thread
 * collects with the bytes per marker (`GC_set_bytes_per_marker()`) of
 * zero, the maximum, half the estimated size of the free lists that the
 * first collection walked, that size, and that size plus one.  The free
 * lists must be walked as the same number of free lists of the same
 * estimated size each time, by the collecting thread and all the markers
 * (up to one thread per free list) at zero, and by one thread per bytes
 * per marker of the estimate (rounded down, one at least) otherwise.  The
 * collections at zero repeat (up to `MAX_JOIN_TRIES` times) until
 * a marker joins a walk, which must happen if more than one processor is
 * online.
 *
 * While the threads still wait, the main thread links a random graph of
 * `GRAPH_NODES` nodes, each of which points to `GRAPH_DEGREE` nodes chosen
 * at random, and collects it with the bytes per marker of zero.  At its
 * peak, the marking of the graph holds at least about 0.4 of the nodes
 * marked but not scanned yet.  Where the global mark stack does not grow
 * during a parallel mark phase (without the mark range stealing), and the
 * global and local mark stacks hold together no more than a quarter of the
 * nodes, the overflow of the mark stack drops entries, and the collection
 * must walk the free lists again.  The world stays stopped during the
 * marking, thus the walk again must find the same number of free lists of
 * the same estimated size as the first walk of the collection, and it must
 * be decided for the collecting thread and all the markers (up to one
 * thread per free list).  Whether the markers join the walk again is not
 * checked.  Elsewhere the overflow is not forced, and this check is
 * skipped.
 *
 * Then the threads allocate objects of the sizes and kinds of their free
 * lists, more than a free list holds, write a tag of the thread, the kind
 * and the size and the index of the object into each, keep them, and check
 * them all after each of `N_ROUNDS` rounds, while the main thread collects
 * with various bytes per marker: an object handed out twice (e.g. taken
 * from a free list after the sweep found it unmarked) shows another tag or
 * index.  The first thread exits after half the rounds, then the main
 * thread forks (where supported): the child process, which has no markers,
 * allocates such objects, collects and checks them, and its collections
 * must walk the free lists without the markers.  After the threads are
 * joined, the main thread collects and checks the objects of every thread,
 * and their kinds.
 *
 * At the end of the marking of every collection, the walks of the free
 * lists that the collector recorded (`GC_fl_walks`) are checked against
 * the rule of the number of the threads which walk: no more than the
 * markers (including the collecting thread), no more than the free lists,
 * and one per bytes per marker of the estimate (rounded down, one at
 * least).  A build with assertions also checks that the objects of the
 * free lists are marked after every collection (`GC_check_tls()`).  The
 * test includes the collector source to read the records of the walks and
 * the refill states.  The checks of the walks are skipped without the
 * parallel marker or the thread-local allocation, and the test is skipped
 * in the leak detection mode and while the collections are disabled.
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#define GC_SINGLE_OBJ_BUILD
#if !defined(__cplusplus) && !defined(GC_VAR_ATTR)
#  define GC_INNER STATIC
#  define GC_EXTERN GC_INNER
#endif
#undef GC_PTHREAD_START_STANDALONE
#undef GC_DLL
#ifndef GC_NOT_DLL
#  define GC_NOT_DLL
#endif
#include "private/gc_priv.h"

#if defined(CPPCHECK) && GC_GNUC_PREREQ(12, 0)
/* See the same in `memlimit.c` file. */
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdangling-pointer"
#endif
#include "../extra/gc.c"
#if defined(CPPCHECK) && GC_GNUC_PREREQ(12, 0)
#  pragma GCC diagnostic pop
#endif

#include "gc/gc_typed.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef GC_PTHREADS
#  include <pthread.h>
#endif
#ifndef _WIN32
#  include <time.h>
#  include <unistd.h>
#  if defined(GC_PTHREADS) && defined(CAN_HANDLE_FORK)
#    include <signal.h>
#    include <sys/types.h>
#    include <sys/wait.h>
#    define FORK_CHILD
#  endif
#endif

#if defined(THREAD_LOCAL_ALLOC) && defined(PARALLEL_MARK)
#  define CHECK_FL_WALKS
#endif

#define CHECK(e)                                                            \
  do {                                                                      \
    if (!(e)) {                                                             \
      fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #e); \
      exit(1);                                                              \
    }                                                                       \
  } while (0)

/* The allocating threads, and the markers asked for. */
#define N_WORKERS 8
#define N_MARKERS 4

/* The sizes and the kinds of the objects. */
#define N_SIZES 4
#define N_KINDS 3

/* The rounds of the allocation of the kept objects by a thread. */
#define N_ROUNDS 8

/*
 * The most heap blocks that a refill of a thread-local free list takes:
 * the blocks of `LIST_BYTES`, one at least, `MAX_REFILL` at most.
 */
#define LIST_BYTES ((size_t)128 * 1024)
#define MAX_REFILL 16

/* The collections tried for a walk which a marker joins. */
#define MAX_JOIN_TRIES 100

/*
 * The nodes of the random graph, the nodes that each one points to, and
 * the collections of the graph tried for a walk of the free lists again.
 */
#define GRAPH_NODES ((size_t)1 << 18)
#define GRAPH_DEGREE 4
#define MAX_GRAPH_TRIES 2

/* Seconds after which the child process is considered hung. */
#define CHILD_TIMEOUT 60

/*
 * The milliseconds that the main thread waits between its collections
 * while the threads allocate.  A thread waits for the spin lock by
 * sleeping up to about 17 ms between tries.  A stop of the world by
 * signals ends that sleep, and the thread tries again while the
 * collecting thread still holds the lock.  With a shorter wait, its next
 * try would come after the next collection has taken the lock, and the
 * threads would rarely get the lock.
 */
#ifdef USE_SPIN_LOCK
#  define COLLECT_WAIT_MS 20
#else
#  define COLLECT_WAIT_MS 5
#endif

/* The requested sizes of the objects, in words. */
static const size_t size_words[N_SIZES] = { 4, 9, 17, 30 };

/*
 * The type of the objects of the kind made by the test: the size of an
 * object and the descriptor, which the collector reads at the second word
 * of the type.
 */
struct type_s {
  size_t size;
  GC_word descr;
};

/*
 * An object of that kind: its type, the previous object of its thread,
 * kind and size (or `NULL`), the tag, and the index.  An object of the
 * other kinds holds the tag and the index in its first two words.
 */
struct obj_s {
  const struct type_s *type;
  void *prev;
  GC_word tag;
  GC_word index;
};

#define PER_OBJECT_DESCR                                      \
  (((GC_word)(-(GC_signed_word)offsetof(struct type_s, descr) \
              - GC_INDIR_PER_OBJ_BIAS))                       \
   | GC_DS_PER_OBJECT)

static struct type_s obj_type = { sizeof(struct obj_s), 0 };

/* The kinds of the objects: pointer-free, normal, and the one made. */
static int kinds[N_KINDS];

/*
 * The tag of the objects of thread `t` (`N_WORKERS` for the child
 * process), kind `k` and size `s`.  Small enough not to look like
 * a pointer to the heap.
 */
#define TAG(t, k, s) \
  ((GC_word)(((t) + 1) * 0x1000 + (k) * 0x100 + (s) * 0x10 + 0xf))

/*
 * The most heap blocks that a refill takes, the objects of a block of each
 * size, the objects kept by a thread of each kind and size, the index of
 * the first of them in the kept objects of a thread, and the number of the
 * latter.
 */
static unsigned refill_max;
static size_t objs_per_block[N_SIZES];
static size_t n_keep[N_SIZES];
static size_t keep_base[N_KINDS][N_SIZES];
static size_t keep_len;

/*
 * The objects kept by each thread, in an object of the normal kind.
 * Written by the thread before it allocates the objects.
 */
static void **volatile kept[N_WORKERS];

/*
 * The threads done filling their free lists, whether the threads may
 * allocate the kept objects, and the threads done.  Protected by the
 * allocator lock.
 */
static unsigned n_filled;
static unsigned churn_on;
static unsigned n_done;
static unsigned first_done;

#ifdef CHECK_FL_WALKS
/*
 * The walks checked, those by more than one thread, those which a marker
 * joined, the markers which joined in all, and the walks which broke the
 * rule.  The first walk of the latest marking which walked the free lists,
 * the latest walk checked, and the first one which broke the rule.
 * Protected by the allocator lock.
 */
static unsigned long n_walks, n_parallel_walks, n_joined_walks;
static unsigned long n_joined, n_bad_walks;
static struct fl_walk_s first_walk, last_walk, bad_walk;

/*
 * The number of the threads to walk `lists` free lists whose size is
 * estimated to be `bytes`, by the rule.  Called with the allocator lock
 * held.
 */
static unsigned
expected_walkers(size_t lists, size_t bytes)
{
  size_t walkers = (size_t)GC_markers_m1 + 1;

  if (GC_bytes_per_marker != 0 && bytes / GC_bytes_per_marker < walkers)
    walkers = bytes / GC_bytes_per_marker;
  if (walkers > lists)
    walkers = lists;
  return walkers > 1 ? (unsigned)walkers : 1;
}

/*
 * Check the walks of the free lists made by the collection whose marking
 * ends.  Called with the allocator lock held and the world stopped, thus
 * nothing is printed.
 */
static void GC_CALLBACK
on_event(GC_EventType e)
{
  unsigned i, n;

  if (e != GC_EVENT_MARK_END)
    return;
  n = GC_n_fl_walks;
  if (n > MAX_LOGGED_FL_WALKS) {
    /*
     * A collection walks the free lists once, and once more after each
     * mark pass in which an overflow of the mark stack dropped entries, so
     * more than `MAX_LOGGED_FL_WALKS` walks are not expected.
     */
    n_bad_walks++;
    n = MAX_LOGGED_FL_WALKS;
  }
  for (i = 0; i < n; i++) {
    const struct fl_walk_s *w = &GC_fl_walks[i];

    n_walks++;
    if (w->walkers > 1)
      n_parallel_walks++;
    if (w->joined > 0) {
      n_joined_walks++;
      n_joined += w->joined;
    }
    if (w->walkers != expected_walkers(w->lists, w->bytes)
        || w->max_walkers != (unsigned)GC_markers_m1 + 1
        || w->joined >= w->walkers || 0 == w->lists
        || w->bytes / HBLKSIZE < w->lists) {
      if (0 == n_bad_walks)
        bad_walk = *w;
      n_bad_walks++;
    }
    if (0 == i)
      first_walk = *w;
    last_walk = *w;
  }
}

static void
print_walk(const char *what, const struct fl_walk_s *w)
{
  printf("%s: %lu free lists, about %lu KiB, walked by %u of %u threads"
         " (%u markers joined)\n",
         what, (unsigned long)w->lists, (unsigned long)(w->bytes >> 10),
         w->walkers, w->max_walkers, w->joined);
}

/* Return the latest walk checked, and the walks checked so far. */
static unsigned long
latest_walk(struct fl_walk_s *w)
{
  unsigned long n;

  LOCK();
  *w = last_walk;
  n = n_walks;
  UNLOCK();
  return n;
}

/*
 * Collect with the bytes per marker of `bpm`, return the latest walk of
 * the collection in `w`, and return the number of its walks.  The
 * collection must walk the free lists, and walks them again after each
 * mark pass in which an overflow of the mark stack dropped entries.
 */
static unsigned long
collect_walk(size_t bpm, struct fl_walk_s *w)
{
  unsigned long n0, n1;
  struct fl_walk_s unused;

  n0 = latest_walk(&unused);
  GC_set_bytes_per_marker(bpm);
  GC_gcollect();
  n1 = latest_walk(w);
  CHECK(n1 > n0);
  return n1 - n0;
}

/* A node of the random graph. */
struct node_s {
  struct node_s *refs[GRAPH_DEGREE];
};

/* The state of the generator of the random references of the graph. */
static unsigned graph_rand_state = 1;

/* Return the index of a node of the graph chosen at random. */
static size_t
random_node(void)
{
  /* A pseudo-random generator of 32 bits, by shifts and XOR operations. */
  unsigned x = graph_rand_state;

  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  graph_rand_state = x;
  return (size_t)x % GRAPH_NODES;
}

/*
 * Whether the marking of the random graph by `markers` markers surely
 * overflows the mark stack.  A node is marked when it is pushed, and each
 * scanned node pushes the nodes it points to which are not marked yet.
 * So, whatever the order of the scans, at least about 0.4 of the nodes are
 * marked but not scanned yet at the peak of the marking (3/4 less ln(4)/4
 * on average by the links of the graph alone, and the scan of the array of
 * all the nodes only adds marked nodes).  In a parallel mark phase, an
 * entry is on the local mark stack of a marker, which holds
 * `LOCAL_MARK_STACK_SIZE` entries at most, or on the global mark stack,
 * whose slots are not reused within the phase.  The entries which find no
 * room are dropped.  The overflow is forced if all these mark stacks
 * together hold no more than a quarter of the nodes.  With the mark range
 * stealing, the global mark stack grows during the phase instead (see
 * `grow_mark_ring()`), thus nothing forces the overflow, and the check is
 * skipped.
 */
static int
walk_again_forced(unsigned markers)
{
#  ifdef STEAL_MARK_STACK_RANGES
  (void)markers;
  return 0;
#  else
  size_t mark_stack_size;

  LOCK();
  mark_stack_size = GC_mark_stack_size;
  UNLOCK();
  return mark_stack_size + (size_t)markers * LOCAL_MARK_STACK_SIZE
         <= GRAPH_NODES / 4;
#  endif
}

/*
 * Link the random graph, and collect it with the bytes per marker of zero
 * until a collection walks the free lists of the waiting threads again
 * (at most `MAX_GRAPH_TRIES` times).  This must happen if the overflow
 * of the mark stack is forced (see `walk_again_forced()`).  The world stays
 * stopped during the marking, thus the latest walk must find the same
 * number of free lists of the same estimated size as the first walk of the
 * collection, and it must be decided for the collecting thread and all the
 * markers (up to one thread per free list).  Then the graph is dropped.
 */
static void
collect_graph(unsigned markers)
{
  struct node_s **nodes;
  struct fl_walk_s first, w;
  unsigned long tries, walks = 0;
  int forced = walk_again_forced(markers);
  size_t i, j;

  nodes = (struct node_s **)GC_malloc(GRAPH_NODES * sizeof(struct node_s *));
  CHECK(nodes != NULL);
  for (i = 0; i < GRAPH_NODES; i++) {
    struct node_s *p = (struct node_s *)GC_malloc(sizeof(struct node_s));

    CHECK(p != NULL);
    GC_PTR_STORE_AND_DIRTY(&nodes[i], p);
  }
  for (i = 0; i < GRAPH_NODES; i++) {
    for (j = 0; j < GRAPH_DEGREE; j++)
      GC_PTR_STORE_AND_DIRTY(&nodes[i]->refs[j], nodes[random_node()]);
  }
  for (tries = 1; tries <= MAX_GRAPH_TRIES; tries++) {
    walks = collect_walk(0, &w);
    if (walks > 1)
      break;
  }
  if (walks > 1) {
    printf("Collection %lu of the random graph walked the free lists"
           " %lu times\n",
           tries, walks);
    LOCK();
    first = first_walk;
    UNLOCK();
    CHECK(w.lists == first.lists && w.bytes == first.bytes);
    CHECK(w.walkers == (markers < w.lists ? markers : w.lists));
  } else {
    printf("No collection of the random graph walked the free lists again"
           " (the overflow of the mark stack is %s)\n",
           forced ? "forced" : "not forced");
    /* The check is skipped where the overflow is not forced. */
    CHECK(!forced);
  }
  /* The later collections should not mark the graph. */
  for (i = 0; i < GRAPH_NODES; i++)
    BZERO(nodes[i]->refs, sizeof(nodes[i]->refs));
  BZERO(nodes, GRAPH_NODES * sizeof(struct node_s *));
}
#endif

static unsigned
locked_get(const unsigned *p)
{
  unsigned v;

  LOCK();
  v = *p;
  UNLOCK();
  return v;
}

static void
locked_incr(unsigned *p)
{
  LOCK();
  ++*p;
  UNLOCK();
}

static void
sleep_ms(unsigned ms)
{
#ifdef _WIN32
  Sleep(ms);
#else
  struct timespec ts;

  ts.tv_sec = (time_t)(ms / 1000);
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  (void)nanosleep(&ts, NULL);
#endif
}

#ifdef CHECK_FL_WALKS
/* Return the number of the processors online, or 1 if unknown. */
static unsigned
online_cpus(void)
{
#  ifdef _WIN32
  SYSTEM_INFO si;

  GetSystemInfo(&si);
  return (unsigned)si.dwNumberOfProcessors;
#  elif defined(_SC_NPROCESSORS_ONLN)
  long n = sysconf(_SC_NPROCESSORS_ONLN);

  return n > 1 ? (unsigned)n : 1;
#  else
  return 1;
#  endif
}
#endif

static void *
alloc_obj(unsigned k, size_t lb)
{
  void *p;

  if (PTRFREE == kinds[k]) {
    p = GC_malloc_atomic(lb);
  } else if (NORMAL == kinds[k]) {
    p = GC_malloc(lb);
  } else {
#ifdef GC_TL_CLIENT_KIND
    p = GC_malloc_client_kind(lb);
#else
    p = GC_malloc_kind(lb, kinds[k]);
#endif
  }
  if (NULL == p) {
    fprintf(stderr, "Out of memory\n");
    exit(69);
  }
  return p;
}

/* Whether the objects of kind `k` are taken from thread-local free lists. */
static int
local_kind(unsigned k)
{
#ifdef THREAD_LOCAL_ALLOC
  return kinds[k] < THREAD_FREELISTS_KINDS;
#else
  (void)k;
  return 0;
#endif
}

/*
 * Allocate objects of kind `k` and size `s` until a refill of the free list
 * of the current thread takes `refill_max` heap blocks.  The objects are
 * dropped.
 */
static void
fill_free_list(unsigned k, unsigned s)
{
#ifdef THREAD_LOCAL_ALLOC
  size_t lb = size_words[s] * sizeof(GC_word);
  size_t lg = ALLOC_REQUEST_GRANS(lb);
  GC_tlfs tlfs = (GC_tlfs)GC_get_tlfs();
  size_t n;

  if (!local_kind(k))
    return;
  CHECK(tlfs != NULL);
  CHECK(lg < GC_TINY_FREELISTS);
  for (n = 0;; n++) {
    (void)alloc_obj(k, lb);
    /* With one block, the refill state is not kept. */
    if (refill_max <= 1
        || tlfs->refill[kinds[k]][lg].n_blocks >= (unsigned char)refill_max)
      break;
    CHECK(n < 2 * (size_t)refill_max * objs_per_block[s]);
  }
#else
  (void)k;
  (void)s;
#endif
}

/* Check the kept objects `slots` of thread `t` (all of them allocated). */
static void
check_kept(unsigned t, void *const *slots)
{
  unsigned k, s;
  size_t i;

  for (k = 0; k < N_KINDS; k++) {
    for (s = 0; s < N_SIZES; s++) {
      void *const *base = slots + keep_base[k][s];

      for (i = 0; i < n_keep[s]; i++) {
        const GC_word *p = (const GC_word *)base[i];
        GC_word tag, index;
        int ok;

        CHECK(p != NULL);
        if (kinds[k] != NORMAL && kinds[k] != PTRFREE) {
          const struct obj_s *o = (const struct obj_s *)p;

          tag = o->tag;
          index = o->index;
          ok = o->type == &obj_type
               && o->prev == (0 == i ? NULL : base[i - 1]);
        } else {
          tag = p[0];
          index = p[1];
          ok = 1;
        }
        if (!ok || tag != TAG(t, k, s) || index != (GC_word)i) {
          fprintf(stderr,
                  "Object %p of thread %u, kind %d, size %u, index %lu"
                  " holds tag 0x%lx and index %lu (tag 0x%lx expected)%s\n",
                  (const void *)p, t, kinds[k], s, (unsigned long)i,
                  (unsigned long)tag, (unsigned long)index,
                  (unsigned long)TAG(t, k, s),
                  ok ? "" : ", or the wrong type or previous object");
          exit(1);
        }
      }
    }
  }
}

/*
 * Allocate the kept objects of thread `t` into `slots`, write their tags
 * and indices.
 */
static void
alloc_kept(unsigned t, void **slots)
{
  unsigned k, s;
  size_t i;

  for (k = 0; k < N_KINDS; k++) {
    for (s = 0; s < N_SIZES; s++) {
      size_t lb = size_words[s] * sizeof(GC_word);
      void **base = slots + keep_base[k][s];

      for (i = 0; i < n_keep[s]; i++) {
        GC_word *p = (GC_word *)alloc_obj(k, lb);

        if (kinds[k] != NORMAL && kinds[k] != PTRFREE) {
          struct obj_s *o = (struct obj_s *)p;

          o->type = &obj_type;
          o->prev = 0 == i ? NULL : base[i - 1];
          o->tag = TAG(t, k, s);
          o->index = (GC_word)i;
        } else {
          p[0] = TAG(t, k, s);
          p[1] = (GC_word)i;
        }
        GC_PTR_STORE_AND_DIRTY(&base[i], p);
      }
    }
  }
}

static void
run_worker(unsigned t)
{
  unsigned k, s, round;
  unsigned n_rounds = 0 == t ? N_ROUNDS / 2 : N_ROUNDS;
  void **slots = (void **)GC_malloc(keep_len * sizeof(void *));

  CHECK(slots != NULL);
  kept[t] = slots;
  for (k = 0; k < N_KINDS; k++) {
    for (s = 0; s < N_SIZES; s++)
      fill_free_list(k, s);
  }
  locked_incr(&n_filled);
  while (!locked_get(&churn_on))
    sleep_ms(1);
  for (round = 0; round < n_rounds; round++) {
    alloc_kept(t, slots);
    check_kept(t, slots);
  }
  if (0 == t)
    locked_incr(&first_done);
  locked_incr(&n_done);
}

#ifdef GC_PTHREADS
static void *
worker(void *arg)
{
  run_worker((unsigned)(GC_uintptr_t)arg);
  return arg;
}
#else
static DWORD WINAPI
worker(LPVOID arg)
{
  run_worker((unsigned)(GC_uintptr_t)arg);
  return 0;
}
#endif

#ifdef FORK_CHILD
/*
 * The kept objects of the child process, in an object of the normal kind.
 */
static void **volatile child_slots;

static void
run_child(void)
{
#  ifdef CHECK_FL_WALKS
  struct fl_walk_s unused;
  unsigned long n0;
#  endif
  int i;

  /* Terminate the child process if it hangs. */
  (void)alarm(CHILD_TIMEOUT);
  /* The child process marks without the markers. */
  CHECK(0 == GC_get_parallel());
#  ifdef CHECK_FL_WALKS
  n0 = latest_walk(&unused);
#  endif
  child_slots = (void **)GC_malloc(keep_len * sizeof(void *));
  CHECK(child_slots != NULL);
  for (i = 0; i < 2; i++) {
    alloc_kept(N_WORKERS, child_slots);
    GC_set_bytes_per_marker(0 == i ? 0 : ~(size_t)0);
    GC_gcollect();
    check_kept(N_WORKERS, child_slots);
  }
#  ifdef CHECK_FL_WALKS
  /* The free lists are marked at once, not collected for a walk. */
  CHECK(latest_walk(&unused) == n0);
#  endif
  exit(0);
}

static void
fork_child(void)
{
  pid_t pid;
  int wstatus;

  /* Avoid printing the buffered output twice. */
  (void)fflush(stdout);
  GC_atfork_prepare();
  pid = fork();
  if (0 == pid) {
    GC_atfork_child();
    run_child();
  }
  GC_atfork_parent();
  if (-1 == pid) {
    fprintf(stderr, "Process fork failed, errno= %d\n", errno);
    exit(69);
  }
  CHECK(waitpid(pid, &wstatus, 0) == pid);
  if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
    fprintf(stderr, "Child process failed, status= 0x%x\n", wstatus);
    if (WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGALRM)
      fprintf(stderr, "Child process was terminated by timeout\n");
    exit(1);
  }
}
#endif

int
main(void)
{
#ifdef GC_PTHREADS
  pthread_t th[N_WORKERS];
#else
  HANDLE th[N_WORKERS];
  DWORD thread_id;
#endif
  GC_word bm[GC_BITMAP_SIZE(struct obj_s)] = { 0 };
  int client_kind, forked = 0;
  unsigned t, k, s, markers, local_kinds = 0;
  unsigned long n_main_collections = 0;
  size_t i, reserve;
#ifdef CHECK_FL_WALKS
  struct fl_walk_s w0, w;
  size_t churn_bpm[4];
  unsigned long tries, walks, parallel_walks, joined_walks, joined, bad_walks;
#endif

  GC_set_markers_count(N_MARKERS);
  GC_set_no_thread_local_warmup(1);
#ifdef FORK_CHILD
  /* Handle `fork()` either by at-fork handlers or manually. */
  GC_set_handle_fork(-1);
#endif
  GC_INIT();
  if (GC_get_find_leak()) {
    printf("The leak detection mode is on, test skipped\n");
    return 0;
  }
  if (GC_is_disabled()) {
    printf("The collections are disabled, test skipped\n");
    return 0;
  }
  refill_max = (unsigned)(LIST_BYTES / HBLKSIZE);
  if (refill_max < 1)
    refill_max = 1;
  if (refill_max > MAX_REFILL)
    refill_max = MAX_REFILL;
  GC_set_tl_refill_max(refill_max);

  client_kind = (int)GC_new_kind(GC_new_free_list(), PER_OBJECT_DESCR, 0, 1);
#ifdef GC_TL_CLIENT_KIND
  /* Make the kinds up to the one of `GC_malloc_client_kind()`. */
  while (client_kind < GC_TL_CLIENT_KIND)
    client_kind = (int)GC_new_kind(GC_new_free_list(), PER_OBJECT_DESCR, 0, 1);
  CHECK(GC_TL_CLIENT_KIND == client_kind);
#endif
  GC_set_bit(bm, GC_OFFSETOF_IN_PTRS(struct obj_s, prev));
  obj_type.descr = GC_make_descriptor(bm, GC_SIZEOF_IN_PTRS(struct obj_s));
  kinds[0] = PTRFREE;
  kinds[1] = NORMAL;
  kinds[2] = client_kind;
  for (k = 0; k < N_KINDS; k++) {
    if (local_kind(k))
      local_kinds++;
  }

  keep_len = 0;
  for (s = 0; s < N_SIZES; s++) {
    void *p = GC_malloc_atomic(size_words[s] * sizeof(GC_word));

    CHECK(p != NULL);
    objs_per_block[s] = HBLKSIZE / GC_size(p);
    CHECK(objs_per_block[s] > 1);
    n_keep[s] = ((size_t)refill_max + 1) * objs_per_block[s];
  }
  for (k = 0; k < N_KINDS; k++) {
    for (s = 0; s < N_SIZES; s++) {
      keep_base[k][s] = keep_len;
      keep_len += n_keep[s];
    }
  }

#ifdef CHECK_FL_WALKS
  GC_set_on_collection_event(on_event);
#endif
  /* Start the markers before the threads fill their free lists. */
  GC_start_mark_threads();
  markers = (unsigned)GC_get_parallel() + 1;
  GC_disable();
  reserve = (size_t)N_WORKERS * N_KINDS * N_SIZES * 2 * refill_max * HBLKSIZE;
  if (!GC_expand_hp(reserve)) {
    fprintf(stderr, "Heap expansion failed\n");
    exit(69);
  }
  /*
   * The collector source undoes the redirection of the thread calls by
   * `gc.h` file, thus the collector variants are called explicitly.
   */
  for (t = 0; t < N_WORKERS; t++) {
#ifdef GC_PTHREADS
    int err = GC_pthread_create(&th[t], NULL, worker, (void *)(GC_uintptr_t)t);

    if (err != 0) {
      fprintf(stderr, "Thread #%u creation failed, errno= %d\n", t, err);
      exit(69);
    }
#else
    th[t] = GC_CreateThread(NULL, 0, worker, (LPVOID)(GC_uintptr_t)t, 0,
                            &thread_id);
    if (NULL == th[t]) {
      fprintf(stderr, "Thread #%u creation failed, error= %lu\n", t,
              (unsigned long)GetLastError());
      exit(69);
    }
#endif
  }
  while (locked_get(&n_filled) < N_WORKERS)
    sleep_ms(1);
  GC_enable();

#ifdef CHECK_FL_WALKS
  churn_bpm[0] = 0;
  churn_bpm[1] = ~(size_t)0;
  churn_bpm[2] = (size_t)1 << 20;
  churn_bpm[3] = (size_t)4 << 20;
  if (markers > 1) {
    /*
     * The free lists of the waiting threads (the collections walk them
     * only with markers) are walked with each of the bytes per marker,
     * nothing is printed in between.
     */
    size_t lists = (size_t)N_WORKERS * local_kinds * N_SIZES;

    collect_walk(0, &w0);
    CHECK(w0.lists >= lists);
    CHECK(w0.bytes >= lists * refill_max * HBLKSIZE);
    CHECK(w0.walkers >= 2);
    CHECK(w0.walkers == (markers < w0.lists ? markers : w0.lists));
    collect_walk(~(size_t)0, &w);
    CHECK(w.lists == w0.lists && w.bytes == w0.bytes);
    CHECK(1 == w.walkers && 0 == w.joined);
    collect_walk(w0.bytes / 2, &w);
    CHECK(w.lists == w0.lists && w.bytes == w0.bytes);
    CHECK(2 == w.walkers);
    collect_walk(w0.bytes, &w);
    CHECK(w.bytes == w0.bytes && 1 == w.walkers);
    collect_walk(w0.bytes + 1, &w);
    CHECK(w.bytes == w0.bytes && 1 == w.walkers);
    for (tries = 1; tries <= MAX_JOIN_TRIES; tries++) {
      collect_walk(0, &w);
      CHECK(w.lists == w0.lists && w.bytes == w0.bytes);
      if (w.joined > 0)
        break;
    }
    print_walk("Free lists of the waiting threads, bytes per marker 0", &w0);
    if (w.joined > 0) {
      printf("A marker joined the walk after %lu collections\n", tries);
    } else {
      printf("No marker joined a walk in %d collections\n", MAX_JOIN_TRIES);
      CHECK(online_cpus() < 2);
    }
    collect_graph(markers);
    churn_bpm[2] = w0.bytes / 2;
    churn_bpm[3] = w0.bytes / 4;
  }
#endif

  LOCK();
  churn_on = 1;
  UNLOCK();
  while (locked_get(&n_done) < N_WORKERS) {
    if (!forked && locked_get(&first_done)) {
#ifdef GC_PTHREADS
      CHECK(GC_pthread_join(th[0], NULL) == 0);
#else
      /* Its handle is closed at the end, with the others. */
      CHECK(WaitForSingleObject(th[0], INFINITE) == WAIT_OBJECT_0);
#endif
#ifdef FORK_CHILD
      fork_child();
#endif
      forked = 1;
    }
#ifdef CHECK_FL_WALKS
    GC_set_bytes_per_marker(churn_bpm[n_main_collections % 4]);
#endif
    GC_gcollect();
    n_main_collections++;
    sleep_ms(COLLECT_WAIT_MS);
  }
#ifdef GC_PTHREADS
  for (t = forked ? 1 : 0; t < N_WORKERS; t++)
    CHECK(GC_pthread_join(th[t], NULL) == 0);
#else
  /*
   * Each handle is closed only here, after its last wait (MSVC `-analyze`
   * takes a closed handle in `th[]` for unset memory).  A second wait for
   * the first worker returns at once.
   */
  for (t = 0; t < N_WORKERS; t++) {
    CHECK(WaitForSingleObject(th[t], INFINITE) == WAIT_OBJECT_0);
    CHECK(CloseHandle(th[t]));
  }
#endif
#ifdef FORK_CHILD
  if (!forked)
    fork_child();
#endif

  GC_set_bytes_per_marker(0);
  GC_gcollect();
  GC_set_bytes_per_marker(~(size_t)0);
  GC_gcollect();
  for (t = 0; t < N_WORKERS; t++) {
    void *const *slots = kept[t];

    check_kept(t, slots);
    for (k = 0; k < N_KINDS; k++) {
      for (s = 0; s < N_SIZES; s++) {
        for (i = 0; i < n_keep[s]; i++) {
          void *p = slots[keep_base[k][s] + i];
          size_t sz;

          CHECK(GC_base(p) == p);
          CHECK(GC_get_kind_and_size(p, &sz) == kinds[k]);
          CHECK(sz >= size_words[s] * sizeof(GC_word));
        }
      }
    }
  }
  printf("Collections by the main thread while the threads allocated: %lu\n",
         n_main_collections);
#ifdef CHECK_FL_WALKS
  LOCK();
  w = bad_walk;
  walks = n_walks;
  parallel_walks = n_parallel_walks;
  joined_walks = n_joined_walks;
  joined = n_joined;
  bad_walks = n_bad_walks;
  UNLOCK();
  printf("Walks of the free lists: %lu, by more than one thread: %lu,"
         " joined by markers: %lu (%lu markers in all), against the rule:"
         " %lu\n",
         walks, parallel_walks, joined_walks, joined, bad_walks);
  if (bad_walks != 0) {
    print_walk("First walk against the rule", &w);
    exit(1);
  }
  if (markers > 1)
    CHECK(parallel_walks > 0);
#endif
  printf("Markers: %u, refills of up to %u blocks of %u bytes,"
         " free lists of %u kinds per thread local\n",
         markers, refill_max, (unsigned)HBLKSIZE, local_kinds);
  printf("SUCCEEDED\n");
  return 0;
}
