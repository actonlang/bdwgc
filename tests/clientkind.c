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
 * Test that a kind made by `GC_new_kind()` right after `GC_INIT()` gets
 * the number after those of the predefined kinds, and that
 * `GC_malloc_kind()` allocates its objects from the thread-local free
 * lists if `THREAD_FREELISTS_KINDS` is defined and bigger than that
 * number, otherwise from the global ones, one object at a time: without
 * the macro, only predefined kinds have thread-local free lists.  The kind
 * has a per-object descriptor in the type that the first word of an object
 * points to, at the second word of the type, as the kind of
 * `GC_gcj_malloc()` has it.
 * As the test of the thread-local warm-up does, this one tells the two
 * apart by the count of the allocated bytes: taking a thread-local free
 * list counts all of its objects as allocated at once (and the next
 * allocations from it are not counted), while a global allocation counts
 * the allocated object.
 * The normal kind, which has thread-local free lists in every build with
 * thread-local allocation, is checked the same way.  The collections are
 * disabled, the heap is expanded in advance (so that a thread-local free
 * list is refilled with a whole block of objects), and the thread-local
 * warm-up is off.  Skipped in the manual VDB mode, as the test of the
 * thread-local warm-up is.
 * Where `GC_TL_CLIENT_KIND` is defined, the test also makes the kinds up
 * to that number, and checks that `GC_malloc_client_kind()` allocates
 * cleared objects of that kind from the same free lists as
 * `GC_malloc_kind()` with that kind: thread-local ones in the builds with
 * thread-local allocation, otherwise global ones.
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

/* For `GC_N_KINDS_INITIAL_VALUE` and `NORMAL`. */
#define NOT_GCBUILD
#include "private/gc_priv.h"

#include "gc/gc_typed.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(e)                                                            \
  do {                                                                      \
    if (!(e)) {                                                             \
      fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #e); \
      exit(1);                                                              \
    }                                                                       \
  } while (0)

/*
 * The heap expansion in advance, enough for the refills of the checks,
 * each of up to 32 of the biggest heap blocks (64 KB).
 */
#define HEAP_RESERVE_BYTES (3 * 32 * 64 * 1024)

/*
 * The type of the objects of the kind: the size of an object and the
 * descriptor, which the collector reads at the second word of the type.
 */
struct type_s {
  size_t size;
  GC_word descr;
};

/* An object of the kind: its type, a pointer, an integer. */
struct obj_s {
  const struct type_s *type;
  void *p;
  GC_word n;
};

#define PER_OBJECT_DESCR                                      \
  (((GC_word)(-(GC_signed_word)offsetof(struct type_s, descr) \
              - GC_INDIR_PER_OBJ_BIAS))                       \
   | GC_DS_PER_OBJECT)

static struct type_s obj_type = { sizeof(struct obj_s), 0 };

static void *
checked(void *p)
{
  if (NULL == p) {
    fprintf(stderr, "Out of memory\n");
    exit(69);
  }
  return p;
}

/*
 * Allocate two objects of `kind` of the type `obj_type`, and return
 * whether the first one is allocated from a thread-local free list.
 */
static int
first_allocation_local(int kind)
{
  size_t bytes0 = GC_get_total_bytes();
  struct obj_s *p
      = (struct obj_s *)checked(GC_malloc_kind(obj_type.size, kind));
  size_t bytes1 = GC_get_total_bytes();
  struct obj_s *q
      = (struct obj_s *)checked(GC_malloc_kind(obj_type.size, kind));
  size_t bytes2 = GC_get_total_bytes();

  p->type = &obj_type;
  q->type = &obj_type;
  if (bytes1 - bytes0 > GC_size(p)) {
    CHECK(bytes2 == bytes1);
    return 1;
  }
  CHECK(bytes1 - bytes0 == GC_size(p));
  CHECK(bytes2 - bytes1 == GC_size(q));
  return 0;
}

#ifdef GC_TL_CLIENT_KIND
/*
 * Allocate an object by `GC_malloc_client_kind()`, and one of the same
 * size by `GC_malloc_kind()` with `GC_TL_CLIENT_KIND`, check that both
 * are of that kind and the first one is cleared, and return whether the
 * first one is allocated from a thread-local free list, which then holds
 * the second one too.  The objects are a granule bigger than those of
 * `first_allocation_local()`, so that their free lists are not taken yet.
 */
static int
client_kind_first_allocation_local(void)
{
  size_t lb = obj_type.size + GC_GRANULE_BYTES;
  size_t bytes0 = GC_get_total_bytes();
  struct obj_s *p = (struct obj_s *)checked(GC_malloc_client_kind(lb));
  size_t bytes1 = GC_get_total_bytes();
  struct obj_s *q
      = (struct obj_s *)checked(GC_malloc_kind(lb, GC_TL_CLIENT_KIND));
  size_t bytes2 = GC_get_total_bytes();
  size_t i;

  CHECK(GC_get_kind_and_size(p, NULL) == GC_TL_CLIENT_KIND);
  CHECK(GC_get_kind_and_size(q, NULL) == GC_TL_CLIENT_KIND);
  for (i = 0; i < lb / sizeof(GC_word); i++) {
    CHECK(0 == ((GC_word *)p)[i]);
  }
  p->type = &obj_type;
  q->type = &obj_type;
  if (bytes1 - bytes0 > GC_size(p)) {
    CHECK(bytes2 == bytes1);
    return 1;
  }
  CHECK(bytes1 - bytes0 == GC_size(p));
  CHECK(bytes2 - bytes1 == GC_size(q));
  return 0;
}
#endif

int
main(void)
{
  GC_word bm[GC_BITMAP_SIZE(struct obj_s)] = { 0 };
  int kind, normal_local, kind_local, local;
#ifdef GC_TL_CLIENT_KIND
  int client_kind;
#endif

  GC_set_no_thread_local_warmup(1);
  GC_INIT();
  if (GC_get_find_leak()) {
    printf("This test program is not designed for leak detection mode\n");
    return 0;
  }
  kind = (int)GC_new_kind(GC_new_free_list(), PER_OBJECT_DESCR, 0, 1);
  printf("Kind %d made after the predefined kinds\n", kind);
  CHECK(GC_N_KINDS_INITIAL_VALUE == kind);
#ifdef GC_TL_CLIENT_KIND
  /* Make the kinds up to the one of `GC_malloc_client_kind()`. */
  client_kind = kind;
  while (client_kind < GC_TL_CLIENT_KIND) {
    client_kind = (int)GC_new_kind(GC_new_free_list(), PER_OBJECT_DESCR, 0, 1);
  }
  CHECK(GC_TL_CLIENT_KIND == client_kind);
#endif
  GC_set_bit(bm, GC_OFFSETOF_IN_PTRS(struct obj_s, p));
  obj_type.descr = GC_make_descriptor(bm, GC_SIZEOF_IN_PTRS(struct obj_s));
#if !defined(THREAD_LOCAL_ALLOC)
  normal_local = 0;
  kind_local = 0;
#elif defined(THREAD_FREELISTS_KINDS)
  normal_local = THREAD_FREELISTS_KINDS > NORMAL;
  kind_local = THREAD_FREELISTS_KINDS > kind;
#else
  normal_local = 1;
  kind_local = 0;
#endif
  if (GC_VDB_MANUAL == GC_get_actual_vdb()) {
    printf("The manual VDB mode is on, test skipped\n");
    return 0;
  }
  GC_disable();
  if (!GC_expand_hp(HEAP_RESERVE_BYTES)) {
    fprintf(stderr, "Heap expansion failed\n");
    exit(69);
  }
  CHECK(first_allocation_local(NORMAL) == normal_local);
  local = first_allocation_local(kind);
  printf("Kind %d allocated from %s free lists, %s ones expected\n", kind,
         local ? "thread-local" : "global",
         kind_local ? "thread-local" : "global");
  CHECK(local == kind_local);
#ifdef GC_TL_CLIENT_KIND
  local = client_kind_first_allocation_local();
  printf("GC_malloc_client_kind() allocated kind %d from %s free lists\n",
         client_kind, local ? "thread-local" : "global");
#  ifdef THREAD_LOCAL_ALLOC
  CHECK(local);
#  else
  CHECK(!local);
#  endif
#endif
  GC_enable();
  printf("SUCCEEDED\n");
  return 0;
}
