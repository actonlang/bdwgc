/*
 * Copyright (c) 2026 Acton contributors
 *
 * THIS MATERIAL IS PROVIDED AS IS, WITH ABSOLUTELY NO WARRANTY EXPRESSED
 * OR IMPLIED.  ANY USE IS AT YOUR OWN RISK.
 *
 * Permission is hereby granted to use or copy this program for any purpose,
 * provided the above notices are retained on all copies.  Permission to
 * modify the code and to distribute modified code is granted, provided the
 * above notices are retained, and a notice that the code was modified is
 * included with the above copyright notice.
 */

/*
 * Test that a refill of a free list loses no object of the list if the
 * finalizers which the refill runs allocate objects of its size and kind
 * from it.  Unless `GC_finalize_on_demand` is set, the allocation calls run
 * the finalizers, `GC_generic_malloc_many()` among them, which fills the
 * free list that its `result` argument points to: a thread-local one (on
 * the slow path of `GC_malloc_kind()` and of `GC_gcj_malloc()`), or one of
 * the client (as the macros of `gc_inline.h` keep).  A free object which
 * is on no free list keeps its link until a sweep reclaims it, and the
 * object that the link names may be allocated again before then.  For
 * a kind with the per-object descriptor in the type that the first word of
 * an object points to, at the second word of the type (as the kind of
 * `GC_gcj_malloc()` has it), the collector takes the descriptor of a free
 * object which it marks (as a stale pointer makes it do) from the second
 * word of the object that the link names: zero while that object is free,
 * anything once it is allocated again.
 *
 * The kind of the test has such a descriptor.  The finalizers of normal
 * objects are made ready by collections with `GC_finalize_on_demand` set,
 * which is cleared only around the call that should run them.  The
 * checks:
 *   - A free list of the client is filled while each finalizer takes an
 *     object from it (filling it if it is empty): the objects which the
 *     finalizers leave on the list must be on it after the call.
 *   - Then a stale pointer to the first of those objects is kept, and
 *     every object of the kind is allocated, before a collection and
 *     after it, with the descriptor of a mark procedure of the test at its
 *     second word: the next collection must not call the procedure.
 *   - The finalizers take every object of the list: the call must still
 *     leave a nonempty list.
 *   - The first allocation of a size of the normal kind (unless malloc is
 *     redirected), of the kind of the test, and of the `gcj` kind (if
 *     supported): the bytes which the call counts as allocated must be
 *     those of the objects which the call, the finalizers run in it, and
 *     the next allocations from the free list before the next refill hand
 *     out.  The thread-local warm-up is off, so that such a call refills
 *     a thread-local free list if the kind has one: the normal kind with
 *     thread-local allocation, the kind of the test only if
 *     `THREAD_FREELISTS_KINDS` is defined bigger than its number, the `gcj`
 *     kind with thread-local allocation unless the incremental mode is on.
 *     A global allocation counts each object alone.
 * The collections are disabled while a free list of the client holds
 * objects, as the collector does not mark the objects of such a list
 * beyond the first one.
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc_inline.h"
#include "gc/gc_mark.h"
#include "gc/gc_typed.h"

#ifdef GC_GCJ_SUPPORT
#  include "gc/gc_gcj.h"
#endif

#ifndef GC_NO_FINALIZATION

#  define CHECK(e)                                                            \
    do {                                                                      \
      if (!(e)) {                                                             \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #e); \
        exit(1);                                                              \
      }                                                                       \
    } while (0)

#  define CHECK_OUT_OF_MEMORY(p)            \
    do {                                    \
      if (NULL == (p)) {                    \
        fprintf(stderr, "Out of memory\n"); \
        exit(69);                           \
      }                                     \
    } while (0)

/* Copied from `gc_priv.h` file. */
#  ifndef GC_ATTR_NOINLINE
#    if GC_GNUC_PREREQ(4, 0)
#      define GC_ATTR_NOINLINE __attribute__((__noinline__))
#    elif _MSC_VER >= 1400
#      define GC_ATTR_NOINLINE __declspec(noinline)
#    else
#      define GC_ATTR_NOINLINE /*< empty */
#    endif
#  endif

/*
 * The number of bytes of an object of `lg` granules which a client
 * requests (one less than the granules hold, for the extra byte).
 */
#  define LB_OF_GRANULES(lg) ((size_t)(lg) * GC_GRANULE_BYTES - 1)

/*
 * The sizes, in granules, of the objects with finalizers, of the free
 * lists of the client, and of the first allocations of the normal kind,
 * of the kind of the test and of the `gcj` kind.  Each check uses a size
 * that nothing else allocates of its kind.
 */
#  define FIN_LG 2
#  define CLIENT_LG 5
#  define NORMAL_LG 7
#  define KIND_LG 8
#  define GCJ_LG 9

/* The number of the objects with finalizers made at a time. */
#  define N_FIN 8

/* The number of the tries to make a finalizer ready. */
#  define MAX_TRIES 10

/* The maximum number of the objects held, and of the objects recorded. */
#  define MAX_HELD 16384
#  define MAX_LEFT 8192

/*
 * The heap expansion in advance, enough for the refills of the checks,
 * each of up to 32 of the biggest heap blocks (64 KB).
 */
#  define HEAP_RESERVE_BYTES (2 * 32 * 64 * 1024)

/* The number of the stack bytes cleared after the objects are made. */
#  define CLEAR_STACK_BYTES 16384

/*
 * The type of the objects of the kind of the test: the number of the
 * granules of an object, and the descriptor, which the collector reads at
 * the second word of the type.
 */
struct type_s {
  size_t lg;
  GC_word descr;
};

/*
 * An object of the kind: its type, an integer which holds the descriptor
 * of the trap procedure, and a pointer.
 */
struct obj_s {
  const struct type_s *type;
  GC_word n;
  void *p;
};

#  define PER_OBJECT_DESCR                                      \
    (((GC_word)(-(GC_signed_word)offsetof(struct type_s, descr) \
                - GC_INDIR_PER_OBJ_BIAS))                       \
     | GC_DS_PER_OBJECT)

static struct type_s client_type = { CLIENT_LG, 0 };
static struct type_s kind_type = { KIND_LG, 0 };

static int test_kind;

/* The descriptor of `trap_proc()`. */
static GC_word trap_descr;

/* The number of the calls of `trap_proc()`. */
static volatile unsigned n_trapped;

/*
 * A mark procedure which the descriptor of no object names.  The collector
 * calls it only if it takes the descriptor of an object from the second
 * word of an object of the kind of the test.
 */
static struct GC_ms_entry *GC_CALLBACK
trap_proc(GC_word *addr, struct GC_ms_entry *mark_stack_top,
          struct GC_ms_entry *mark_stack_limit, GC_word env)
{
  (void)addr;
  (void)mark_stack_limit;
  (void)env;
  n_trapped++;
  return mark_stack_top;
}

/* A stale pointer, as one which a conservative root holds. */
static void *volatile stale;

/* The objects which must stay allocated. */
static void *held[MAX_HELD];
static unsigned n_held;

static void
hold(void *p)
{
  CHECK(n_held < MAX_HELD);
  held[n_held++] = p;
}

/* The free list of the client, of `client_type.lg` granules. */
static void *client_fl;

/* Take an object of the kind from `client_fl`, filling it if empty. */
static struct obj_s *
client_take(void)
{
  struct obj_s *p;

  if (NULL == client_fl) {
    GC_generic_malloc_many(client_type.lg * GC_GRANULE_BYTES, test_kind,
                           &client_fl);
    CHECK_OUT_OF_MEMORY(client_fl);
  }
  p = (struct obj_s *)client_fl;
  client_fl = GC_NEXT(p);
  p->type = &client_type;
  p->n = trap_descr;
  p->p = NULL;
  return p;
}

/* Take and hold every object of `client_fl` (without filling it). */
static void
client_take_all(void)
{
  while (client_fl != NULL)
    hold(client_take());
}

/*
 * The objects which `client_fl` held after the last finalizer took an
 * object from it, hidden, so that they are not kept by this record.
 */
static GC_hidden_pointer left[MAX_LEFT];
static unsigned n_left;

static void
record_left(void)
{
  void *q;

  n_left = 0;
  for (q = client_fl; q != NULL && n_left < MAX_LEFT; q = GC_NEXT(q))
    left[n_left++] = GC_HIDE_POINTER(q);
}

/* What the finalizers do. */
enum phase_e {
  PHASE_IDLE,
  /* Take an object from `client_fl`, then record the objects left. */
  PHASE_TAKE_ONE,
  /* Take every object of `client_fl` (filling it if empty). */
  PHASE_TAKE_ALL,
  /* Allocate an object by `tl_alloc`. */
  PHASE_FIRST_ALLOC
};

static enum phase_e phase;

/* The allocation of `PHASE_FIRST_ALLOC`. */
static void *(*tl_alloc)(void);

/* The number of the runs of the finalizer. */
static unsigned n_finalized;

static void GC_CALLBACK
finalizer(void *obj, void *client_data)
{
  (void)obj;
  (void)client_data;
  n_finalized++;
  switch (phase) {
  case PHASE_TAKE_ONE:
    hold(client_take());
    record_left();
    break;
  case PHASE_TAKE_ALL:
    do {
      (void)client_take();
    } while (client_fl != NULL);
    break;
  case PHASE_FIRST_ALLOC:
    (void)tl_alloc();
    break;
  default:
    break;
  }
}

static void GC_ATTR_NOINLINE
make_finalizable(void)
{
  int i;

  for (i = 0; i < N_FIN; i++) {
    void *p = GC_malloc(LB_OF_GRANULES(FIN_LG));

    CHECK_OUT_OF_MEMORY(p);
    GC_register_finalizer(p, finalizer, NULL, NULL, NULL);
  }
}

/* Overwrite the stack area used by `make_finalizable()`. */
static void GC_ATTR_NOINLINE
clear_stack(void)
{
  volatile char buf[CLEAR_STACK_BYTES];

  memset((/* no volatile */ char *)buf, 0, sizeof(buf));
}

/*
 * Make finalizers ready to run, without running them (as
 * `GC_finalize_on_demand` is set).
 */
static void
ready_finalizers(void)
{
  int i;

  for (i = 0; i < MAX_TRIES && !GC_should_invoke_finalizers(); i++) {
    make_finalizable();
    clear_stack();
    GC_gcollect();
  }
  CHECK(GC_should_invoke_finalizers());
}

/*
 * Run the finalizers in a refill of `client_fl` in which they take an
 * object each from it, and check that the objects which they leave on it
 * are on it after the refill.  Then check that the collector takes no
 * descriptor from an allocated object for a free one.  Return nonzero if
 * a check failed.
 */
static int
check_take_one(void)
{
  unsigned i, n_fin, n_off, n_linked;
  unsigned n_trapped_before = n_trapped;

  ready_finalizers();
  GC_disable();
  CHECK(NULL == client_fl);
  phase = PHASE_TAKE_ONE;
  n_fin = n_finalized;
  n_left = 0;
  GC_set_finalize_on_demand(0);
  GC_generic_malloc_many(client_type.lg * GC_GRANULE_BYTES, test_kind,
                         &client_fl);
  GC_set_finalize_on_demand(1);
  phase = PHASE_IDLE;
  n_fin = n_finalized - n_fin;
  CHECK_OUT_OF_MEMORY(client_fl);
  CHECK(n_fin > 0);

  n_off = 0;
  n_linked = 0;
  for (i = 0; i < n_left; i++) {
    void *obj = GC_REVEAL_POINTER(left[i]);
    void *q;

    for (q = client_fl; q != NULL && q != obj; q = GC_NEXT(q)) {
      /* Empty. */
    }
    if (NULL == q) {
      n_off++;
      if (GC_NEXT(obj) != NULL)
        n_linked++;
    }
  }
  printf("Free list of the client: %u finalizers took an object each and"
         " left %u, %u of these on no free list (%u with a link)\n",
         n_fin, n_left, n_off, n_linked);
  if (n_left < 2) {
    fprintf(stderr, "Too few objects left on the list\n");
    exit(1);
  }

  /*
   * A stale pointer to the first object left, while every object of
   * the kind is allocated, before and after a collection.
   */
  stale = GC_REVEAL_POINTER(left[0]);
  client_take_all();
  GC_enable();
  GC_gcollect();
  GC_disable();
  hold(client_take());
  client_take_all();
  GC_enable();
  GC_gcollect();
  stale = NULL;
  printf("A stale pointer to the first object left: the trap procedure"
         " called %u times\n",
         n_trapped - n_trapped_before);
  return n_off != 0 || n_trapped != n_trapped_before;
}

/*
 * Run the finalizers in a refill of `client_fl` in which they take every
 * object of it, and check that the refill leaves a nonempty list.  Return
 * nonzero if the check failed.
 */
static int
check_take_all(void)
{
  unsigned n_fin;
  int empty;

  ready_finalizers();
  GC_disable();
  CHECK(NULL == client_fl);
  phase = PHASE_TAKE_ALL;
  n_fin = n_finalized;
  GC_set_finalize_on_demand(0);
  GC_generic_malloc_many(client_type.lg * GC_GRANULE_BYTES, test_kind,
                         &client_fl);
  GC_set_finalize_on_demand(1);
  phase = PHASE_IDLE;
  n_fin = n_finalized - n_fin;
  CHECK(n_fin > 0);
  empty = NULL == client_fl;
  printf("Free list of the client: %u finalizers took every object,"
         " the list is %s after the refill\n",
         n_fin, empty ? "empty" : "not empty");
  client_take_all();
  GC_enable();
  return empty;
}

#  ifndef REDIRECT_MALLOC
/*
 * With the malloc redirection, the C library allocates normal objects too,
 * thus the check of the first allocation of a size is not done for them.
 */
static void *
alloc_normal(void)
{
  void *p = GC_malloc(LB_OF_GRANULES(NORMAL_LG));

  CHECK_OUT_OF_MEMORY(p);
  return p;
}
#  endif

static void *
alloc_kind(void)
{
  struct obj_s *p = (struct obj_s *)GC_malloc_kind(
      LB_OF_GRANULES(kind_type.lg), test_kind);

  CHECK_OUT_OF_MEMORY(p);
  p->type = &kind_type;
  p->n = trap_descr;
  p->p = NULL;
  return p;
}

#  ifdef GC_GCJ_SUPPORT
/*
 * The type of the `gcj` objects: the descriptor, at the offset of
 * `GC_GCJ_MARK_DESCR_OFFSET` in it, is zero, a length of zero (nothing to
 * scan).
 */
static const GC_word gcj_vtable[GC_GCJ_MARK_DESCR_OFFSET / sizeof(GC_word) + 1]
    = { 0 };

static void *
alloc_gcj(void)
{
  void *p = GC_gcj_malloc(LB_OF_GRANULES(GCJ_LG), &gcj_vtable);

  CHECK_OUT_OF_MEMORY(p);
  return p;
}
#  endif

/*
 * Allocate objects by `alloc` (of a size which this thread has not
 * allocated) until a call counts allocated bytes (a refill or a global
 * allocation), with the finalizers run in that call, each allocating an
 * object by `alloc` too, then until the next call that counts bytes.
 * Check that the bytes which the first one counted are those of the
 * objects which the call, the finalizers, and the calls before the next
 * one handed out.  Return nonzero if the check failed.
 */
static int
check_first_alloc(const char *name, void *(*alloc)(void))
{
  size_t bytes0, bytes1;
  size_t lb = 0;
  unsigned n, n_fin, n_lost;
  int local;

  ready_finalizers();
  GC_disable();
  tl_alloc = alloc;
  phase = PHASE_FIRST_ALLOC;
  n_fin = n_finalized;
  for (;;) {
    const void *p;

    bytes0 = GC_get_total_bytes();
    GC_set_finalize_on_demand(0);
    p = alloc();
    GC_set_finalize_on_demand(1);
    bytes1 = GC_get_total_bytes();
    if (bytes1 != bytes0) {
      lb = GC_size(p);
      break;
    }
  }
  phase = PHASE_IDLE;
  n_fin = n_finalized - n_fin;
  /* Global allocations count the objects of the call one at a time. */
  local = bytes1 - bytes0 != (1 + n_fin) * lb;
  for (n = 1 + n_fin;; n++) {
    size_t bytes = GC_get_total_bytes();

    (void)alloc();
    if (GC_get_total_bytes() != bytes)
      break;
  }
  GC_enable();
  /* A refill runs the finalizers, as they are ready. */
  CHECK(n_fin > 0 || !local);
  n_lost = (unsigned)((bytes1 - bytes0) / lb) - n;
  printf("First allocation of %s objects of %lu bytes (%s): %lu bytes"
         " counted, %u objects handed out (%u by finalizers), %u lost\n",
         name, (unsigned long)lb, local ? "thread-local" : "global",
         (unsigned long)(bytes1 - bytes0), n, n_fin, n_lost);
  return bytes1 - bytes0 != n * lb;
}

int
main(void)
{
  GC_word bm[GC_BITMAP_SIZE(struct obj_s)] = { 0 };
  int failed = 0;

  GC_set_no_thread_local_warmup(1);
  GC_INIT();
  if (GC_get_find_leak()) {
    printf("This test program is not designed for leak detection mode\n");
    return 0;
  }
  test_kind = (int)GC_new_kind(GC_new_free_list(), PER_OBJECT_DESCR, 0, 1);
  GC_set_bit(bm, GC_OFFSETOF_IN_PTRS(struct obj_s, p));
  client_type.descr = GC_make_descriptor(bm, GC_SIZEOF_IN_PTRS(struct obj_s));
  kind_type.descr = client_type.descr;
  trap_descr = GC_MAKE_PROC(GC_new_proc(trap_proc), 0);
#  ifdef GC_GCJ_SUPPORT
  GC_init_gcj_malloc_mp(GC_GCJ_RESERVED_MARK_PROC_INDEX, 0 /* `mp` */,
                        GC_GCJ_MARK_DESCR_OFFSET);
#  endif
  if (!GC_expand_hp(HEAP_RESERVE_BYTES)) {
    fprintf(stderr, "Heap expansion failed\n");
    exit(69);
  }
  GC_set_finalize_on_demand(1);
  failed |= check_take_one();
  failed |= check_take_all();
#  ifndef REDIRECT_MALLOC
  failed |= check_first_alloc("normal", alloc_normal);
#  endif
  failed |= check_first_alloc("test kind", alloc_kind);
#  ifdef GC_GCJ_SUPPORT
  failed |= check_first_alloc("gcj", alloc_gcj);
#  endif
  if (failed) {
    fprintf(stderr, "Failed\n");
    return 1;
  }
  printf("SUCCEEDED\n");
  return 0;
}

#else

int
main(void)
{
  printf("Finalization is not supported, test skipped\n");
  return 0;
}

#endif /* GC_NO_FINALIZATION */
