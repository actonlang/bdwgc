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
 * Test that the words which the descriptor of an object leaves out keep
 * nothing alive also when the collector marks from all the marked objects
 * again, after an overflow of the mark stack dropped entries.  The objects
 * are of a kind whose descriptor is per object, in the type that the first
 * word of an object points to (as the kind of `GC_gcj_malloc()` has it),
 * and of two granules, a size for which the push of the marked objects of
 * a block has an accelerated path in builds with mark bits.  They form
 * a list: each points to a payload, then to the next one, thus marking the
 * list leaves an entry per payload on the mark stack, and the list is
 * longer than the mark stack.  The last word of each object, not in the
 * descriptor, holds the address of an object which nothing else refers to
 * (a victim) as an integer, and each victim has a disappearing link.
 * A collection with the parallel marker disabled (by a stop function)
 * refuses the first request of memory from the OS in the collection, thus
 * the mark stack cannot grow at its first overflow, entries are dropped,
 * and the marking is completed by marking from all the marked objects
 * again.  That collection must reclaim the victims (clear their links).
 * A few may stay alive: stale copies of their addresses (seen for victims
 * near the start of a heap block) remain in the stack frames of the
 * collecting thread, inside the stack range that the marking scans later,
 * so the test fails only if more than one in `MAX_KEPT_FRACTION` victims
 * is kept.  A scan of the last word of the objects would keep every
 * victim.  It also fails if no entry was dropped,
 * or if a payload of the list was reclaimed.  The test includes the
 * collector source to refuse the request of memory, to read the drops of
 * the entries of a collection, and to start with the initial mark stack of
 * the collector's default size (`HBLKSIZE` entries) also in a build that
 * sets a larger one, so that its data overflows the mark stack in little
 * memory.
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
/* The collector's default initial mark stack, see above. */
#undef INITIAL_MARK_STACK_SIZE
#include "private/gc_priv.h"

/*
 * Whether a collection is in progress, and whether to refuse the next
 * request of memory from the OS in it.
 */
static GC_bool in_collection;
static GC_bool refuse_next;

/* The number of the requests refused. */
static unsigned n_refused;

static ptr_t
get_test_memory(size_t bytes)
{
  if (in_collection && refuse_next) {
    refuse_next = FALSE;
    n_refused++;
    return NULL;
  }
  return (ptr_t)GET_MEM(bytes);
}

#undef GET_MEM
#define GET_MEM(bytes) get_test_memory(bytes)

#if defined(CPPCHECK) && GC_GNUC_PREREQ(12, 0)
/*
 * The collector is compiled as a part of this program, thus gcc may
 * inline `GC_noop1_ptr()` into `os_main_stackbottom()` (if `CPPCHECK` is
 * defined) and report storing the address of a local variable to a global
 * one; the stored pointer is never used.
 */
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdangling-pointer"
#endif
#if GC_GNUC_PREREQ(4, 6) && defined(MSWIN32) && !defined(NO_DEBUGGING) \
    && !defined(LINT2)
/*
 * In this configuration `ABORT()` returns (after `DebugBreak()`), thus
 * gcc (mingw-w64) may follow a failed assertion of the collector, e.g.
 * that `kind` is less than `MAXOBJKINDS`, and report an index out of the
 * bounds of an array after it.
 */
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Warray-bounds"
#  define ARRAY_BOUNDS_IGNORED
#endif
#include "../extra/gc.c"
#ifdef ARRAY_BOUNDS_IGNORED
#  pragma GCC diagnostic pop
#endif
#if defined(CPPCHECK) && GC_GNUC_PREREQ(12, 0)
#  pragma GCC diagnostic pop
#endif

#include "gc/gc_typed.h"

#include <stddef.h>
#include <string.h>

#ifndef GC_NO_FINALIZATION

#  define TEST_ASSERT(e)                                                      \
    do {                                                                      \
      if (!(e)) {                                                             \
        fprintf(stderr, "Assertion failure: %s:%d, %s\n", __FILE__, __LINE__, \
                #e);                                                          \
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

/* The victims kept, at most, are one in this many. */
#  define MAX_KEPT_FRACTION 64

/* The number of the stack bytes cleared, below which the data is made. */
#  define CLEAR_STACK_BYTES 32768

/* The number of the words of each frame of `clear_stack()`. */
#  define CLEAR_FRAME_WORDS 512

#  define PAYLOAD_MAGIC ((GC_word)0x5a5a4321UL)

/*
 * The type of the nodes: the collector reads the descriptor of a node at
 * the second word of its type, which the first word of the node points
 * to.
 */
struct node_type_s {
  const char *name;
  GC_word descr;
};

/* A node of the list: its type, two pointers, an integer. */
struct node_s {
  const struct node_type_s *type;
  GC_word *payload;
  struct node_s *next;
  GC_word victim;
};

#  define PER_OBJECT_DESCR                                           \
    (((GC_word)(-(GC_signed_word)offsetof(struct node_type_s, descr) \
                - GC_INDIR_PER_OBJ_BIAS))                            \
     | GC_DS_PER_OBJECT)

static struct node_type_s node_type = { "node", 0 };

static int node_kind;

/* The initial size of the mark stack, in entries. */
static size_t stack_size;

static size_t list_len;

/*
 * The first node of the list.  This is volatile: the compiler may make
 * a static only used by `main()` a local variable of it (in C++, where
 * `main()` cannot be called recursively).
 */
static struct node_s *volatile list;

/*
 * The disappearing links to the victims, as hidden pointers, which the
 * collector clears when it reclaims a victim.  Not in the heap.
 */
static GC_hidden_pointer *links;

/* The drops of the global mark stack entries of a collection. */
static word n_drops;

/* The warnings about a failed growth of the mark stack. */
static unsigned n_grow_warnings;

static void GC_CALLBACK
warn_proc(const char *msg, GC_uintptr_t arg)
{
  if (strstr(msg, "Failed to grow mark stack") != NULL) {
    n_grow_warnings++;
  } else if (strstr(msg, "while GC was disabled") == NULL) {
    GC_default_warn_proc(msg, arg);
  }
}

static void GC_CALLBACK
on_collection_event(GC_EventType e)
{
  switch (e) {
  case GC_EVENT_START:
    in_collection = TRUE;
    break;
  case GC_EVENT_MARK_END:
    /* `GC_after_marking()` is not called yet. */
    n_drops += GC_mark_stack_events.n_overflows;
    break;
  case GC_EVENT_END:
    in_collection = FALSE;
    break;
  default:
    break;
  }
}

/*
 * Make the list, its payloads and its victims.  Called by `clear_stack()`
 * (see below), so that no pointer to a victim remains where the collection
 * finds it.
 */
static void
make_list(void)
{
  size_t lb = 2 * GC_GRANULE_BYTES - EXTRA_BYTES;
  struct node_s *first = NULL;
  size_t i;

  for (i = list_len; i > 0; i--) {
    struct node_s *node = (struct node_s *)GC_generic_malloc(lb, node_kind);
    GC_word *payload = (GC_word *)GC_MALLOC(sizeof(GC_word));
    void *victim = GC_MALLOC_ATOMIC(sizeof(GC_word));

    CHECK_OUT_OF_MEMORY(node);
    CHECK_OUT_OF_MEMORY(payload);
    CHECK_OUT_OF_MEMORY(victim);
    TEST_ASSERT(GC_size(node) == 2 * GC_GRANULE_BYTES);
    node->type = &node_type;
    *payload = PAYLOAD_MAGIC ^ (GC_word)(i - 1);
    node->payload = payload;
    node->next = first;
    node->victim = (GC_word)(GC_uintptr_t)victim;
    links[i - 1] = GC_HIDE_POINTER(victim);
    /*
     * The macro registers the link for the base address of the victim,
     * which is that of its debug header if `GC_DEBUG` is defined.
     */
    TEST_ASSERT(
        GC_GENERAL_REGISTER_DISAPPEARING_LINK((void **)&links[i - 1], victim)
        == GC_SUCCESS);
    first = node;
  }
  list = first;
}

static GC_word clear_stack(size_t bytes, void (*make)(void));

/* This is called through a pointer to prevent inlining. */
static GC_word (*volatile clear_stack_p)(size_t, void (*)(void)) = clear_stack;

/*
 * Overwrite `bytes` bytes of the stack below the frame of the caller,
 * then call `make` below them to make the data.  A collection by the
 * caller uses less stack than that, thus it does not scan the frames of
 * the making, where copies of pointers to the victims may remain.  This
 * calls itself, each frame overwriting `CLEAR_FRAME_WORDS` words, to keep
 * the frames small.  The returned value is not used.
 */
static GC_word
clear_stack(size_t bytes, void (*make)(void))
{
  volatile GC_word words[CLEAR_FRAME_WORDS];
  size_t i;

  for (i = 0; i < CLEAR_FRAME_WORDS; i++)
    words[i] = 0;
  /* The result is stored, thus this is not a tail call. */
  if (bytes > sizeof(words)) {
    words[0] = clear_stack_p(bytes - sizeof(words), make);
  } else {
    make();
  }
  return words[0];
}

/* Allocate objects of the size and kind of a payload, many times. */
static void
reuse_payloads(void)
{
  size_t i;

  for (i = 0; i < 2 * list_len; i++) {
    GC_word *p = (GC_word *)GC_MALLOC(sizeof(GC_word));

    CHECK_OUT_OF_MEMORY(p);
    *p = ~(GC_word)0;
  }
}

/* Check the list and its payloads. */
static void
check_list(void)
{
  const struct node_s *node = list;
  size_t i;

  for (i = 0; i < list_len; i++) {
    TEST_ASSERT(node != NULL && node->type == &node_type);
    TEST_ASSERT(*node->payload == (PAYLOAD_MAGIC ^ (GC_word)i));
    node = node->next;
  }
  TEST_ASSERT(NULL == node);
}

static int GC_CALLBACK
never_stop(void)
{
  return 0;
}

int
main(void)
{
  GC_word bm[GC_BITMAP_SIZE(struct node_s)] = { 0 };
  size_t i, n_kept = 0;

  GC_INIT();
  if (GC_get_find_leak()) {
    printf("This test program is not designed for leak detection mode\n");
    return 0;
  }
  GC_set_warn_proc(warn_proc);
  node_kind = (int)GC_new_kind(GC_new_free_list(), PER_OBJECT_DESCR, 0, 1);
  GC_set_bit(bm, GC_OFFSETOF_IN_PTRS(struct node_s, payload));
  GC_set_bit(bm, GC_OFFSETOF_IN_PTRS(struct node_s, next));
  node_type.descr = GC_make_descriptor(bm, GC_SIZEOF_IN_PTRS(struct node_s));
  TEST_ASSERT((node_type.descr & GC_DS_TAGS) == GC_DS_BITMAP);
  GC_set_on_collection_event(on_collection_event);
  stack_size = GC_mark_stack_size;
  list_len = 2 * stack_size;
  links = (GC_hidden_pointer *)malloc(list_len * sizeof(GC_hidden_pointer));
  CHECK_OUT_OF_MEMORY(links);

  /* No collection runs, except the explicit one. */
  GC_disable();
  (void)clear_stack_p(CLEAR_STACK_BYTES, make_list);
  /* With the parallel marking disabled and the first request refused. */
  refuse_next = TRUE;
  GC_enable();
  TEST_ASSERT(GC_try_to_collect(never_stop));
  GC_disable();
  refuse_next = FALSE;
  reuse_payloads();
  check_list();
  for (i = 0; i < list_len; i++) {
    if (links[i] != 0)
      n_kept++;
  }
  printf("List of %lu nodes, mark stack of %lu entries: %u requests"
         " refused, %lu drops, %u warnings, %lu victims kept\n",
         (unsigned long)list_len, (unsigned long)stack_size, n_refused,
         (unsigned long)n_drops, n_grow_warnings, (unsigned long)n_kept);
  TEST_ASSERT(1 == n_refused);
  TEST_ASSERT(n_drops > 0);
  TEST_ASSERT(n_grow_warnings > 0);
  if (n_kept > list_len / MAX_KEPT_FRACTION) {
    fprintf(stderr, "%lu of %lu victims kept\n", (unsigned long)n_kept,
            (unsigned long)list_len);
    return 1;
  }
  GC_enable();
  printf("SUCCEEDED\n");
  return 0;
}

#else

int
main(void)
{
  printf("test skipped\n");
  return 0;
}

#endif
