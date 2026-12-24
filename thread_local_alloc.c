/*
 * Copyright (c) 2000-2005 by Hewlett-Packard Company.  All rights reserved.
 * Copyright (c) 2008-2026 Ivan Maidanski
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

#include "private/gc_priv.h"

#if defined(THREAD_LOCAL_ALLOC)

#  if !defined(THREADS) && !defined(CPPCHECK)
#    error Invalid config - THREAD_LOCAL_ALLOC requires GC_THREADS
#  endif

#  include "private/thread_local_alloc.h"

#  ifdef THREAD_GCJ_FREELISTS
#    include "gc/gc_gcj.h"
#  endif

#  if defined(USE_COMPILER_TLS)
__thread GC_ATTR_TLS_FAST
#  elif defined(USE_WIN32_COMPILER_TLS)
__declspec(thread) GC_ATTR_TLS_FAST
#  endif
    GC_key_t GC_thread_key;

#  if !defined(USE_COMPILER_TLS) && !defined(USE_WIN32_COMPILER_TLS)
static GC_bool keys_initialized;
#  endif

#  ifndef GC_NO_DEINIT
GC_INNER void
GC_reset_thread_local_initialization(void)
{
#    if !defined(USE_COMPILER_TLS) && !defined(USE_WIN32_COMPILER_TLS)
  keys_initialized = FALSE;
#    endif
#    if !defined(USE_PTHREAD_SPECIFIC) && !defined(USE_WIN32_SPECIFIC)
  /*
   * `GC_get_tlfs()` returns `NULL` for the zero key, thus the next
   * allocation of the calling thread takes the global path, which
   * initializes the collector.  With the old key, the thread-local slow
   * path would set the bit of the kind in `used_kinds`, then initialize
   * the collector in the refill of the free list.  The initialization
   * clears the mask, thus the collections would skip the refilled list,
   * and free the objects on it, until the thread sets the bit again.
   */
  GC_thread_key = 0;
#    endif
  /* TODO: Dispose resources associated with `GC_thread_key`. */
}
#  endif

/* Initialize all the free lists of a thread-local storage structure. */
static void
init_freelists(GC_tlfs p)
{
  /*
   * A small counter makes the thread allocate the first objects of each
   * size globally (a warm-up), while `NULL` (an empty thread-local free
   * list) makes it refill the free list on its first allocation.
   */
  void *fl_init = GC_no_thread_local_warmup ? NULL : NUMERIC_TO_VPTR(1);
  int kind, j;

  for (j = 0; j < GC_TINY_FREELISTS; ++j) {
    for (kind = 0; kind < THREAD_FREELISTS_KINDS; ++kind) {
      p->_freelists[kind][j] = fl_init;
    }
#  ifdef THREAD_GCJ_FREELISTS
    p->gcj_freelists[j] = fl_init;
#  endif
  }
  /*
   * The zero-sized free list is handled like the regular free list, to
   * ensure that the explicit deallocation works.  However, an allocation
   * of a `gcj` object with the zero size is always an error.
   */
#  ifdef THREAD_GCJ_FREELISTS
  p->gcj_freelists[0] = MAKE_CPTR(ERROR_FL);
  BZERO(p->gcj_refill, sizeof(p->gcj_refill));
#  endif
  BZERO(p->refill, sizeof(p->refill));
  /* The mask has a bit for each kind, and one more for `gcj_freelists`. */
  GC_STATIC_ASSERT(THREAD_FREELISTS_KINDS < sizeof(AO_t) * 8);
  p->used_kinds = 0;
  p->stale_drop_gc_no = 0;
}

/*
 * Return a single nonempty free list `fl` to the global one pointed to
 * by `gfl`.
 */
static void
return_single_freelist(void *fl, void **gfl)
{
  if (NULL == *gfl) {
    *gfl = fl;
  } else {
    void *q = fl;
    void **q_ptr;

    GC_ASSERT(GC_size(fl) == GC_size(*gfl));
    /* Concatenate. */
    do {
      q_ptr = &obj_link(q);
      q = *q_ptr;
    } while (ADDR(q) >= HBLKSIZE);
    GC_ASSERT(NULL == q);
    *q_ptr = *gfl;
    *gfl = fl;
  }
}

/*
 * Recover the contents of the free-list array `fl` into the global one
 * `gfl`.
 */
static void
return_freelists(void **fl, void **gfl)
{
  int i;

  for (i = 1; i < GC_TINY_FREELISTS; ++i) {
    if (ADDR(fl[i]) >= HBLKSIZE) {
      return_single_freelist(fl[i], &gfl[i]);
    }
    /*
     * Clear `fl[i]`, since the thread structure may hang around.
     * Do it in a way that is likely to trap if we access it.
     */
    fl[i] = (ptr_t)NUMERIC_TO_VPTR(HBLKSIZE);
  }
  /* The 0 granule free list really contains 1 granule objects. */
  if (ADDR(fl[0]) >= HBLKSIZE
#  ifdef THREAD_GCJ_FREELISTS
      && ADDR(fl[0]) != ERROR_FL
#  endif
  ) {
    return_single_freelist(fl[0], &gfl[1]);
  }
}

#  ifdef HAS_WIN32_THREADS_DISCOVERY
static void
return_freelists_async(void **fl, void **gfl, GC_bool is_async)
{
  if (is_async) {
    int i;

    /* TODO: For now these objects will be collected during the next GC. */
    for (i = 1; i < GC_TINY_FREELISTS; ++i) {
      /* Clear `fl[i]`, in a way that is likely to trap if we access it. */
      fl[i] = (ptr_t)NUMERIC_TO_VPTR(HBLKSIZE);
    }
  } else {
    return_freelists(fl, gfl);
  }
}
#  else
#    define return_freelists_async(fl, gfl, a) return_freelists(fl, gfl)
#  endif

#  ifdef USE_PTHREAD_SPECIFIC
/*
 * Re-set the TLS value on thread cleanup to allow thread-local allocations
 * to happen in the TLS destructors.  `GC_unregister_my_thread()` (and
 * similar routines) will finally set the `GC_thread_key` to `NULL`
 * preventing this destructor from being called repeatedly.
 */
static void
reset_thread_key(void *v)
{
  pthread_setspecific(GC_thread_key, v);
}
#  else
#    define reset_thread_key 0
#  endif

GC_INNER void
GC_init_thread_local(GC_tlfs p)
{
#  if !defined(USE_COMPILER_TLS) && !defined(USE_WIN32_COMPILER_TLS)
  GC_ASSERT(I_HOLD_LOCK());
  if (UNLIKELY(!keys_initialized)) {
#    ifdef USE_CUSTOM_SPECIFIC
    /* Ensure proper alignment of a "pushed" GC symbol. */
    ASSERT_ALIGNMENT(&GC_thread_key);
#    endif
    if (GC_key_create(&GC_thread_key, reset_thread_key) != 0)
      ABORT("Failed to create key for local allocator");
    keys_initialized = TRUE;
  }
#  endif
  init_freelists(p);
#  if !defined(USE_COMPILER_TLS) && !defined(USE_WIN32_COMPILER_TLS)
  if (GC_setspecific(GC_thread_key, p) != 0)
    ABORT("Failed to set thread specific allocation pointers");
#  else
  GC_thread_key = p;
#  endif
}

GC_INNER void
#  ifdef HAS_WIN32_THREADS_DISCOVERY
GC_destroy_thread_local_async(GC_tlfs p, GC_bool is_async)
#  else
GC_destroy_thread_local(GC_tlfs p)
#  endif
{
  int kind;

#  ifdef HAS_WIN32_THREADS_DISCOVERY
  GC_ASSERT(is_async || I_HOLD_LOCK());
#  else
  GC_ASSERT(I_HOLD_LOCK());
  GC_ASSERT(GC_getspecific(GC_thread_key) == p);
  /* We do this from the thread itself. */
#  endif
  GC_STATIC_ASSERT(THREAD_FREELISTS_KINDS <= MAXOBJKINDS);
  for (kind = 0; kind < THREAD_FREELISTS_KINDS; ++kind) {
    if (kind == (int)GC_n_kinds) {
      /* The kind is not created. */
      break;
    }
    return_freelists_async(p->_freelists[kind], GC_obj_kinds[kind].ok_freelist,
                           is_async);
  }
#  ifdef THREAD_GCJ_FREELISTS
  return_freelists_async(p->gcj_freelists, (void **)GC_gcjobjfreelist,
                         is_async);
#  endif
}

STATIC void *
GC_get_tlfs(void)
{
#  if defined(USE_PTHREAD_SPECIFIC) || defined(USE_WIN32_SPECIFIC)
  if (UNLIKELY(!keys_initialized))
    return NULL;

  return GC_getspecific(GC_thread_key);
#  else
  GC_key_t k = GC_thread_key;

  if (UNLIKELY(0 == k)) {
    /*
     * We have not yet run `GC_init_parallel()`.  That means we also
     * are not locking, so `GC_malloc_kind_global()` is fairly cheap.
     */
    return NULL;
  }
  return GC_getspecific(k);
#  endif
}

GC_INNER struct GC_tl_refill_s *
GC_get_tl_refill_state(void **fl)
{
  GC_tlfs p = (GC_tlfs)GC_get_tlfs();

  if (UNLIKELY(NULL == p))
    return NULL;
  if (ADDR_INSIDE((ptr_t)fl, (ptr_t)p->_freelists,
                  (ptr_t)p->_freelists + sizeof(p->_freelists))) {
    size_t i = (size_t)((ptr_t)fl - (ptr_t)p->_freelists) / sizeof(void *);

    return &p->refill[i / GC_TINY_FREELISTS][i % GC_TINY_FREELISTS];
  }
#  ifdef THREAD_GCJ_FREELISTS
  if (ADDR_INSIDE((ptr_t)fl, (ptr_t)p->gcj_freelists,
                  (ptr_t)p->gcj_freelists + sizeof(p->gcj_freelists))) {
    return &p->gcj_refill[(size_t)((ptr_t)fl - (ptr_t)p->gcj_freelists)
                          / sizeof(void *)];
  }
#  endif
  return NULL;
}

/*
 * Set to empty every nonempty free list of `fl` (starting at index
 * `first`) which has not been refilled (according to the corresponding
 * element of `refill`) since the collection before the one numbered
 * `gc_no`.  The objects are not marked by the next collection (as they
 * are no longer on a thread-local free list), thus they are reclaimed by
 * its sweep (in the generational mode, by the sweep after the next full
 * collection).  An emptied free list is refilled (with a single heap
 * block) at the next allocation of its size by the thread.  The links
 * of a dropped free list are cleared if `kind` has per-object descriptors
 * (as `gcj` kind has): otherwise a dropped object kept by a conservative
 * pointer would be marked using the next object of the list as its type
 * descriptor, after that object might be reallocated.  The links of the
 * other kinds are left as is: the marker does not take descriptors from
 * their objects, thus a kept dropped object at most keeps the rest of its
 * list while it is kept itself, and clearing the links would walk every
 * dropped list with the allocator lock held.
 */
static void
drop_stale_freelists(void **fl, const struct GC_tl_refill_s *refill, int first,
                     unsigned char gc_no, int kind)
{
  GC_bool clear_links
      = (GC_obj_kinds[kind].ok_descriptor & GC_DS_TAGS) == GC_DS_PER_OBJECT
#  ifndef NO_MANUAL_VDB
        || GC_WBAR_SWEEPS_ALL()
#  endif
      ;
  int j;

  for (j = first; j < GC_TINY_FREELISTS; ++j) {
    if (ADDR(fl[j]) > HBLKSIZE && refill[j].gc_no != gc_no
        && refill[j].gc_no != (unsigned char)(gc_no - 1)) {
      if (clear_links)
        GC_clear_fl_links(fl[j]);
      fl[j] = NULL;
    }
  }
}

GC_INNER void
GC_drop_stale_tl_free_lists(void)
{
  GC_tlfs p = (GC_tlfs)GC_get_tlfs();
  unsigned char gc_no = (unsigned char)GC_gc_no;
  AO_t used_kinds;
  int kind;

  GC_ASSERT(I_HOLD_LOCK());
  /*
   * In the leak detection mode, the next collection would report the
   * dropped objects as leaked.
   */
  if (GC_find_leak_inner || UNLIKELY(NULL == p)
      || p->stale_drop_gc_no == gc_no)
    return;
  p->stale_drop_gc_no = gc_no;
  /* The free lists of a bit not set in `used_kinds` hold no objects. */
  used_kinds = p->used_kinds;
  for (kind = 0; kind < THREAD_FREELISTS_KINDS; ++kind) {
    /*
     * The mark bits of uncollectable objects are never cleared by the
     * collector, thus the dropped ones would never be reclaimed.
     */
    if (((used_kinds >> kind) & 1) != 0 && !IS_UNCOLLECTABLE(kind))
      drop_stale_freelists(p->_freelists[kind], p->refill[kind], 0, gc_no,
                           kind);
  }
#  ifdef THREAD_GCJ_FREELISTS
  /* The zero-sized `gcj` free list holds `ERROR_FL` value. */
  if ((used_kinds & GCJ_USED_BIT) != 0)
    drop_stale_freelists(p->gcj_freelists, p->gcj_refill, 1, gc_no,
                         GC_gcj_kind);
#  endif
}

/*
 * Set `bit` in `used_kinds` of `p`, the free lists of the current thread,
 * before a free list of that bit may be refilled.  The mask is written
 * only if the bit is clear, as its cache line may hold the free-list heads
 * of another thread, which that thread writes on its allocations.  The
 * store is atomic, as the collector loads the mask atomically.
 */
GC_INLINE void
set_used_bit(GC_tlfs p, AO_t bit)
{
  AO_t used_kinds = p->used_kinds;

  if ((used_kinds & bit) == 0)
    AO_store(&p->used_kinds, used_kinds | bit);
}

/*
 * The slow path of `malloc_kind_tl()`: the size is too big for the
 * thread-local free lists, or the free list is empty or holds a counter.
 * If `GC_NO_TL_MALLOC_FAST_PATH` macro is defined, then every allocation
 * takes this path.  `tiny_fl` is the thread-local free-list array of
 * `kind`.  The free lists of the thread are found from it, so that the
 * fast path compiles to the same code as without the `used_kinds` mask.
 * Not inlined, so that the fast path does not need a stack frame to
 * preserve its arguments across the calls made here.
 */
STATIC GC_ATTR_NOINLINE void *
GC_malloc_kind_tl_slow(size_t lb, int kind, void **tiny_fl)
{
  size_t lg = ALLOC_REQUEST_GRANS(lb);
  GC_tlfs p;
  void *result;

  p = (GC_tlfs)((ptr_t)tiny_fl - (size_t)kind * sizeof(p->_freelists[0])
                - offsetof(struct thread_local_freelists, _freelists));
  GC_ASSERT(GC_is_thread_tsd_valid(p));
  /*
   * The free list of the size may be refilled below, so the kind is
   * recorded first: no collection skips it while the list holds objects.
   * An object too big for the free lists is allocated globally and leaves
   * the mask as is.
   */
  if (lg < GC_TINY_FREELISTS)
    set_used_bit(p, (AO_t)1 << kind);
  GC_FAST_MALLOC_GRANS(
      result, lg, tiny_fl, DIRECT_GRANULES, kind,
      GC_malloc_kind_global(lb, kind),
      (void)(kind == PTRFREE ? NULL : (obj_link(result) = NULL)));
#  ifdef LOG_ALLOCS
  GC_log_printf("GC_malloc_kind(%lu, %d) returned %p, recent GC #%lu\n",
                (unsigned long)lb, kind, result, (unsigned long)GC_gc_no);
#  endif
  return result;
}

/*
 * The thread-local allocation of an object of the given `kind`.  Inlined
 * into `GC_malloc_kind()`, `GC_malloc()`, `GC_malloc_atomic()` and (if
 * `GC_TL_CLIENT_KIND` macro is defined) `GC_malloc_client_kind()` and
 * `GC_malloc_client_kind1()` to `GC_malloc_client_kind7()`, thus the
 * checks of `kind` are done at compile time in all but the first one.  If
 * `GC_NO_TL_MALLOC_FAST_PATH` macro is defined, then only
 * `GC_malloc_kind()` uses it, and it always calls the slow path.
 */
GC_INLINE GC_ATTR_ALWAYS_INLINE void *
malloc_kind_tl(size_t lb, int kind)
{
  void *tsd;
  void **tiny_fl;

#  if MAXOBJKINDS > THREAD_FREELISTS_KINDS
  if (UNLIKELY(kind >= THREAD_FREELISTS_KINDS))
    return GC_malloc_kind_global(lb, kind);
#  endif
  tsd = GC_get_tlfs();
  if (UNLIKELY(NULL == tsd))
    return GC_malloc_kind_global(lb, kind);

  GC_ASSERT(GC_is_initialized);
  GC_ASSERT(!IS_INDIR_PER_OBJ_DESCR(GC_obj_kinds[kind].ok_descriptor));
  GC_ASSERT(GC_is_thread_tsd_valid(tsd));
  tiny_fl = ((GC_tlfs)tsd)->_freelists[kind];
#  ifndef GC_NO_TL_MALLOC_FAST_PATH
  /*
   * The case of a nonempty free list of `GC_FAST_MALLOC_GRANS()` follows.
   * The size check ensures that `lg` is less than `GC_TINY_FREELISTS`
   * without the saturated addition of `ALLOC_REQUEST_GRANS()`.  (The
   * biggest size which fits the tiny free lists only if `EXTRA_BYTES` is
   * zero is left to the slow path, which handles it in the same way.)
   */
  if (LIKELY(lb
             <= GRANULES_TO_BYTES(GC_TINY_FREELISTS - 1) - MAX_EXTRA_BYTES)) {
    size_t lg = BYTES_TO_GRANULES(lb + (GC_GRANULE_BYTES - 1) + EXTRA_BYTES);
    void **my_fl = tiny_fl + lg;
    void *result = *my_fl;

    GC_ASSERT(lg == ALLOC_REQUEST_GRANS(lb));
    /*
     * The free-list entry is not dirtied here, unlike in
     * `GC_FAST_MALLOC_GRANS()`, even in the manual VDB mode, which marks
     * only with the world stopped: every collection marks the thread-local
     * free lists directly, and dirties their blocks for the next read;
     * a refill while a collection is in progress dirties the blocks too.
     */
    if (LIKELY(ADDR(result) > DIRECT_GRANULES + GC_TINY_FREELISTS + 1)) {
      void *next = *(void **)result;

      GC_FAST_M_AO_STORE(my_fl, next);
      if (kind != PTRFREE)
        obj_link(result) = NULL;
      GC_PREFETCH_FOR_WRITE(next);
      if (kind != PTRFREE)
        GC_reachable_here(next);
      GC_ASSERT(GC_size(result) >= GRANULES_TO_BYTES(lg));
      GC_ASSERT(PTRFREE == kind || NULL == ((void **)result)[1]);
#    ifdef LOG_ALLOCS
      GC_log_printf("GC_malloc_kind(%lu, %d) returned %p, recent GC #%lu\n",
                    (unsigned long)lb, kind, result, (unsigned long)GC_gc_no);
#    endif
      return result;
    }
  }
#  endif
  return GC_malloc_kind_tl_slow(lb, kind, tiny_fl);
}

GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_kind(size_t lb, int kind)
{
  return malloc_kind_tl(lb, kind);
}

#  ifndef GC_NO_TL_MALLOC_FAST_PATH
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_atomic(size_t lb)
{
  /* Allocate `lb` bytes of atomic (pointer-free) data. */
  return malloc_kind_tl(lb, PTRFREE);
}

GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc(size_t lb)
{
  /* Allocate `lb` bytes of composite (pointer-containing) data. */
  return malloc_kind_tl(lb, NORMAL);
}

#    ifdef GC_TL_CLIENT_KIND
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_client_kind(size_t lb)
{
  /* The kind should be one made by the client. */
  GC_STATIC_ASSERT(GC_TL_CLIENT_KIND >= GC_N_KINDS_INITIAL_VALUE
                   && GC_TL_CLIENT_KIND < MAXOBJKINDS);
  /* The kind should have thread-local free lists. */
  GC_STATIC_ASSERT(GC_TL_CLIENT_KIND < THREAD_FREELISTS_KINDS);
  return malloc_kind_tl(lb, GC_TL_CLIENT_KIND);
}

/*
 * The kinds after `GC_TL_CLIENT_KIND`, each one below `MAXOBJKINDS`.
 * The allocation of a kind not below `THREAD_FREELISTS_KINDS` compiles
 * to a call of `GC_malloc_kind_global()`.
 */
#      if GC_TL_CLIENT_KIND + 1 < MAXOBJKINDS
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_client_kind1(size_t lb)
{
  return malloc_kind_tl(lb, GC_TL_CLIENT_KIND + 1);
}
#      endif

#      if GC_TL_CLIENT_KIND + 2 < MAXOBJKINDS
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_client_kind2(size_t lb)
{
  return malloc_kind_tl(lb, GC_TL_CLIENT_KIND + 2);
}
#      endif

#      if GC_TL_CLIENT_KIND + 3 < MAXOBJKINDS
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_client_kind3(size_t lb)
{
  return malloc_kind_tl(lb, GC_TL_CLIENT_KIND + 3);
}
#      endif

#      if GC_TL_CLIENT_KIND + 4 < MAXOBJKINDS
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_client_kind4(size_t lb)
{
  return malloc_kind_tl(lb, GC_TL_CLIENT_KIND + 4);
}
#      endif

#      if GC_TL_CLIENT_KIND + 5 < MAXOBJKINDS
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_client_kind5(size_t lb)
{
  return malloc_kind_tl(lb, GC_TL_CLIENT_KIND + 5);
}
#      endif

#      if GC_TL_CLIENT_KIND + 6 < MAXOBJKINDS
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_client_kind6(size_t lb)
{
  return malloc_kind_tl(lb, GC_TL_CLIENT_KIND + 6);
}
#      endif

#      if GC_TL_CLIENT_KIND + 7 < MAXOBJKINDS
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_malloc_client_kind7(size_t lb)
{
  return malloc_kind_tl(lb, GC_TL_CLIENT_KIND + 7);
}
#      endif
#    endif
#  endif

#  ifdef THREAD_GCJ_FREELISTS
GC_API GC_ATTR_MALLOC void *GC_CALL
GC_gcj_malloc(size_t lb, const void *vtable_ptr)
{
  void *result;
  GC_tlfs p;
  void **tiny_fl;
  size_t lg;

  /*
   * Unlike the other thread-local allocation calls, we assume that the
   * collector has been explicitly initialized.
   */
  GC_ASSERT(GC_gcjobjfreelist != NULL);
#    if defined(USE_PTHREAD_SPECIFIC) || defined(USE_WIN32_SPECIFIC)
  GC_ASSERT(keys_initialized);
#    else
  GC_ASSERT(GC_thread_key != 0);
#    endif

  /*
   * `gcj`-style allocation without locks is extremely tricky.
   * The fundamental issue is that we may end up marking a free list,
   * which has free-list links instead of "vtable" pointers.
   * That is usually OK, since the next object on the free list will be
   * cleared, and will thus be interpreted as containing a zero descriptor.
   * That is fine if the object has not yet been initialized.  But there
   * are interesting potential races.  In the case of incremental
   * collection, this seems hopeless, since the marker may run
   * asynchronously, and may pick up the pointer to the next free-list
   * entry (which it thinks is a "vtable" pointer), get suspended for
   * a while, and then see an allocated object instead of the "vtable".
   * This may be avoidable with either a handshake with the collector or,
   * probably more easily, by moving the free list links to the second
   * "pointer-sized" word of each object.  The latter is not a universal
   * win, since on architecture like Itanium, nonzero offsets are not
   * necessarily free.  And there may be cache fill order issues.
   * For now, we punt with the incremental collection.  This probably means
   * that the incremental collection should be enabled before we create
   * a second thread.
   */
  if (UNLIKELY(GC_incremental))
    return GC_core_gcj_malloc(lb, vtable_ptr, 0 /* `flags` */);

  p = (GC_tlfs)GC_getspecific(GC_thread_key);
  tiny_fl = p->gcj_freelists;
  lg = ALLOC_REQUEST_GRANS(lb);
  /*
   * If the free list holds no objects, then `GC_FAST_MALLOC_GRANS()` may
   * refill it below, thus the use of `gcj_freelists` is recorded first.
   * The test is that of the macro for a nonempty free list, so that the
   * allocation from one does not read the mask.
   */
  if (lg < GC_TINY_FREELISTS
      && ADDR(tiny_fl[lg]) <= DIRECT_GRANULES + GC_TINY_FREELISTS + 1)
    set_used_bit(p, GCJ_USED_BIT);

  /*
   * The provided `default_expr` below forces the initialization of the
   * "vtable" pointer.  This is necessary to ensure some very subtle
   * properties required if a garbage collection is run in the middle of
   * such an allocation.  Here we implicitly also assume atomicity for the
   * free list and method pointer assignments.  We must update the free list
   * before we store the pointer.  Otherwise a collection at this point
   * would see a corrupted free list.  A real memory barrier is not needed,
   * since the action of stopping this thread will cause prior writes
   * to complete.  We assert that any concurrent marker will stop us.
   * Thus it is impossible for a mark procedure to see the allocation of the
   * next object, but to see this object still containing a free-list pointer.
   * Otherwise the marker, by misinterpreting the free-list link as a "vtable"
   * pointer, might find a random "mark descriptor" in the next object.
   */
  GC_FAST_MALLOC_GRANS(
      result, lg, tiny_fl, DIRECT_GRANULES, GC_gcj_kind,
      GC_core_gcj_malloc(lb, vtable_ptr, 0 /* `flags` */), do {
        AO_compiler_barrier();
        *(const void **)result = vtable_ptr;
      } while (0));
  return result;
}
#  endif

#  ifdef PARALLEL_MARK
/*
 * The number of the free-list heads collected in `GC_fl_walk_heads`, and
 * the estimated size of their free lists in bytes.  Written by the
 * collecting thread holding the allocator lock with the world stopped,
 * and read by the marker threads which help the walk of the free lists
 * (these are notified of the walk holding the mark lock).
 */
static size_t fl_walk_n;
static size_t fl_walk_bytes;

/* The index of the next collected free-list head to claim. */
static volatile AO_t fl_walk_next;

#    ifdef GC_ASSERTIONS
/* The number of the collected free lists walked. */
static volatile AO_t fl_walk_done;
#    endif

#    define MAX_LOGGED_FL_WALKS 8

/*
 * The walks of the collected free lists made since the previous call of
 * `GC_log_fl_walks()`, to be logged by it (only the first
 * `MAX_LOGGED_FL_WALKS` of them are kept): the number of the threads
 * decided to walk the free lists (including the collecting thread), and
 * the most there could be, the number of the marker threads which joined
 * the walk, the number of the free lists, and their estimated size in
 * bytes.  Protected by the allocator lock.
 */
STATIC struct fl_walk_s {
  unsigned walkers;
  unsigned max_walkers;
  unsigned joined;
  size_t lists;
  size_t bytes;
} GC_fl_walks[MAX_LOGGED_FL_WALKS];

/*
 * The number of the walks of the collected free lists made since the
 * previous call of `GC_log_fl_walks()`, including those not kept.
 */
STATIC unsigned GC_n_fl_walks = 0;
#  endif

/*
 * Collect the head `q` of a nonempty free list, whose refill state is
 * `refill`, for `GC_walk_collected_fls()`, or mark the objects of the free
 * list at once.
 */
static void
add_fl(ptr_t q, const struct GC_tl_refill_s *refill)
{
#  ifdef PARALLEL_MARK
  if (GC_parallel && fl_walk_n < FL_WALK_HEADS_SZ) {
    /*
     * A free list holds at most the objects of its latest refill: those
     * of up to `n_blocks` heap blocks, of a part of one block, or a single
     * object.  The value is zero if every refill takes a single block.
     */
    size_t n_blocks = refill->n_blocks > 0 ? refill->n_blocks : 1;

    /* Allocated before the markers are started. */
    GC_ASSERT(GC_fl_walk_heads != NULL);
    GC_fl_walk_heads[fl_walk_n++] = q;
    fl_walk_bytes = SIZET_SAT_ADD(fl_walk_bytes, n_blocks * HBLKSIZE);
    return;
  }
#  else
  UNUSED_ARG(refill);
#  endif
  GC_set_fl_marks(q);
}

GC_INNER void
GC_add_thread_local_fls_for(GC_tlfs p)
{
  /* Load the mask atomically, as the free-list heads below. */
  AO_t used_kinds = AO_load(&p->used_kinds);
  int kind, j;

  GC_ASSERT(I_HOLD_LOCK());
  for (kind = 0; kind < THREAD_FREELISTS_KINDS; ++kind) {
    if (((used_kinds >> kind) & 1) == 0)
      continue;
    for (j = 0; j < GC_TINY_FREELISTS; ++j) {
      /*
       * Load the pointer atomically as it might be updated concurrently
       * by `GC_FAST_MALLOC_GRANS()`.
       */
      ptr_t q = GC_cptr_load((volatile ptr_t *)&p->_freelists[kind][j]);

      if (ADDR(q) > HBLKSIZE)
        add_fl(q, &p->refill[kind][j]);
    }
  }
#  ifdef THREAD_GCJ_FREELISTS
  if ((used_kinds & GCJ_USED_BIT) != 0) {
    /* The zero-sized `gcj` free list holds `ERROR_FL` value. */
    for (j = 1; j < GC_TINY_FREELISTS; ++j) {
      ptr_t q = GC_cptr_load((volatile ptr_t *)&p->gcj_freelists[j]);

      if (ADDR(q) > HBLKSIZE)
        add_fl(q, &p->gcj_refill[j]);
    }
  }
#  endif
}

#  ifdef PARALLEL_MARK
GC_INNER GC_bool
GC_fls_left_to_claim(void)
{
  return AO_load(&fl_walk_next) < (AO_t)fl_walk_n;
}

GC_INNER void
GC_walk_claimed_fls(void)
{
  for (;;) {
    AO_t i = AO_fetch_and_add1(&fl_walk_next);

    if (i >= (AO_t)fl_walk_n)
      break;
    GC_set_fl_marks(GC_fl_walk_heads[i]);
#    ifdef GC_ASSERTIONS
    (void)AO_fetch_and_add1(&fl_walk_done);
#    endif
  }
}

/*
 * The number of the threads to walk `n_lists` collected free lists whose
 * size is estimated to be `bytes` (see `GC_walk_collected_fls()`).
 */
static unsigned
fl_walkers(size_t n_lists, size_t bytes)
{
  size_t per_marker = GC_bytes_per_marker;
  size_t walkers = (size_t)GC_markers_m1 + 1;

  if (per_marker != 0 && bytes / per_marker < walkers)
    walkers = bytes / per_marker;
  if (walkers > n_lists)
    walkers = n_lists;
  return walkers > 1 ? (unsigned)walkers : 1;
}

GC_INNER void
GC_walk_collected_fls(void)
{
  size_t n_lists = fl_walk_n;
  unsigned walkers;
  unsigned joined = 0;

  GC_ASSERT(I_HOLD_LOCK());
  if (0 == n_lists)
    return;
  GC_ASSERT(GC_parallel);
  walkers = fl_walkers(n_lists, fl_walk_bytes);
  if (walkers > 1) {
    joined = GC_walk_fls_with_markers(walkers - 1);
  } else {
    GC_walk_claimed_fls();
  }
  GC_ASSERT(!GC_fls_left_to_claim());
#    ifdef GC_ASSERTIONS
  /* Every collected free list is walked, and only once. */
  if (AO_load(&fl_walk_done) != (AO_t)n_lists)
    ABORT("Wrong number of walked free lists");
#    endif
  if (GC_n_fl_walks < MAX_LOGGED_FL_WALKS) {
    struct fl_walk_s *w = &GC_fl_walks[GC_n_fl_walks];

    w->walkers = walkers;
    w->max_walkers = (unsigned)GC_markers_m1 + 1;
    w->joined = joined;
    w->lists = n_lists;
    w->bytes = fl_walk_bytes;
  }
  GC_n_fl_walks++;
  fl_walk_n = 0;
  fl_walk_bytes = 0;
  AO_store(&fl_walk_next, 0);
#    ifdef GC_ASSERTIONS
  AO_store(&fl_walk_done, 0);
#    endif
}

GC_INNER void
GC_log_fl_walks(void)
{
  unsigned i;
  unsigned n = GC_n_fl_walks;

  GC_ASSERT(I_HOLD_LOCK());
  if (LIKELY(0 == n))
    return;
  GC_n_fl_walks = 0;
  if (LIKELY(!GC_print_stats))
    return;
  for (i = 0; i < n && i < MAX_LOGGED_FL_WALKS; i++) {
    const struct fl_walk_s *w = &GC_fl_walks[i];

    GC_log_printf("Walked %lu free lists with %u of %u walkers"
                  " (%u markers joined): about %lu KiB\n",
                  (unsigned long)w->lists, w->walkers, w->max_walkers,
                  w->joined, TO_KiB_UL(w->bytes));
  }
  if (n > MAX_LOGGED_FL_WALKS) {
    GC_log_printf("%u more walks of free lists not logged\n",
                  n - MAX_LOGGED_FL_WALKS);
  }
}
#  endif

#  if defined(GC_ASSERTIONS)
/*
 * Check that all thread-local free-lists in `p` are completely marked.
 * Every free list is checked, also those which
 * `GC_add_thread_local_fls_for()` skips.
 */
void
GC_check_tls_for(GC_tlfs p)
{
  int kind, j;

  for (j = 1; j < GC_TINY_FREELISTS; ++j) {
    for (kind = 0; kind < THREAD_FREELISTS_KINDS; ++kind) {
      GC_check_fl_marks(&p->_freelists[kind][j]);
    }
#    ifdef THREAD_GCJ_FREELISTS
    GC_check_fl_marks(&p->gcj_freelists[j]);
#    endif
  }
}
#  endif

#endif /* THREAD_LOCAL_ALLOC */
