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
 * Test that the marker scans exactly those words of the objects of the test
 * which their descriptors mark as pointers.  Each object of the test has
 * `CPP_WORDSZ` "pointer-sized" words, and each word of it points to
 * a pointer-free object of its own (but the first word of an object which
 * points to its type, see below): the objects pointed to by the words which
 * the descriptor marks as pointers are the targets, the other ones are the
 * decoys.  The marking should mark every target and no decoy.  A bitmap
 * descriptor (`GC_DS_BITMAP`) describes the first
 * `CPP_WORDSZ - GC_DS_TAG_BITS` words of an object, the most significant
 * bit standing for the first word.  Most objects of the test are of a kind
 * with a per-object descriptor (`GC_DS_PER_OBJECT`) which the collector
 * reads from a type that the first word of an object points to, as the kind
 * of `GC_gcj_malloc()` has it.  Each type but the last one has a bitmap
 * descriptor with pointers only in the words which a bitmap describes but
 * the first one (words 1 to `BITMAP_WORDS - 1`): for each of these words,
 * one type has a pointer in that word alone, one has pointers in all of
 * them, and the others in the words of random bitmaps, dense and sparse.
 * The last type has a length descriptor (`GC_DS_LENGTH`) of the words up to
 * the first one which a bitmap does not describe, that one included
 * (words 0 to `BITMAP_WORDS`), so that the marker takes its path for
 * a per-object descriptor which is not a bitmap.  An object of a kind with
 * a fixed bitmap descriptor has pointers in the first and in the last word
 * which a bitmap describes, and an object of another such kind has
 * a pointer in its second word alone, thus a decoy in its first word.  The
 * words after those which a descriptor describes hold decoys too.  Mark
 * procedures (`GC_DS_PROC`) and per-object descriptors which give another
 * per-object descriptor are not tested.
 * The test checks the mark bits at the end of the marking of a collection
 * (`GC_EVENT_MARK_END`), before the collector reclaims the decoys.  The
 * types are kept in a pointer-free object, as their random bitmaps could
 * look like pointers to decoys, and the stack where the objects were made
 * is cleared before the collection.  Still, the collector may find a word
 * which looks like a pointer to a decoy in memory which the test does not
 * control (a stale copy in a frame of the collector itself or of the code
 * which runs before `main()`, or a constant in the static data, as the
 * addresses are small in WebAssembly), and then it marks the decoy.  Thus,
 * while the decoys at some word of some object were marked in each round so
 * far, the test makes the objects again (at other addresses, as those of
 * the previous round still take their memory) and collects again, up to
 * `MAX_ROUNDS` rounds.  It fails if a target is unmarked in any round, or
 * if the decoys at the same word of the same object are marked in each of
 * the `MAX_ROUNDS` rounds, as they are if the marker scans that word.  The
 * test is skipped in the leak detection mode and while the collections are
 * disabled.
 */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include "gc.h"
#include "gc/gc_inline.h"
#include "gc/gc_mark.h"

#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e)                                                            \
  do {                                                                      \
    if (!(e)) {                                                             \
      fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #e); \
      exit(1);                                                              \
    }                                                                       \
  } while (0)

#define CHECK_OUT_OF_MEMORY(p)            \
  do {                                    \
    if (NULL == (p)) {                    \
      fprintf(stderr, "Out of memory\n"); \
      exit(69);                           \
    }                                     \
  } while (0)

/*
 * The number of the "pointer-sized" words of each object, and that of
 * the first ones, which a bitmap descriptor describes.
 */
#define OBJ_WORDS (sizeof(GC_word) * CHAR_BIT)
#define BITMAP_WORDS (OBJ_WORDS - GC_DS_TAG_BITS)

/* The bit of a bitmap descriptor which stands for word `i`. */
#define DESCR_BIT(i) (((GC_word)1 << (OBJ_WORDS - 1)) >> (i))

/* The number of the objects with random bitmaps. */
#define N_RANDOM 200

/*
 * The number of the types, one per object of the per-object kind: those
 * with a pointer in one of words 1 to `BITMAP_WORDS - 1` alone, the one
 * with pointers in all of them, those with random bitmaps, and the last
 * one, which has a length descriptor.
 */
#define N_TYPES (BITMAP_WORDS + N_RANDOM + 1)

/* The number of the objects: those of the types and the two fixed ones. */
#define N_OBJS (N_TYPES + 2)

/* The size of each target and decoy. */
#define LEAF_BYTES (2 * sizeof(void *))

/* The number of the stack bytes cleared after the objects are made. */
#define CLEAR_STACK_BYTES 32768

/* The number of the words of each frame of `clear_stack()`. */
#define CLEAR_FRAME_WORDS 512

/*
 * The number of the rounds in which a decoy at the same word of the same
 * object should be marked to fail the test.
 */
#define MAX_ROUNDS 4

/*
 * The number of the words of the stack between the frame of `main()` and
 * that of `make_objs()`, as a frame which does not hold pointers.
 */
#define PAD_WORDS 64

/*
 * The type of the objects of the per-object kind: the size of an object
 * and the descriptor, which the collector reads at the second word of the
 * type.
 */
struct type_s {
  size_t size;
  GC_word descr;
};

#define PER_OBJECT_DESCR                                      \
  (((GC_word)(-(GC_signed_word)offsetof(struct type_s, descr) \
              - GC_INDIR_PER_OBJ_BIAS))                       \
   | GC_DS_PER_OBJECT)

/*
 * The descriptor of the last type: the length of the words up to the
 * first one which a bitmap does not describe, that one included.
 */
#define LENGTH_DESCR \
  ((GC_word)((BITMAP_WORDS + 1) * sizeof(void *)) | GC_DS_LENGTH)

/* The descriptor of the fixed kind: the first and the last bitmap word. */
#define FIXED_DESCR (DESCR_BIT(0) | DESCR_BIT(BITMAP_WORDS - 1) | GC_DS_BITMAP)

/* The descriptor of the second fixed kind: the second word alone. */
#define FIXED2_DESCR (DESCR_BIT(1) | GC_DS_BITMAP)

static int per_object_kind, fixed_kind, fixed2_kind;

/*
 * The types, in a pointer-free object, so that the collector does not
 * take a random bitmap for a pointer.  Made once, as the objects of every
 * round point to them.
 */
static struct type_s *types;

/*
 * The objects: the first `N_TYPES` of the per-object kind, of the types
 * in the same order, then the one of the fixed kind and the one of the
 * second fixed kind.
 */
static void **objs[N_OBJS];

/*
 * Whether the decoy at each word of each object (`OBJ_WORDS` entries per
 * object) was marked in each round so far.  Static, not in the heap, as
 * the callback writes it while the world is stopped: in the incremental
 * mode on macOS, a write to a protected heap page then faults again and
 * again.
 */
static unsigned char marked_in_each[N_OBJS * OBJ_WORDS];

/*
 * Whether the callback checks the mark bits, the number of the times it
 * did that in the round, and the counts of the targets, of the unmarked
 * ones, of the decoys, of the marked ones and of the ones marked in each
 * round so far.  The collector calls the callback with the allocator lock
 * held, within `GC_gcollect()`, thus `volatile`.
 */
static volatile int check_marks;
static volatile unsigned n_mark_ends;
static volatile unsigned long n_targets, n_unmarked, n_decoys, n_marked,
    n_marked_in_each;

/* The descriptor which the marker uses for object `k`. */
static GC_word
obj_descr(size_t k)
{
  if (k < N_TYPES)
    return types[k].descr;
  return N_TYPES == k ? FIXED_DESCR : FIXED2_DESCR;
}

/* Whether the descriptor `descr` marks word `i` as a pointer. */
static int
is_pointer_word(GC_word descr, size_t i)
{
  if ((descr & GC_DS_TAGS) == GC_DS_LENGTH)
    return i < descr / sizeof(void *);
  return i < BITMAP_WORDS && (descr & DESCR_BIT(i)) != 0;
}

static void GC_CALLBACK
on_collection_event(GC_EventType e)
{
  unsigned long targets = 0;
  unsigned long unmarked = 0;
  unsigned long decoys = 0;
  unsigned long marked = 0;
  unsigned long marked_each = 0;
  size_t k, i;

  if (e != GC_EVENT_MARK_END || !check_marks)
    return;
  for (k = 0; k < N_OBJS; k++) {
    GC_word descr = obj_descr(k);

    /* Word 0 of an object of the per-object kind points to its type. */
    for (i = k < N_TYPES ? 1 : 0; i < OBJ_WORDS; i++) {
      int is_marked = GC_is_marked(objs[k][i]);

      if (is_pointer_word(descr, i)) {
        targets++;
        if (!is_marked)
          unmarked++;
      } else {
        unsigned char *pm = &marked_in_each[k * OBJ_WORDS + i];

        decoys++;
        if (!is_marked) {
          *pm = 0;
        } else {
          marked++;
          if (*pm)
            marked_each++;
        }
      }
    }
  }
  n_targets = targets;
  n_unmarked = unmarked;
  n_decoys = decoys;
  n_marked = marked;
  n_marked_in_each = marked_each;
  n_mark_ends++;
}

/*
 * Return a random word.  Each step of the linear congruential generator
 * gives a byte of the word.
 */
static GC_word
random_word(unsigned long *pseed)
{
  GC_word w = 0;
  size_t i;

  for (i = 0; i < sizeof(GC_word); i++) {
    *pseed = *pseed * 1103515245UL + 12345UL;
    w = (w << CHAR_BIT) | ((*pseed >> 16) & UCHAR_MAX);
  }
  return w;
}

/* Fill in the types, the random bitmaps from a fixed seed. */
static void
make_types(void)
{
  unsigned long seed = 1;
  GC_word bitmap;
  size_t k;

  for (k = 0; k < N_TYPES - 1; k++) {
    if (k < BITMAP_WORDS - 1) {
      bitmap = DESCR_BIT(k + 1);
    } else if (BITMAP_WORDS - 1 == k) {
      bitmap = ~(DESCR_BIT(0) | GC_DS_TAGS);
    } else {
      /* Every third bitmap has about every second bit set, ... */
      bitmap = random_word(&seed);
      /* ... every third has about every fourth, ... */
      if (k % 3 != 0)
        bitmap &= random_word(&seed);
      /* ... and every third about every eighth. */
      if (k % 3 == 2)
        bitmap &= random_word(&seed);
      bitmap &= ~(DESCR_BIT(0) | GC_DS_TAGS);
    }
    types[k].size = OBJ_WORDS * sizeof(void *);
    types[k].descr = bitmap | GC_DS_BITMAP;
  }
  types[N_TYPES - 1].size = OBJ_WORDS * sizeof(void *);
  types[N_TYPES - 1].descr = LENGTH_DESCR;
}

/*
 * Allocate an object of `kind`, and point each word of it from `first`
 * on to a new pointer-free object.
 */
static void **
make_obj(int kind, size_t first)
{
  void **o = (void **)GC_malloc_kind(OBJ_WORDS * sizeof(void *), kind);
  size_t i;

  CHECK_OUT_OF_MEMORY(o);
  for (i = first; i < OBJ_WORDS; i++) {
    void *p = GC_malloc_atomic(LEAF_BYTES);

    CHECK_OUT_OF_MEMORY(p);
    o[i] = p;
  }
  return o;
}

/*
 * Make the objects, the same in each round.  The collections are disabled,
 * so that none marks an object before its first word points to its type.
 * Called through a pointer (see below), so that no pointer to a decoy
 * remains in the frame of the caller.
 */
static void
make_objs(void)
{
  size_t k;

  GC_disable();
  for (k = 0; k < N_TYPES; k++) {
    objs[k] = make_obj(per_object_kind, 1);
    objs[k][0] = &types[k];
  }
  objs[N_TYPES] = make_obj(fixed_kind, 0);
  objs[N_TYPES + 1] = make_obj(fixed2_kind, 0);
  GC_enable();
}

/* Called through a pointer to prevent inlining. */
static void (*volatile make_objs_p)(void) = make_objs;

/*
 * Call `make_objs()` below a frame of `PAD_WORDS` words.  A frame of
 * another callee of the caller, e.g. of `GC_gcollect()`, may have a slot
 * which it does not write, which keeps the value an earlier frame at its
 * place left there.  The frames of `make_objs()` and of its callees are
 * below such slots, where `clear_stack()` overwrites them.
 */
static void
make_objs_below(void)
{
  volatile GC_word pad[PAD_WORDS];

  pad[0] = 0;
  make_objs_p();
  pad[PAD_WORDS - 1] = pad[0];
}

static GC_word clear_stack(size_t bytes);

/* These are called through pointers to prevent inlining. */
static void (*volatile make_objs_below_p)(void) = make_objs_below;
static GC_word (*volatile clear_stack_p)(size_t) = clear_stack;

/*
 * Overwrite `bytes` bytes of the stack below the frame of the caller,
 * where `make_objs()` and the allocation calls ran, so that the collector
 * does not find stale pointers to decoys there.  This calls itself, each
 * frame overwriting `CLEAR_FRAME_WORDS` words, to keep the frames small.
 * The returned value is not used.
 */
static GC_word
clear_stack(size_t bytes)
{
  volatile GC_word words[CLEAR_FRAME_WORDS];
  size_t i;

  for (i = 0; i < CLEAR_FRAME_WORDS; i++)
    words[i] = 0;
  /* The result is stored, thus this is not a tail call. */
  if (bytes > sizeof(words))
    words[0] = clear_stack_p(bytes - sizeof(words));
  return words[0];
}

int
main(void)
{
  int round;

  GC_INIT();
  if (GC_get_find_leak()) {
    printf("The leak detection mode is on, test skipped\n");
    return 0;
  }
  if (GC_is_disabled()) {
    printf("The collections are disabled, test skipped\n");
    return 0;
  }
  /* Mark in parallel, if available, although no thread is created. */
  GC_start_mark_threads();
  per_object_kind
      = (int)GC_new_kind(GC_new_free_list(), PER_OBJECT_DESCR, 0, 1);
  fixed_kind = (int)GC_new_kind(GC_new_free_list(), FIXED_DESCR, 0, 1);
  fixed2_kind = (int)GC_new_kind(GC_new_free_list(), FIXED2_DESCR, 0, 1);
  types = (struct type_s *)GC_malloc_atomic(N_TYPES * sizeof(struct type_s));
  CHECK_OUT_OF_MEMORY(types);
  make_types();
  memset(marked_in_each, 1, sizeof(marked_in_each));
  GC_set_on_collection_event(on_collection_event);
  printf("Words in a bitmap: %u, markers: %d\n", (unsigned)BITMAP_WORDS,
         GC_get_parallel() + 1);
  for (round = 1;; round++) {
    make_objs_below_p();
    (void)clear_stack_p(CLEAR_STACK_BYTES);
    n_mark_ends = 0;
    check_marks = 1;
    GC_gcollect();
    check_marks = 0;
    printf("Round %d: targets: %lu, unmarked: %lu, decoys: %lu, marked: %lu"
           " (%lu marked in each round)\n",
           round, n_targets, n_unmarked, n_decoys, n_marked, n_marked_in_each);
    CHECK(n_mark_ends > 0);
    CHECK(0 == n_unmarked);
    if (0 == n_marked_in_each || MAX_ROUNDS == round)
      break;
  }
  CHECK(0 == n_marked_in_each);
  printf("SUCCEEDED\n");
  return 0;
}
